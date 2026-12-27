use anyhow::Result;
use data_encoding::BASE32_NOPAD;
use iroh::{
    address_lookup::memory::MemoryLookup,
    endpoint::{presets, Connection, ConnectionError},
    Endpoint, EndpointAddr, EndpointId,
};
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Duration;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::sync::{mpsc, oneshot};
use tokio::task::JoinHandle;

/// Application-layer protocol identifier (negotiated via TLS ALPN).
/// Bumped to /1 when the HELLO payload became the join secret: a /0 build and a
/// /1 build now fail ALPN negotiation instead of half-connecting.
/// Bumped to /2 when ops from the host started to name their author.
const ALPN: &[u8] = b"silktex/collab/2";

const TAG_HELLO: u8 = 0x00; // join secret from joiner → host
const TAG_OP:    u8 = 0x01; // Loro CRDT operation; host → joiner: see op_from()
const TAG_SNAP:  u8 = 0x02; // full Loro snapshot
const TAG_META:  u8 = 0x03; // JSON metadata: cursor position, display name

const MAX_TICKET_BYTES: usize = 8 * 1024;
const MAX_WIRE_PAYLOAD: usize = 16 * 1024 * 1024;
const MAX_PEERS: usize = 8;
const SECRET_LEN: usize = 32;
/// Length of the endpoint ID in front of an op, see op_from().
const AUTHOR_LEN: usize = 32;
/// How long a new connection may take to present the join secret.
const HELLO_TIMEOUT: Duration = Duration::from_secs(10);
/// Bytes queued for one peer before it is disconnected as too slow.
const MAX_PEER_BACKLOG: usize = 64 * 1024 * 1024;

// QUIC close codes telling a joiner why the host hung up.
const CLOSE_WRONG_CODE: u32 = 1;
const CLOSE_FULL:       u32 = 2;
const CLOSE_TOO_SLOW:   u32 = 3;

/// Why joining failed. `code()` is what the editor turns into a message.
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum JoinError {
    InvalidCode,
    Unreachable,
    WrongCode,
    Full,
}

impl JoinError {
    pub fn code(self) -> &'static str {
        match self {
            Self::InvalidCode => "invalid_code",
            Self::Unreachable => "unreachable",
            Self::WrongCode   => "wrong_code",
            Self::Full        => "full",
        }
    }
}

impl std::fmt::Display for JoinError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(match self {
            Self::InvalidCode => "not a valid session code",
            Self::Unreachable => "the host could not be reached",
            Self::WrongCode   => "the host does not accept this session code",
            Self::Full        => "the session is full",
        })
    }
}

impl std::error::Error for JoinError {}

/* ------------------------------------------------------------------ */
/* Session ticket                                                       */
/* ------------------------------------------------------------------ */

/// The session code is this struct serialised with postcard + base32.
/// The joiner decodes it to know how to reach the host and to prove it was
/// given the code: `secret` is a fresh CSPRNG value per session and is the
/// only thing that authorises a joiner.  Postcard writes fixed-size byte
/// arrays inline, so this adds exactly 32 bytes to the code.
#[derive(Serialize, Deserialize)]
struct Ticket {
    addr: EndpointAddr,
    secret: [u8; SECRET_LEN],
}

/// Hand-written so that debug-formatting a ticket can never leak the secret.
impl std::fmt::Debug for Ticket {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Ticket")
            .field("addr", &self.addr)
            .field("secret", &"<redacted>")
            .finish()
    }
}

impl Ticket {
    fn encode(&self) -> Result<String> {
        let bytes = postcard::to_stdvec(self).map_err(|e| anyhow::anyhow!("ticket encode: {e}"))?;
        let mut s = BASE32_NOPAD.encode(&bytes);
        s.make_ascii_lowercase();
        Ok(s)
    }

    fn decode(s: &str) -> Result<Self> {
        // Reject huge raw inputs before allocating to prevent memory exhaustion.
        if s.len() > MAX_TICKET_BYTES * 2 {
            anyhow::bail!("ticket too large");
        }
        // Strip whitespace and non-base32 chars (handles copy-paste noise).
        let cleaned: String = s
            .chars()
            .filter(|c| matches!(c, 'a'..='z' | 'A'..='Z' | '2'..='7'))
            .collect::<String>()
            .to_ascii_uppercase();
        if cleaned.len() > MAX_TICKET_BYTES {
            anyhow::bail!("ticket too large");
        }
        let bytes = BASE32_NOPAD
            .decode(cleaned.as_bytes())
            .map_err(|e| anyhow::anyhow!("ticket invalid (use the copy button): {e}"))?;
        postcard::from_bytes(&bytes).map_err(|e| anyhow::anyhow!("ticket decode: {e}"))
    }
}

/// Compare two byte strings without leaking *where* they differ through timing.
/// Only the length is allowed to affect the running time (the secret's length is
/// public); the byte loop is branch-free.  Never index into the network payload.
fn ct_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff = 0u8;
    for (x, y) in a.iter().zip(b.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

/* ------------------------------------------------------------------ */
/* Wire framing: [tag: u8 | len: u32be | payload: bytes]              */
/* ------------------------------------------------------------------ */

async fn write_msg(w: &mut (impl AsyncWriteExt + Unpin), tag: u8, payload: &[u8]) -> Result<()> {
    if payload.len() > MAX_WIRE_PAYLOAD {
        anyhow::bail!("message too large: {} bytes", payload.len());
    }
    w.write_u8(tag).await?;
    w.write_u32(payload.len() as u32).await?;
    w.write_all(payload).await?;
    Ok(())
}

/// Not cancel safe: dropping the future halfway loses the bytes already read.
/// Never use it directly as a `select!` branch inside a loop.
async fn read_msg(r: &mut (impl AsyncReadExt + Unpin)) -> Result<(u8, Vec<u8>)> {
    read_msg_max(r, MAX_WIRE_PAYLOAD).await
}

async fn read_msg_max(r: &mut (impl AsyncReadExt + Unpin), max: usize) -> Result<(u8, Vec<u8>)> {
    let tag = r.read_u8().await?;
    let len = r.read_u32().await? as usize;
    if len > max {
        anyhow::bail!("message too large: {len} bytes");
    }
    let mut buf = vec![0u8; len];
    r.read_exact(&mut buf).await?;
    Ok((tag, buf))
}

/* ------------------------------------------------------------------ */
/* Public handle                                                        */
/* ------------------------------------------------------------------ */

/// What the network reports to the main loop.
#[derive(Debug)]
pub enum NetEvent {
    /// Loro update and the `peer_id` of the person who made it.
    Op { author: String, update: Vec<u8> },
    /// A peer joined and needs a snapshot of the document.
    SnapshotRequest,
    PeerCount(usize),
    /// JSON metadata with the sender's `peer_id` filled in.
    Meta(Vec<u8>),
    /// The connection to the host is gone (joiner only).
    HostLeft,
}

pub struct Network {
    cmd_tx: mpsc::Sender<NetCmd>,
    task: JoinHandle<()>,
    /// Our own endpoint ID as a display string; embed in outgoing meta messages.
    pub local_peer_id: String,
}

enum NetCmd {
    Op(Vec<u8>),
    Snapshot(Vec<u8>),
    Meta(Vec<u8>),
    Shutdown,
}

/// Outgoing queue of one connected peer.
struct Peer {
    tx: mpsc::UnboundedSender<Vec<u8>>,
    /// Bytes in `tx` that are not written to the stream yet.
    backlog: Arc<AtomicUsize>,
    conn: Connection,
}

type PeerMap = Arc<Mutex<HashMap<EndpointId, Peer>>>;

fn lock_peers(peers: &PeerMap) -> MutexGuard<'_, HashMap<EndpointId, Peer>> {
    peers.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

/// Queue a message for every peer except `skip`. Losing a single op would make
/// a peer's document drift apart for good, so a peer that cannot keep up is
/// disconnected instead; it can join again with the same code.
fn send_to_peers(peers: &PeerMap, skip: Option<EndpointId>, tag: u8, data: &[u8]) {
    lock_peers(peers).retain(|id, peer| {
        if Some(*id) == skip {
            return true;
        }
        if peer.backlog.load(Ordering::Relaxed) + data.len() > MAX_PEER_BACKLOG {
            tracing::warn!("peer {id} is too slow; disconnecting it");
            peer.conn.close(CLOSE_TOO_SLOW.into(), b"too slow");
            return false;
        }
        let mut envelope = Vec::with_capacity(1 + data.len());
        envelope.push(tag);
        envelope.extend_from_slice(data);
        peer.backlog.fetch_add(envelope.len(), Ordering::Relaxed);
        peer.tx.send(envelope).is_ok()
    });
}

impl Network {
    /// Start hosting.  Returns `(Network, session_code)`.
    pub async fn start(
        events: mpsc::Sender<NetEvent>,
    ) -> Result<(Self, String)> {
        let (cmd_tx, cmd_rx) = mpsc::channel(64);

        let memory_lookup = MemoryLookup::new();
        let endpoint = build_endpoint(memory_lookup, true).await?;

        let local_peer_id = format!("{}", endpoint.id());
        let mut secret = [0u8; SECRET_LEN];
        getrandom::fill(&mut secret).map_err(|e| anyhow::anyhow!("join secret: {e}"))?;
        let ticket = Ticket { addr: endpoint.addr(), secret };
        let session_code = ticket.encode()?;
        // Never log the code or the secret: the code *is* the credential.
        tracing::info!("session host: id={}", endpoint.id());

        let peers: PeerMap = Arc::new(Mutex::new(HashMap::new()));
        let task = tokio::spawn(host_run(endpoint, peers, secret, events, cmd_rx));

        Ok((Self { cmd_tx, task, local_peer_id }, session_code))
    }

    /// Join an existing session.  Returns `(Network, initial_snapshot)`.
    pub async fn join(
        session_code: String,
        events: mpsc::Sender<NetEvent>,
    ) -> Result<(Self, Vec<u8>)> {
        let ticket = Ticket::decode(&session_code).map_err(|e| {
            tracing::warn!("session code: {e}");
            JoinError::InvalidCode
        })?;

        let memory_lookup = MemoryLookup::new();
        memory_lookup.add_endpoint_info(ticket.addr.clone());
        let endpoint = build_endpoint(memory_lookup, false).await?;
        tracing::info!("session join: id={}", endpoint.id());

        Self::join_with(endpoint, ticket, events).await
    }

    async fn join_with(
        endpoint: Endpoint,
        ticket: Ticket,
        events: mpsc::Sender<NetEvent>,
    ) -> Result<(Self, Vec<u8>)> {
        let local_peer_id = format!("{}", endpoint.id());
        let (cmd_tx, cmd_rx) = mpsc::channel(64);
        let (snap_tx, snap_rx) = oneshot::channel();
        let task = tokio::spawn(joiner_run(endpoint, ticket, events, cmd_rx, snap_tx));
        let net = Self { cmd_tx, task, local_peer_id };

        /* On every error path `net` is dropped, which stops the task. */
        match tokio::time::timeout(Duration::from_secs(20), snap_rx).await {
            Ok(Ok(snapshot)) => Ok((net, snapshot?)),
            _ => Err(JoinError::Unreachable.into()),
        }
    }

    pub async fn broadcast_op(&self, data: Vec<u8>) {
        let _ = self.cmd_tx.send(NetCmd::Op(data)).await;
    }

    pub async fn broadcast_snapshot(&self, data: Vec<u8>) {
        let _ = self.cmd_tx.send(NetCmd::Snapshot(data)).await;
    }

    pub async fn broadcast_meta(&self, data: Vec<u8>) {
        let _ = self.cmd_tx.send(NetCmd::Meta(data)).await;
    }

    /// Leave and wait (bounded) until the peers have been told, so they see
    /// the end of the session at once instead of after a connection timeout.
    pub async fn shutdown(mut self) {
        let _ = self.cmd_tx.send(NetCmd::Shutdown).await;
        let _ = tokio::time::timeout(Duration::from_secs(3), &mut self.task).await;
    }
}

impl Drop for Network {
    fn drop(&mut self) {
        let _ = self.cmd_tx.try_send(NetCmd::Shutdown);
    }
}

/* ------------------------------------------------------------------ */
/* Endpoint factory                                                     */
/* ------------------------------------------------------------------ */

async fn build_endpoint(memory_lookup: MemoryLookup, accepting: bool) -> Result<Endpoint> {
    let mut builder = Endpoint::builder(presets::N0).address_lookup(memory_lookup);
    if accepting {
        builder = builder.alpns(vec![ALPN.to_vec()]);
    }
    let endpoint = builder.bind().await?;
    /* Without internet access this never completes. Go on after a while:
     * peers on the same network are reachable without a relay. */
    if tokio::time::timeout(Duration::from_secs(8), endpoint.online()).await.is_err() {
        tracing::warn!("no relay reachable; only direct connections will work");
    }
    tracing::info!("endpoint online: relays={:?}", endpoint.addr().relay_urls().collect::<Vec<_>>());
    Ok(endpoint)
}

/* ------------------------------------------------------------------ */
/* Meta helper: inject "peer_id" into a JSON object payload           */
/* ------------------------------------------------------------------ */

fn inject_peer_id(payload: &[u8], peer_id: &str) -> Vec<u8> {
    let Ok(mut val) = serde_json::from_slice::<serde_json::Value>(payload) else {
        return payload.to_vec();
    };
    if let Some(obj) = val.as_object_mut() {
        obj.insert("peer_id".to_string(), serde_json::json!(peer_id));
    }
    serde_json::to_vec(&val).unwrap_or_else(|_| payload.to_vec())
}

/// What joiners receive as TAG_OP: the author's endpoint ID, then the update.
/// All ops reach them through the host, so the connection does not tell.
fn op_from(author: &EndpointId, update: &[u8]) -> Vec<u8> {
    [author.as_bytes(), update].concat()
}

/* ------------------------------------------------------------------ */
/* Host                                                                 */
/* ------------------------------------------------------------------ */

async fn host_run(
    endpoint: Endpoint,
    peers: PeerMap,
    secret: [u8; SECRET_LEN],
    events: mpsc::Sender<NetEvent>,
    mut cmd_rx: mpsc::Receiver<NetCmd>,
) {
    let me = endpoint.id();
    loop {
        tokio::select! {
            // Outgoing: broadcast op/snapshot/meta from local user to all peers.
            cmd_opt = cmd_rx.recv() => {
                let Some(cmd) = cmd_opt else { break };
                match cmd {
                    NetCmd::Op(d)       => send_to_peers(&peers, None, TAG_OP,   &op_from(&me, &d)),
                    NetCmd::Snapshot(d) => send_to_peers(&peers, None, TAG_SNAP, &d),
                    NetCmd::Meta(d)     => send_to_peers(&peers, None, TAG_META, &d),
                    NetCmd::Shutdown    => break,
                }
            }

            // Incoming: accept a new joiner connection.
            incoming_opt = endpoint.accept() => {
                let Some(incoming) = incoming_opt else { break };
                let accepting = match incoming.accept() {
                    Ok(a)  => a,
                    Err(e) => { tracing::warn!("accept error: {e}"); continue; }
                };

                // Finish the handshake in its own task so a slow or hostile
                // handshake cannot stall broadcasting to the other peers.
                let events2 = events.clone();
                let peers2  = peers.clone();
                tokio::spawn(async move {
                    let conn: Connection = match accepting.await {
                        Ok(c)  => c,
                        Err(e) => { tracing::warn!("connecting error: {e}"); return; }
                    };
                    let peer_id = conn.remote_id();

                    // Authenticate first.  Nothing below this point runs for a
                    // caller that cannot prove it holds the session code: no peer
                    // map entry, no snapshot request, no document data.  Bounded
                    // in time so a silent connection cannot pin this task forever;
                    // on every failure path `conn` is dropped, which closes it.
                    let hello = tokio::time::timeout(HELLO_TIMEOUT, async {
                        let (send, mut recv) = conn.accept_bi().await?;
                        let (tag, payload) = read_msg_max(&mut recv, SECRET_LEN).await?;
                        anyhow::Ok((send, recv, tag, payload))
                    })
                    .await;
                    let (send, recv, tag, payload) = match hello {
                        Ok(Ok(v))  => v,
                        Ok(Err(e)) => { tracing::warn!("rejecting peer {peer_id}: handshake failed: {e}"); return; }
                        Err(_)     => { tracing::warn!("rejecting peer {peer_id}: handshake timed out"); return; }
                    };
                    if tag != TAG_HELLO {
                        tracing::warn!("rejecting peer {peer_id}: expected HELLO, got tag {tag:#04x}");
                        return;
                    }
                    // Constant-time; a wrong-length payload simply fails to match.
                    if !ct_eq(&payload, &secret) {
                        tracing::warn!("rejecting peer {peer_id}: invalid join secret");
                        conn.close(CLOSE_WRONG_CODE.into(), b"wrong session code");
                        return;
                    }

                    let (tx, peer_rx) = mpsc::unbounded_channel();
                    let backlog = Arc::new(AtomicUsize::new(0));
                    {
                        let mut map = lock_peers(&peers2);
                        // A second connection with the same identity would share
                        // the map entry and tear it down for both.
                        if map.len() >= MAX_PEERS || map.contains_key(&peer_id) {
                            tracing::warn!("rejecting peer {peer_id}: session full or already joined");
                            conn.close(CLOSE_FULL.into(), b"session full");
                            return;
                        }
                        map.insert(peer_id, Peer { tx, backlog: backlog.clone(), conn });
                    }
                    tracing::info!("joiner connected: {peer_id}");

                    // Only now ask the app for a snapshot for the new joiner.
                    let _ = events2.send(NetEvent::SnapshotRequest).await;
                    emit_peer_count(&events2, &peers2).await;
                    // Lets the others introduce themselves to the newcomer.
                    let joined = peer_meta("joined", &peer_id);
                    send_to_peers(&peers2, Some(peer_id), TAG_META, &joined);

                    if let Err(e) = host_handle_peer(send, recv, peer_rx, &backlog, &events2, &peers2, peer_id).await {
                        tracing::debug!("peer {peer_id} disconnected: {e}");
                    }
                    lock_peers(&peers2).remove(&peer_id);
                    tracing::info!("joiner disconnected: {peer_id}");
                    let left = peer_meta("left", &peer_id);
                    send_to_peers(&peers2, None, TAG_META, &left);
                    let _ = events2.send(NetEvent::Meta(left)).await;
                    emit_peer_count(&events2, &peers2).await;
                });
            }
        }
    }

    endpoint.close().await;
    tracing::info!("host stopped");
}

fn peer_meta(kind: &str, peer_id: &EndpointId) -> Vec<u8> {
    serde_json::json!({ "type": kind, "peer_id": peer_id.to_string() }).to_string().into_bytes()
}

/// Called when peer count changes; sends the count to the app layer.
async fn emit_peer_count(events: &mpsc::Sender<NetEvent>, peers: &PeerMap) {
    let count = lock_peers(peers).len();
    let _ = events.send(NetEvent::PeerCount(count)).await;
}

/// Runs only after the HELLO carried a valid join secret; `send`/`recv` are the
/// already-accepted streams of that authenticated connection. Returns when
/// either direction ends.
async fn host_handle_peer(
    mut send: impl AsyncWriteExt + Unpin + Send,
    mut recv: impl AsyncReadExt + Unpin + Send,
    mut peer_rx: mpsc::UnboundedReceiver<Vec<u8>>,
    backlog: &AtomicUsize,
    events: &mpsc::Sender<NetEvent>,
    peers: &PeerMap,
    my_peer_id: EndpointId,
) -> Result<()> {
    let peer_id_str = format!("{my_peer_id}");

    // Forward snapshot / ops / meta destined for this peer.
    let writer = async {
        while let Some(envelope) = peer_rx.recv().await {
            write_msg(&mut send, envelope[0], &envelope[1..]).await?;
            backlog.fetch_sub(envelope.len(), Ordering::Relaxed);
        }
        anyhow::Ok(())
    };

    // Receive messages from this peer: forward to app and relay to others
    // (star topology).
    let reader = async {
        loop {
            // Leave room for the author, so that every op can be relayed.
            let (tag, payload) = read_msg_max(&mut recv, MAX_WIRE_PAYLOAD - AUTHOR_LEN).await?;
            match tag {
                TAG_OP => {
                    send_to_peers(peers, Some(my_peer_id), TAG_OP, &op_from(&my_peer_id, &payload));
                    let op = NetEvent::Op { author: peer_id_str.clone(), update: payload };
                    let _ = events.send(op).await;
                }
                TAG_META => {
                    // Inject the source peer's ID into the JSON before forwarding.
                    let relayed = inject_peer_id(&payload, &peer_id_str);
                    let _ = events.send(NetEvent::Meta(relayed.clone())).await;
                    send_to_peers(peers, Some(my_peer_id), TAG_META, &relayed);
                }
                _ => {}
            }
        }
    };

    tokio::select! {
        r = writer => r,
        r = reader => r,
    }
}

/* ------------------------------------------------------------------ */
/* Joiner                                                               */
/* ------------------------------------------------------------------ */

async fn joiner_run(
    endpoint: Endpoint,
    ticket: Ticket,
    events: mpsc::Sender<NetEvent>,
    mut cmd_rx: mpsc::Receiver<NetCmd>,
    snap_tx: oneshot::Sender<Result<Vec<u8>, JoinError>>,
) {
    let conn = tokio::select! {
        r = connect_with_retry(&endpoint, &ticket.addr) => r,
        // Nothing but Shutdown can arrive before join() has returned.
        _ = cmd_rx.recv() => { endpoint.close().await; return; }
    };
    let conn = match conn {
        Ok(c)  => c,
        Err(e) => {
            tracing::error!("could not connect to host: {e}");
            let _ = snap_tx.send(Err(JoinError::Unreachable));
            endpoint.close().await;
            return;
        }
    };
    tracing::info!("connected to host");

    let mut snap_tx = Some(snap_tx);
    if let Err(e) = joiner_talk(&conn, &ticket.secret, &events, &mut cmd_rx, &mut snap_tx).await {
        tracing::debug!("connection to host ended: {e}");
        match snap_tx {
            None => { let _ = events.send(NetEvent::HostLeft).await; }
            Some(tx) => {
                let code = match conn.close_reason() {
                    Some(ConnectionError::ApplicationClosed(c)) => c.error_code.into_inner(),
                    _ => 0,
                };
                let _ = tx.send(Err(match u32::try_from(code) {
                    Ok(CLOSE_WRONG_CODE) => JoinError::WrongCode,
                    Ok(CLOSE_FULL)       => JoinError::Full,
                    _                    => JoinError::Unreachable,
                }));
            }
        }
    }

    endpoint.close().await;
    tracing::info!("joiner stopped");
}

/// Exchange messages with the host until we leave (Ok) or the connection
/// breaks (Err). `snap_tx` is taken once the snapshot has arrived.
async fn joiner_talk(
    conn: &Connection,
    secret: &[u8],
    events: &mpsc::Sender<NetEvent>,
    cmd_rx: &mut mpsc::Receiver<NetCmd>,
    snap_tx: &mut Option<oneshot::Sender<Result<Vec<u8>, JoinError>>>,
) -> Result<()> {
    // Joiner opens the bi-directional stream and writes TAG_HELLO first.
    // iroh requires the opener to write before the acceptor can see the stream.
    // The HELLO payload is the join secret from the session code; the host sends
    // nothing until it matches.
    let (mut send, mut recv) = conn.open_bi().await?;
    write_msg(&mut send, TAG_HELLO, secret).await?;

    // Forward outgoing ops / snapshots / meta to the host.
    let writer = async {
        loop {
            match cmd_rx.recv().await {
                Some(NetCmd::Op(d))       => write_msg(&mut send, TAG_OP,   &d).await?,
                Some(NetCmd::Snapshot(d)) => write_msg(&mut send, TAG_SNAP, &d).await?,
                Some(NetCmd::Meta(d))     => write_msg(&mut send, TAG_META, &d).await?,
                Some(NetCmd::Shutdown) | None => return anyhow::Ok(()),
            }
        }
    };

    // Receive snapshot / ops / meta from the host.
    let reader = async {
        // Messages can overtake the snapshot. Nobody drains `events` before
        // join() has returned, so keep them here until then.
        let mut early = vec![NetEvent::PeerCount(1)];
        loop {
            let (tag, payload) = read_msg(&mut recv).await?;
            let event = match tag {
                TAG_SNAP => {
                    if let Some(tx) = snap_tx.take() {
                        let _ = tx.send(Ok(payload));
                        for event in early.drain(..) {
                            let _ = events.send(event).await;
                        }
                    }
                    continue;
                }
                TAG_OP => {
                    let Some((author, update)) = payload.split_first_chunk::<AUTHOR_LEN>() else {
                        anyhow::bail!("op without an author");
                    };
                    let author = EndpointId::from_bytes(author)?.to_string();
                    NetEvent::Op { author, update: update.to_vec() }
                }
                // Peer_id is already injected by the host relay.
                TAG_META => NetEvent::Meta(payload),
                _ => continue,
            };
            if snap_tx.is_some() {
                early.push(event);
            } else {
                let _ = events.send(event).await;
            }
        }
    };

    tokio::select! {
        r = writer => r?,
        r = reader => return r,
    }

    // We are leaving: let the last edits reach the host before hanging up.
    let _ = send.finish();
    let _ = tokio::time::timeout(Duration::from_secs(1), send.stopped()).await;
    Ok(())
}

async fn connect_with_retry(endpoint: &Endpoint, host_addr: &EndpointAddr) -> Result<Connection> {
    let mut last_err = anyhow::anyhow!("no attempts");
    for attempt in 0..5 {
        if attempt > 0 {
            tokio::time::sleep(Duration::from_secs(3)).await;
            tracing::info!("connect retry {attempt}/4…");
        }
        match endpoint.connect(host_addr.clone(), ALPN).await {
            Ok(conn) => {
                tracing::info!("iroh connect succeeded on attempt {attempt}");
                return Ok(conn);
            }
            Err(e) => {
                tracing::warn!("connect attempt {attempt}: {e}");
                last_err = e.into();
            }
        }
    }
    Err(last_err)
}

#[cfg(test)]
mod tests {
    use super::*;

    // ---- Ticket::decode security ----------------------------------------

    #[test]
    fn ticket_decode_rejects_oversized_raw_input() {
        // Pre-filter guard: huge input rejected before allocation.
        let huge = "a".repeat(MAX_TICKET_BYTES * 2 + 1);
        let err = Ticket::decode(&huge).unwrap_err();
        assert!(err.to_string().contains("ticket too large"), "got: {err}");
    }

    #[test]
    fn ticket_decode_rejects_at_post_filter_limit() {
        // Input fits the pre-filter but cleaned string exceeds MAX_TICKET_BYTES.
        let just_over = "a".repeat(MAX_TICKET_BYTES + 1);
        let err = Ticket::decode(&just_over).unwrap_err();
        assert!(err.to_string().contains("ticket too large"), "got: {err}");
    }

    #[test]
    fn ticket_decode_empty_input_errors() {
        // Empty input: empty cleaned string → postcard decode fails (not a panic).
        let err = Ticket::decode("").unwrap_err();
        assert!(!err.to_string().is_empty());
    }

    // ---- Ticket shape ---------------------------------------------------

    /// Mirrors the `secret` field of `Ticket`.  `Ticket` itself cannot be built
    /// in a unit test (it needs a live `EndpointAddr`), so pin down the part of
    /// the encoding this change added: postcard writes a fixed-size byte array
    /// inline, with no length prefix, so the secret costs exactly 32 bytes.
    #[derive(Serialize, Deserialize, PartialEq, Debug)]
    struct SecretProbe {
        secret: [u8; SECRET_LEN],
    }

    #[test]
    fn ticket_secret_is_32_fixed_bytes() {
        let probe = SecretProbe { secret: [0xA5; SECRET_LEN] };
        let bytes = postcard::to_stdvec(&probe).unwrap();
        assert_eq!(bytes.len(), SECRET_LEN);
        let back: SecretProbe = postcard::from_bytes(&bytes).unwrap();
        assert_eq!(back, probe);
    }

    #[test]
    fn ticket_decode_rejects_truncated_secret() {
        // A ticket-shaped blob whose secret is one byte short must fail to
        // decode rather than deserialise into something usable.
        let short = postcard::to_stdvec(&[0u8; SECRET_LEN - 1]).unwrap();
        let mut code = data_encoding::BASE32_NOPAD.encode(&short);
        code.make_ascii_lowercase();
        assert!(Ticket::decode(&code).is_err());
    }

    // ---- Constant-time secret comparison --------------------------------

    #[test]
    fn ct_eq_accepts_identical_secrets() {
        let a = [7u8; SECRET_LEN];
        let b = [7u8; SECRET_LEN];
        assert!(ct_eq(&a, &b));
    }

    #[test]
    fn ct_eq_rejects_single_bit_difference() {
        let a = [0u8; SECRET_LEN];
        let mut b = [0u8; SECRET_LEN];
        b[SECRET_LEN - 1] = 0x01;
        assert!(!ct_eq(&a, &b));
        // Differing in the very first byte must be rejected just the same.
        let mut c = [0u8; SECRET_LEN];
        c[0] = 0x80;
        assert!(!ct_eq(&a, &c));
    }

    #[test]
    fn ct_eq_rejects_wrong_length_payload() {
        let secret = [3u8; SECRET_LEN];
        // Empty payload: what a pre-secret (ALPN /0) joiner would send.
        assert!(!ct_eq(&[], &secret));
        // Correct prefix, short: must not be accepted, must not panic.
        assert!(!ct_eq(&secret[..SECRET_LEN - 1], &secret));
        // Correct prefix, too long.
        let mut long = secret.to_vec();
        long.push(0);
        assert!(!ct_eq(&long, &secret));
    }

    #[test]
    fn ct_eq_empty_slices_are_equal() {
        assert!(ct_eq(&[], &[]));
    }

    // ---- inject_peer_id -------------------------------------------------

    #[test]
    fn inject_peer_id_inserts_field() {
        let payload = br#"{"type":"cursor","offset":5}"#;
        let result = inject_peer_id(payload, "peer42");
        let val: serde_json::Value = serde_json::from_slice(&result).unwrap();
        assert_eq!(val["peer_id"], "peer42");
        assert_eq!(val["type"], "cursor");
        assert_eq!(val["offset"], 5);
    }

    #[test]
    fn inject_peer_id_preserves_existing_fields() {
        let payload = br#"{"a":1,"b":2}"#;
        let result = inject_peer_id(payload, "p");
        let val: serde_json::Value = serde_json::from_slice(&result).unwrap();
        assert_eq!(val["a"], 1);
        assert_eq!(val["b"], 2);
        assert_eq!(val["peer_id"], "p");
    }

    #[test]
    fn inject_peer_id_overwrites_existing_peer_id() {
        let payload = br#"{"peer_id":"old"}"#;
        let result = inject_peer_id(payload, "new");
        let val: serde_json::Value = serde_json::from_slice(&result).unwrap();
        assert_eq!(val["peer_id"], "new");
    }

    #[test]
    fn inject_peer_id_passthrough_invalid_json() {
        let payload = b"not json at all";
        let result = inject_peer_id(payload, "p");
        assert_eq!(result, payload);
    }

    #[test]
    fn inject_peer_id_passthrough_non_object() {
        let payload = b"[1,2,3]";
        let result = inject_peer_id(payload, "p");
        let val: serde_json::Value = serde_json::from_slice(&result).unwrap();
        assert!(val.is_array());
    }

    // ---- Wire framing ---------------------------------------------------

    #[tokio::test]
    async fn wire_roundtrip_op_tag() {
        let (mut w, mut r) = tokio::io::duplex(256);
        write_msg(&mut w, TAG_OP, b"hello world").await.unwrap();
        let (tag, payload) = read_msg(&mut r).await.unwrap();
        assert_eq!(tag, TAG_OP);
        assert_eq!(payload, b"hello world");
    }

    #[tokio::test]
    async fn wire_roundtrip_empty_payload() {
        let (mut w, mut r) = tokio::io::duplex(64);
        write_msg(&mut w, TAG_OP, &[]).await.unwrap();
        let (tag, payload) = read_msg(&mut r).await.unwrap();
        assert_eq!(tag, TAG_OP);
        assert!(payload.is_empty());
    }

    #[tokio::test]
    async fn read_msg_rejects_oversized_len_header() {
        let (mut w, mut r) = tokio::io::duplex(64);
        w.write_u8(TAG_OP).await.unwrap();
        w.write_u32((MAX_WIRE_PAYLOAD + 1) as u32).await.unwrap();
        drop(w);
        let err = read_msg(&mut r).await.unwrap_err();
        assert!(err.to_string().contains("too large"), "got: {err}");
    }

    #[tokio::test]
    async fn write_msg_rejects_oversized_payload() {
        let (mut w, _r) = tokio::io::duplex(64);
        let large = vec![0u8; MAX_WIRE_PAYLOAD + 1];
        let err = write_msg(&mut w, TAG_OP, &large).await.unwrap_err();
        assert!(err.to_string().contains("too large"), "got: {err}");
    }

    // ---- Host and joiner over real loopback connections -----------------

    /// Endpoint on 127.0.0.1 without relays or discovery, so nothing leaves the machine.
    async fn local_endpoint() -> Endpoint {
        Endpoint::builder(presets::Minimal)
            .relay_mode(iroh::RelayMode::Disabled)
            .clear_ip_transports()
            .bind_addr("127.0.0.1:0")
            .unwrap()
            .alpns(vec![ALPN.to_vec()])
            .bind()
            .await
            .unwrap()
    }

    /// Start a host whose app side answers snapshot requests with `b"SNAP"`.
    async fn local_host() -> (Arc<Network>, EndpointAddr, mpsc::Receiver<NetEvent>) {
        let endpoint = local_endpoint().await;
        let addr = EndpointAddr::new(endpoint.id()).with_ip_addr(endpoint.bound_sockets()[0]);
        let (events, mut raw_rx) = mpsc::channel(64);
        let (cmd_tx, cmd_rx) = mpsc::channel(64);
        let local_peer_id = endpoint.id().to_string();
        let task = tokio::spawn(host_run(endpoint, PeerMap::default(), [7; SECRET_LEN], events, cmd_rx));
        let net = Arc::new(Network { cmd_tx, task, local_peer_id });

        let (app_tx, app_rx) = mpsc::channel(4096);
        let net2 = net.clone();
        tokio::spawn(async move {
            while let Some(event) = raw_rx.recv().await {
                match event {
                    NetEvent::SnapshotRequest => net2.broadcast_snapshot(b"SNAP".to_vec()).await,
                    event => { let _ = app_tx.send(event).await; }
                }
            }
        });
        (net, addr, app_rx)
    }

    async fn local_join(
        addr: &EndpointAddr,
        secret: u8,
    ) -> Result<(Network, Vec<u8>, mpsc::Receiver<NetEvent>)> {
        let ticket = Ticket { addr: addr.clone(), secret: [secret; SECRET_LEN] };
        let (tx, rx) = mpsc::channel(64);
        let (net, snap) = Network::join_with(local_endpoint().await, ticket, tx).await?;
        Ok((net, snap, rx))
    }

    /// Next event that satisfies `want`, skipping others; panics after ten seconds.
    async fn wait_for(rx: &mut mpsc::Receiver<NetEvent>, want: impl Fn(&NetEvent) -> bool) -> NetEvent {
        tokio::time::timeout(Duration::from_secs(10), async {
            loop {
                let event = rx.recv().await.expect("network stopped");
                if want(&event) {
                    return event;
                }
            }
        })
        .await
        .expect("event did not arrive")
    }

    fn is_meta(event: &NetEvent, kind: &str) -> bool {
        matches!(event, NetEvent::Meta(m)
            if serde_json::from_slice::<serde_json::Value>(m).unwrap()["type"] == kind)
    }

    #[tokio::test]
    async fn host_and_joiners_exchange_ops() {
        let (host, addr, mut host_rx) = local_host().await;
        let (a, snap, mut a_rx) = local_join(&addr, 7).await.unwrap();
        assert_eq!(snap, b"SNAP");
        let (b, _, mut b_rx) = local_join(&addr, 7).await.unwrap();
        wait_for(&mut a_rx, |e| is_meta(e, "joined")).await;

        a.broadcast_op(b"from a".to_vec()).await;
        let is_op = |e: &NetEvent, by: &Network, text: &[u8]| {
            matches!(e, NetEvent::Op { author, update } if *author == by.local_peer_id && update == text)
        };
        wait_for(&mut host_rx, |e| is_op(e, &a, b"from a")).await;
        wait_for(&mut b_rx, |e| is_op(e, &a, b"from a")).await;
        host.broadcast_op(b"from host".to_vec()).await;
        wait_for(&mut a_rx, |e| is_op(e, &host, b"from host")).await;

        // B leaves right after typing: the edit still arrives, and everyone hears about it.
        b.broadcast_op(b"last words".to_vec()).await;
        b.shutdown().await;
        wait_for(&mut host_rx, |e| matches!(e, NetEvent::Op { update: d, .. } if d == b"last words")).await;
        wait_for(&mut a_rx, |e| is_meta(e, "left")).await;
        wait_for(&mut host_rx, |e| is_meta(e, "left")).await;
        wait_for(&mut host_rx, |e| matches!(e, NetEvent::PeerCount(1))).await;

        // The host leaves: A is told at once.
        host.cmd_tx.send(NetCmd::Shutdown).await.unwrap();
        wait_for(&mut a_rx, |e| matches!(e, NetEvent::HostLeft)).await;
    }

    /// Replace All sends one op per match: thousands at once, none may be dropped.
    #[tokio::test]
    async fn burst_of_ops_arrives_complete() {
        let (host, addr, _host_rx) = local_host().await;
        let (_a, _, mut a_rx) = local_join(&addr, 7).await.unwrap();
        for i in 0..3000u32 {
            host.broadcast_op(i.to_be_bytes().to_vec()).await;
        }
        for i in 0..3000u32 {
            let event = wait_for(&mut a_rx, |e| matches!(e, NetEvent::Op { .. })).await;
            assert!(matches!(event, NetEvent::Op { update: d, .. } if d == i.to_be_bytes()), "op {i} missing");
        }
    }

    #[tokio::test]
    async fn wrong_secret_is_rejected_with_a_reason() {
        let (_host, addr, mut host_rx) = local_host().await;
        let err = local_join(&addr, 8).await.err().unwrap();
        assert_eq!(err.downcast_ref(), Some(&JoinError::WrongCode));
        assert!(host_rx.try_recv().is_err(), "the app must not hear about it");
    }

    #[tokio::test]
    async fn ninth_peer_is_told_the_session_is_full() {
        let (_host, addr, _host_rx) = local_host().await;
        let mut joined = Vec::new();
        for _ in 0..MAX_PEERS {
            joined.push(local_join(&addr, 7).await.unwrap());
        }
        let err = local_join(&addr, 7).await.err().unwrap();
        assert_eq!(err.downcast_ref(), Some(&JoinError::Full));
    }

    /// Connections that never say hello must neither block others nor stay open.
    #[tokio::test]
    async fn silent_and_oversized_hello_do_not_disturb() {
        let (_host, addr, _host_rx) = local_host().await;
        let silent_ep = local_endpoint().await;
        let silent = silent_ep.connect(addr.clone(), ALPN).await.unwrap();

        let loud_ep = local_endpoint().await;
        let loud = loud_ep.connect(addr.clone(), ALPN).await.unwrap();
        let (mut send, _recv) = loud.open_bi().await.unwrap();
        send.write_u8(TAG_HELLO).await.unwrap();
        send.write_u32(MAX_WIRE_PAYLOAD as u32).await.unwrap();
        tokio::time::timeout(Duration::from_secs(5), loud.closed()).await.expect("oversized hello accepted");

        local_join(&addr, 7).await.unwrap();
        tokio::time::timeout(HELLO_TIMEOUT + Duration::from_secs(5), silent.closed())
            .await
            .expect("silent connection kept open");
    }

    /// A message that arrives in pieces while others go out must not be lost.
    #[tokio::test]
    async fn split_message_survives_concurrent_sending() {
        let endpoint = local_endpoint().await;
        let (peer_send, mut out) = tokio::io::duplex(1024);
        let (mut input, peer_recv) = tokio::io::duplex(1024);
        let (tx, rx) = mpsc::unbounded_channel();
        let (events, mut events_rx) = mpsc::channel(8);
        let id = endpoint.id();
        tokio::spawn(async move {
            let backlog = AtomicUsize::new(100);
            host_handle_peer(peer_send, peer_recv, rx, &backlog, &events, &PeerMap::default(), id).await
        });

        input.write_all(&[TAG_OP, 0, 0]).await.unwrap(); // first half of the header
        tokio::time::sleep(Duration::from_millis(50)).await;
        tx.send(vec![TAG_OP, b'x']).unwrap();
        assert_eq!(read_msg(&mut out).await.unwrap(), (TAG_OP, b"x".to_vec()));
        input.write_all(&[0, 3, b'a', b'b', b'c']).await.unwrap();

        let event = tokio::time::timeout(Duration::from_secs(5), events_rx.recv()).await.unwrap();
        assert!(matches!(event, Some(NetEvent::Op { update: d, .. }) if d == b"abc"));
    }

    /// A peer that stops reading is disconnected instead of silently losing ops.
    #[tokio::test]
    async fn slow_peer_is_disconnected() {
        let (host, addr, _host_rx) = local_host().await;
        let ep = local_endpoint().await;
        let conn = ep.connect(addr, ALPN).await.unwrap();
        let (mut send, _never_read) = conn.open_bi().await.unwrap();
        write_msg(&mut send, TAG_HELLO, &[7; SECRET_LEN]).await.unwrap();
        tokio::time::sleep(Duration::from_millis(300)).await;
        for _ in 0..(MAX_PEER_BACKLOG / MAX_WIRE_PAYLOAD + 2) {
            host.broadcast_op(vec![0; MAX_WIRE_PAYLOAD]).await;
        }
        let reason = tokio::time::timeout(Duration::from_secs(10), conn.closed()).await.unwrap();
        assert!(matches!(reason, ConnectionError::ApplicationClosed(c)
            if c.error_code == CLOSE_TOO_SLOW.into()));
    }
}
