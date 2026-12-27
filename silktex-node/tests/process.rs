//! Runs the real binary the way collab.c does. None of these tests opens a
//! network connection.

use std::io::{BufRead, BufReader, Write};
use std::process::{Child, Command, Stdio};
use std::sync::mpsc;
use std::time::Duration;

struct Node(Child);

impl Node {
    fn start() -> Self {
        let child = Command::new(env!("CARGO_BIN_EXE_silktex-node"))
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .spawn()
            .unwrap();
        Self(child)
    }

    /// Exit status after at most five seconds, None if it is still running.
    fn exits(&mut self) -> Option<bool> {
        for _ in 0..100 {
            if let Some(status) = self.0.try_wait().unwrap() {
                return Some(status.success());
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        None
    }
}

impl Drop for Node {
    fn drop(&mut self) {
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

/// The editor crashed or was killed: the node must not keep hosting.
#[test]
fn exits_when_stdin_closes() {
    let mut node = Node::start();
    drop(node.0.stdin.take());
    assert_eq!(node.exits(), Some(true));
}

#[test]
fn survives_invalid_session_code() {
    let mut node = Node::start();
    let mut stdin = node.0.stdin.take().unwrap();
    let mut stdout = BufReader::new(node.0.stdout.take().unwrap());
    let mut line = String::new();

    for _ in 0..2 {
        writeln!(stdin, r#"{{"cmd":"join_session","doc_id":"d","session_id":"no code"}}"#).unwrap();
        line.clear();
        stdout.read_line(&mut line).unwrap();
        let ev: serde_json::Value = serde_json::from_str(&line).unwrap();
        assert_eq!(ev["event"], "error");
        assert_eq!(ev["code"], "invalid_code");
    }

    writeln!(stdin, r#"{{"cmd":"shutdown"}}"#).unwrap();
    assert_eq!(node.exits(), Some(true));
}

/// The editor writes from its UI thread. If the node stopped reading while its
/// own output is not being drained, both would wait for each other forever.
#[test]
fn keeps_reading_while_stdout_is_not_drained() {
    let mut node = Node::start();
    let mut stdin = node.0.stdin.take().unwrap();
    let (done_tx, done_rx) = mpsc::channel();
    std::thread::spawn(move || {
        let ok = (0..20_000).all(|_| stdin.write_all(b"{bad json}\n").is_ok());
        let _ = done_tx.send(ok);
    });
    assert_eq!(done_rx.recv_timeout(Duration::from_secs(20)), Ok(true));
}
