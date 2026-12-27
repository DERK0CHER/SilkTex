mod doc;
mod net;

use anyhow::Result;
use doc::Document;
use net::{JoinError, NetEvent, Network};
use serde::{Deserialize, Serialize};
use serde_json::json;
use std::time::Duration;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::sync::mpsc;

/* ------------------------------------------------------------------ */
/* IPC protocol types                                                   */
/* ------------------------------------------------------------------ */

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
#[serde(tag = "cmd", rename_all = "snake_case")]
enum Command {
    CreateSession { doc_id: String, content: String },
    JoinSession   { doc_id: String, session_id: String },
    /* seen: `seq` of the last remote_op the editor had applied when the user typed this. */
    Op            { doc_id: String, seen: u64, retain: usize, insert: Option<String>, delete: Option<usize> },
    SetName       { name: String },
    Cursor        { doc_id: String, offset: usize },
    Shutdown,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
#[serde(deny_unknown_fields)]
pub struct TextOp {
    pub retain: usize,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub insert: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub delete: Option<usize>,
}

#[derive(Serialize)]
#[serde(tag = "event", rename_all = "snake_case")]
enum Event<'a> {
    SessionReady  { doc_id: &'a str, session_id: &'a str },
    /* See doc::RemoteOp for seq and base_seq; peer_id is the author. */
    RemoteOp      { doc_id: &'a str, seq: u64, base_seq: u64, peer_id: String, #[serde(flatten)] op: TextOp },
    Snapshot      { doc_id: &'a str, content: String },
    PeerCount     { doc_id: &'a str, count: usize },
    RemoteCursor  { doc_id: &'a str, peer_id: String, offset: usize },
    PeerName      { peer_id: String, name: String },
    PeerLeft      { peer_id: String },
    /* The host ended the session or the connection to it broke. */
    HostLeft      { doc_id: &'a str },
    Error         { code: &'static str, msg: String },
}

/// Queue of lines for stdout. Writing happens in a task of its own: if the main
/// loop blocked on a full stdout pipe it would stop reading stdin, and an editor
/// that is itself blocked writing to us would freeze for good.
type Out = mpsc::UnboundedSender<String>;

/// Returns false once the editor has closed its end.
fn emit(out: &Out, ev: &Event<'_>) -> bool {
    match serde_json::to_string(ev) {
        Ok(s) => out.send(s + "\n").is_ok(),
        Err(e) => {
            eprintln!("emit error: {e}");
            true
        }
    }
}

async fn write_stdout(mut lines: mpsc::UnboundedReceiver<String>) {
    let mut stdout = tokio::io::stdout();
    while let Some(line) = lines.recv().await {
        if stdout.write_all(line.as_bytes()).await.is_err() || stdout.flush().await.is_err() {
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Main                                                                 */
/* ------------------------------------------------------------------ */

/// The running session plus the document and name that go with it.
struct Session {
    doc_id: String,
    doc: Document,
    network: Option<Network>,
    /// Network events. Replaced together with the network, so nothing from an
    /// earlier session can reach the document of the current one.
    events: mpsc::Receiver<NetEvent>,
    name: Option<String>,
}

impl Session {
    async fn broadcast_name(&self) {
        if let (Some(net), Some(name)) = (&self.network, &self.name) {
            let payload = json!({ "type": "name", "peer_id": net.local_peer_id, "name": name });
            net.broadcast_meta(payload.to_string().into_bytes()).await;
        }
    }
}

#[tokio::main]
async fn main() -> Result<()> {
    tracing_subscriber::fmt()
        .with_writer(std::io::stderr)
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env()
                .unwrap_or_else(|_| "warn".into()),
        )
        .init();

    /* Security boundary: silktex-node is intentionally content-only.
     * It accepts document text/CRDT updates over stdin and iroh, but has no
     * filesystem commands, file paths, shell execution, or project traversal API. */
    let (out, out_rx) = mpsc::unbounded_channel();
    let writer = tokio::spawn(write_stdout(out_rx));

    let mut session = Session {
        doc_id: String::new(),
        doc: Document::new(),
        network: None,
        events: mpsc::channel(1).1,
        name: None,
    };

    /* IPC command loop — read JSON lines from stdin. */
    let mut lines = BufReader::new(tokio::io::stdin()).lines();

    loop {
        let go_on = tokio::select! {
            Some(event) = session.events.recv() => on_net_event(&mut session, event, &out).await,

            line = lines.next_line() => match line {
                Ok(Some(line)) if line.trim().is_empty() => true,
                Ok(Some(line)) => match serde_json::from_str(&line) {
                    Ok(Command::Shutdown) => false,
                    Ok(cmd) => on_command(&mut session, cmd, &out).await,
                    Err(e)  => emit(&out, &Event::Error { code: "internal", msg: format!("parse: {e}") }),
                },
                /* The editor is gone; without it nobody could end the session. */
                Ok(None) => false,
                Err(e) => { eprintln!("stdin: {e}"); false }
            },
        };
        if !go_on { break; }
    }

    if let Some(net) = session.network.take() {
        net.shutdown().await;
    }
    drop(out);
    let _ = tokio::time::timeout(Duration::from_secs(1), writer).await;
    /* Not `return`: dropping the runtime would wait for the blocking stdin read. */
    std::process::exit(0);
}

/// Handle one event from the network. Returns false when the editor is gone.
async fn on_net_event(session: &mut Session, event: NetEvent, out: &Out) -> bool {
    match event {
        NetEvent::Op { author, update } => match session.doc.apply_update(&update, &author) {
            Ok(Some(r)) => emit(out, &Event::RemoteOp {
                doc_id: &session.doc_id, seq: r.seq, base_seq: r.base_seq, peer_id: r.author, op: r.op,
            }),
            Ok(None) => true,
            Err(e) => {
                eprintln!("apply_update: {e}");
                true
            }
        },
        NetEvent::SnapshotRequest => {
            if let Some(net) = &session.network {
                net.broadcast_snapshot(session.doc.export_snapshot()).await;
            }
            true
        }
        NetEvent::PeerCount(count) => {
            emit(out, &Event::PeerCount { doc_id: &session.doc_id, count })
        }
        NetEvent::HostLeft => {
            session.network = None;
            emit(out, &Event::HostLeft { doc_id: &session.doc_id })
        }
        NetEvent::Meta(json) => {
            /* Cursor / name update from a remote peer — peer_id already injected. */
            let Ok(val) = serde_json::from_slice::<serde_json::Value>(&json) else { return true };
            let text = |key: &str| val.get(key).and_then(|v| v.as_str()).unwrap_or("");
            let peer_id = text("peer_id").to_string();
            match text("type") {
                "cursor" => {
                    let offset = val.get("offset").and_then(|v| v.as_u64()).unwrap_or(0) as usize;
                    emit(out, &Event::RemoteCursor { doc_id: &session.doc_id, peer_id, offset })
                }
                "name" => {
                    /* Peer-controlled; keep it short and on one line for the UI. */
                    let name: String =
                        text("name").chars().filter(|c| !c.is_control()).take(64).collect();
                    emit(out, &Event::PeerName { peer_id, name })
                }
                "left" => {
                    session.doc.forget_author(&peer_id);
                    emit(out, &Event::PeerLeft { peer_id })
                }
                "joined" => {
                    session.broadcast_name().await;
                    true
                }
                _ => true,
            }
        }
    }
}

/// Handle one command from the editor. Returns false when the editor is gone.
async fn on_command(session: &mut Session, cmd: Command, out: &Out) -> bool {
    match cmd {
        Command::CreateSession { doc_id, content } => {
            let net_tx = start_session(session, doc_id).await;
            let started = match session.doc.set_content(&content) {
                Ok(()) => Network::start(net_tx).await,
                Err(e) => Err(e),
            };
            match started {
                Ok((net, session_code)) => {
                    session.network = Some(net);
                    emit(out, &Event::SessionReady {
                        doc_id: &session.doc_id, session_id: &session_code,
                    })
                }
                Err(e) => emit(out, &Event::Error { code: "create", msg: e.to_string() }),
            }
        }

        Command::JoinSession { doc_id, session_id } => {
            let net_tx = start_session(session, doc_id).await;
            let (net, snapshot) = match Network::join(session_id.clone(), net_tx).await {
                Ok(r) => r,
                Err(e) => {
                    let code = e.downcast_ref::<JoinError>().map_or("join", |j| j.code());
                    return emit(out, &Event::Error { code, msg: e.to_string() });
                }
            };
            if let Err(e) = session.doc.apply_snapshot(&snapshot) {
                net.shutdown().await;
                return emit(out, &Event::Error { code: "join", msg: format!("snapshot: {e}") });
            }
            session.network = Some(net);
            let content = session.doc.get_content().replace('\0', "\u{FFFD}");
            emit(out, &Event::Snapshot { doc_id: &session.doc_id, content })
                /* Emit SessionReady for the joiner so the C layer enters session state. */
                && emit(out, &Event::SessionReady { doc_id: &session.doc_id, session_id: &session_id })
        }

        Command::Op { doc_id, seen, retain, insert, delete } => {
            if doc_id != session.doc_id {
                return emit(out, &Event::Error {
                    code: "internal",
                    msg: "op rejected: document is not the active collaboration session".into(),
                });
            }
            match session.doc.apply_op(&TextOp { retain, insert, delete }, seen) {
                Ok((update, catch_up)) => {
                    if let Some(net) = &session.network {
                        net.broadcast_op(update).await;
                    }
                    catch_up.is_none_or(|r| emit(out, &Event::RemoteOp {
                        doc_id: &session.doc_id, seq: r.seq, base_seq: r.base_seq, peer_id: r.author, op: r.op,
                    }))
                }
                Err(e) => emit(out, &Event::Error { code: "internal", msg: e.to_string() }),
            }
        }

        Command::SetName { name } => {
            session.name = Some(name);
            session.broadcast_name().await;
            true
        }

        Command::Cursor { doc_id, offset } => {
            if let Some(net) = session.network.as_ref().filter(|_| doc_id == session.doc_id) {
                let payload = json!({ "type": "cursor", "peer_id": net.local_peer_id, "offset": offset });
                net.broadcast_meta(payload.to_string().into_bytes()).await;
            }
            true
        }

        Command::Shutdown => false,
    }
}

/// End the previous session and set up an empty document for the next one: a
/// reused LoroDoc would keep the old session's history (including deleted text)
/// and ship it to joiners inside the snapshot, or merge the two texts.
async fn start_session(session: &mut Session, doc_id: String) -> mpsc::Sender<NetEvent> {
    if let Some(net) = session.network.take() {
        net.shutdown().await;
    }
    let (tx, rx) = mpsc::channel(64);
    session.events = rx;
    session.doc = Document::new();
    session.doc_id = doc_id;
    tx
}

#[cfg(test)]
mod tests {
    use super::{Command, Event, TextOp};

    // ---- Command deserialization ----------------------------------------

    #[test]
    fn parse_create_session() {
        let json = r#"{"cmd":"create_session","doc_id":"doc1","content":"hello"}"#;
        let cmd: Command = serde_json::from_str(json).unwrap();
        assert!(matches!(cmd, Command::CreateSession { ref doc_id, ref content }
            if doc_id == "doc1" && content == "hello"));
    }

    #[test]
    fn parse_join_session() {
        let json = r#"{"cmd":"join_session","doc_id":"d","session_id":"code"}"#;
        let cmd: Command = serde_json::from_str(json).unwrap();
        assert!(matches!(cmd, Command::JoinSession { .. }));
    }

    #[test]
    fn parse_op_insert_only() {
        let json = r#"{"cmd":"op","doc_id":"d","seen":0,"retain":3,"insert":"hi"}"#;
        let cmd: Command = serde_json::from_str(json).unwrap();
        assert!(matches!(cmd, Command::Op { retain: 3, ref insert, delete: None, .. }
            if insert.as_deref() == Some("hi")));
    }

    #[test]
    fn parse_op_delete_only() {
        let json = r#"{"cmd":"op","doc_id":"d","seen":0,"retain":0,"delete":5}"#;
        let cmd: Command = serde_json::from_str(json).unwrap();
        assert!(matches!(cmd, Command::Op { delete: Some(5), insert: None, .. }));
    }

    #[test]
    fn parse_set_name() {
        let json = r#"{"cmd":"set_name","name":"Alice"}"#;
        let cmd: Command = serde_json::from_str(json).unwrap();
        assert!(matches!(cmd, Command::SetName { ref name } if name == "Alice"));
    }

    #[test]
    fn parse_cursor() {
        let json = r#"{"cmd":"cursor","doc_id":"d","offset":42}"#;
        let cmd: Command = serde_json::from_str(json).unwrap();
        assert!(matches!(cmd, Command::Cursor { offset: 42, .. }));
    }

    #[test]
    fn parse_shutdown() {
        let json = r#"{"cmd":"shutdown"}"#;
        let cmd: Command = serde_json::from_str(json).unwrap();
        assert!(matches!(cmd, Command::Shutdown));
    }

    #[test]
    fn parse_unknown_command_errors() {
        let json = r#"{"cmd":"launch_missiles","doc_id":"x"}"#;
        let result: Result<Command, _> = serde_json::from_str(json);
        assert!(result.is_err());
    }

    #[test]
    fn parse_unknown_field_errors() {
        // deny_unknown_fields rejects extra keys on struct variants.
        let json = r#"{"cmd":"set_name","name":"Alice","extra":"injected"}"#;
        let result: Result<Command, _> = serde_json::from_str(json);
        assert!(result.is_err(), "expected error for unknown field");
    }

    #[test]
    fn parse_malformed_json_errors() {
        let result: Result<Command, _> = serde_json::from_str("{bad json");
        assert!(result.is_err());
    }

    // ---- TextOp serialization ------------------------------------------

    #[test]
    fn text_op_skips_none_fields_in_json() {
        let op = TextOp { retain: 0, insert: None, delete: None };
        let s = serde_json::to_string(&op).unwrap();
        let val: serde_json::Value = serde_json::from_str(&s).unwrap();
        assert!(val.get("insert").is_none(), "insert should be absent");
        assert!(val.get("delete").is_none(), "delete should be absent");
    }

    #[test]
    fn text_op_roundtrip() {
        let op = TextOp { retain: 5, insert: Some("hello".into()), delete: Some(3) };
        let s = serde_json::to_string(&op).unwrap();
        let op2: TextOp = serde_json::from_str(&s).unwrap();
        assert_eq!(op2.retain, 5);
        assert_eq!(op2.insert.as_deref(), Some("hello"));
        assert_eq!(op2.delete, Some(3));
    }

    // ---- Event serialization -------------------------------------------

    #[test]
    fn event_session_ready_format() {
        let ev = Event::SessionReady { doc_id: "doc1", session_id: "code123" };
        let s = serde_json::to_string(&ev).unwrap();
        let val: serde_json::Value = serde_json::from_str(&s).unwrap();
        assert_eq!(val["event"], "session_ready");
        assert_eq!(val["doc_id"], "doc1");
        assert_eq!(val["session_id"], "code123");
    }

    #[test]
    fn event_remote_op_flattens_text_op() {
        let op = TextOp { retain: 3, insert: Some("hi".into()), delete: None };
        let ev = Event::RemoteOp { doc_id: "d", seq: 4, base_seq: 7, peer_id: "p".into(), op };
        let s = serde_json::to_string(&ev).unwrap();
        let val: serde_json::Value = serde_json::from_str(&s).unwrap();
        assert_eq!(val["event"], "remote_op");
        assert_eq!(val["retain"], 3);
        assert_eq!(val["insert"], "hi");
        assert_eq!(val["seq"], 4);
        assert_eq!(val["base_seq"], 7);
        assert!(val.get("delete").is_none());
    }

    #[test]
    fn event_error_format() {
        let ev = Event::Error { code: "internal", msg: "something broke".into() };
        let s = serde_json::to_string(&ev).unwrap();
        let val: serde_json::Value = serde_json::from_str(&s).unwrap();
        assert_eq!(val["event"], "error");
        assert_eq!(val["code"], "internal");
        assert_eq!(val["msg"], "something broke");
    }

    #[test]
    fn event_peer_count_format() {
        let ev = Event::PeerCount { doc_id: "d", count: 3 };
        let s = serde_json::to_string(&ev).unwrap();
        let val: serde_json::Value = serde_json::from_str(&s).unwrap();
        assert_eq!(val["event"], "peer_count");
        assert_eq!(val["count"], 3);
    }
}
