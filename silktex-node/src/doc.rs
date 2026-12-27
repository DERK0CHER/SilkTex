use anyhow::Result;
use loro::{event::Diff, ExportMode, Frontiers, LoroDoc, TextDelta};
use std::collections::VecDeque;

use crate::TextOp;

/// A change for the editor's buffer.
///
/// The editor applies it only if `base_seq` equals the number of ops it has
/// sent, i.e. if its buffer is exactly the state the offsets were computed
/// against, and then reports `seq` as `seen` with its next op. Otherwise it
/// ignores the change: an op of its own is still on the way here, and
/// `apply_op` answers that op with a new change that includes this one.
#[derive(Debug)]
pub struct RemoteOp {
    pub seq: u64,
    pub base_seq: u64,
    /// `peer_id` of the person who made the change.
    pub author: String,
    pub op: TextOp,
}

pub struct Document {
    doc: LoroDoc,
    /// Ops received from the editor. Counts every op handed to `apply_op`,
    /// valid or not, so it cannot drift apart from the editor's own counter.
    local_seq: u64,
    /// Remote ops handed to the editor.
    remote_seq: u64,
    /// Versions the editor's buffer can be at, oldest first: the last one it
    /// confirmed (advanced by its own ops since), then one per remote op still
    /// on the way to it, with its author. Never empty.
    editor_at: VecDeque<(u64, Frontiers, String)>,
}

impl Document {
    pub fn new() -> Self {
        Self {
            doc: LoroDoc::new(),
            local_seq: 0,
            remote_seq: 0,
            editor_at: VecDeque::from([(0, Frontiers::default(), String::new())]),
        }
    }

    pub fn set_content(&mut self, text: &str) -> Result<()> {
        let t = self.doc.get_text("t");
        let len = t.len_unicode();
        if len > 0 {
            t.delete(0, len)?;
        }
        if !text.is_empty() {
            t.insert(0, text)?;
        }
        self.doc.commit();
        self.editor_in_sync();
        Ok(())
    }

    pub fn get_content(&self) -> String {
        self.doc.get_text("t").to_string()
    }

    /// The editor is about to show exactly the current document.
    fn editor_in_sync(&mut self) {
        self.editor_at =
            VecDeque::from([(self.remote_seq, self.doc.oplog_frontiers(), String::new())]);
    }

    /// Apply an op of the editor, whose buffer had `seen` remote ops applied.
    /// Returns the Loro update to broadcast and, if the document holds changes
    /// the editor had not seen, the op that brings its buffer up to date.
    pub fn apply_op(&mut self, op: &TextOp, seen: u64) -> Result<(Vec<u8>, Option<RemoteOp>)> {
        self.local_seq += 1;
        while self.editor_at.len() > 1 && self.editor_at[0].0 < seen {
            self.editor_at.pop_front();
        }

        if self.editor_at.len() == 1 {
            /* The editor has seen everything: the offsets fit the document. */
            let update = edit(&self.doc, op)?;
            self.editor_at[0].1 = self.doc.oplog_frontiers();
            return Ok((update, None));
        }

        /* With several authors on the way at the same moment, the last one gets the credit. */
        let author = self.editor_at.back().map(|e| e.2.clone()).unwrap_or_default();

        /* The offsets belong to an older version. Edit that version and let
         * the CRDT merge it. The editor ignores every remote op still on the
         * way (their base_seq is now too old), so replace them all with one. */
        let editor = self.doc.fork_at(&self.editor_at[0].1)?;
        let update = edit(&editor, op)?;
        self.doc.import(&update)?;
        self.editor_at.truncate(1);
        self.editor_at[0].1 = editor.oplog_frontiers();
        let op = self
            .change(&editor.oplog_frontiers(), &self.doc.oplog_frontiers())
            .unwrap_or_else(|| diff(&editor.get_text("t").to_string(), &self.get_content()));
        Ok((update, Some(self.remote_op(op, author))))
    }

    /// Apply a remote Loro update by `author`; return the op to replay in the editor.
    pub fn apply_update(&mut self, data: &[u8], author: &str) -> Result<Option<RemoteOp>> {
        let before = self.get_content();
        let version = self.doc.oplog_frontiers();
        self.doc.import(data)?;
        let after = self.get_content();
        if before == after {
            return Ok(None);
        }
        let op = self
            .change(&version, &self.doc.oplog_frontiers())
            .unwrap_or_else(|| diff(&before, &after));
        Ok(Some(self.remote_op(op, author.to_string())))
    }

    /// The change between two versions exactly as it was made, which comparing the
    /// texts cannot tell: an "l" typed into "al|l" could be any of the three.
    /// None if it touches more than one place.
    fn change(&self, from: &Frontiers, to: &Frontiers) -> Option<TextOp> {
        let batch = self.doc.diff(from, to).ok()?;
        let Some(Diff::Text(parts)) = batch.iter().map(|(_, d)| d).next() else { return None };

        let (mut retain, mut insert, mut delete) = (0, String::new(), 0);
        let mut ended = false;
        for part in parts {
            match part {
                TextDelta::Retain { retain: n, .. } if insert.is_empty() && delete == 0 => {
                    retain += n;
                }
                TextDelta::Retain { .. } => ended = true,
                _ if ended => return None,
                TextDelta::Insert { insert: text, .. } => insert.push_str(text),
                TextDelta::Delete { delete: n } => delete += n,
            }
        }
        Some(text_op(retain, insert.chars(), delete))
    }

    /// `author` left; ops still on the way to the editor must not bring them back.
    pub fn forget_author(&mut self, author: &str) {
        for (_, _, a) in &mut self.editor_at {
            if a == author {
                a.clear();
            }
        }
    }

    fn remote_op(&mut self, op: TextOp, author: String) -> RemoteOp {
        self.remote_seq += 1;
        self.editor_at.push_back((self.remote_seq, self.doc.oplog_frontiers(), author.clone()));
        RemoteOp { seq: self.remote_seq, base_seq: self.local_seq, author, op }
    }

    pub fn apply_snapshot(&mut self, data: &[u8]) -> Result<()> {
        self.doc.import(data)?;
        self.editor_in_sync();
        Ok(())
    }

    pub fn export_snapshot(&self) -> Vec<u8> {
        self.doc.export(ExportMode::Snapshot).unwrap_or_default()
    }
}

/// Apply `op` to `doc` and return the Loro update for it.
fn edit(doc: &LoroDoc, op: &TextOp) -> Result<Vec<u8>> {
    let vv = doc.oplog_vv();
    let t = doc.get_text("t");
    /* Validate before touching the doc: Loro's own bound check computes
     * `pos + len`, which wraps on a huge `delete` in release builds, and
     * a failed second step would leave a half-applied op. All units are
     * unicode code points (GTK offsets, LoroText::insert/delete, diff()). */
    let len = t.len_unicode();
    let del = op.delete.unwrap_or(0);
    let end = op
        .retain
        .checked_add(del)
        .ok_or_else(|| anyhow::anyhow!("op out of range: retain {} + delete {del}", op.retain))?;
    if end > len {
        anyhow::bail!("op out of range: retain {} + delete {del} > len {len}", op.retain);
    }
    /* Delete first, then insert at the same position — the order the C side
     * uses in apply_remote_op() and the meaning of the op produced by diff(). */
    if del > 0 {
        t.delete(op.retain, del)?;
    }
    if let Some(ins) = &op.insert {
        t.insert(op.retain, ins)?;
    }
    doc.commit();
    Ok(doc.export(ExportMode::updates(&vv))?)
}

/// Compute the minimal retain/insert/delete op that transforms `before` into `after`.
fn diff(before: &str, after: &str) -> TextOp {
    let bc: Vec<char> = before.chars().collect();
    let ac: Vec<char> = after.chars().collect();

    let prefix = bc.iter().zip(ac.iter()).take_while(|(a, b)| a == b).count();

    let max_suffix = bc.len().min(ac.len()) - prefix;
    let suffix = bc[prefix..]
        .iter()
        .rev()
        .zip(ac[prefix..].iter().rev())
        .take(max_suffix)
        .take_while(|(a, b)| a == b)
        .count();

    let del = bc.len() - prefix - suffix;
    text_op(prefix, ac[prefix..ac.len() - suffix].iter().copied(), del)
}

fn text_op(retain: usize, insert: impl Iterator<Item = char>, delete: usize) -> TextOp {
    /* GTK text and C strings cannot hold NUL; keep the length, offsets count it. */
    let insert: String =
        insert.map(|c| if c == '\0' { char::REPLACEMENT_CHARACTER } else { c }).collect();
    TextOp {
        retain,
        insert: if insert.is_empty() { None } else { Some(insert) },
        delete: if delete == 0 { None } else { Some(delete) },
    }
}

#[cfg(test)]
mod tests {
    use super::{diff, Document, RemoteOp};
    use crate::TextOp;
    use std::collections::VecDeque;

    // ---- Document basic ops --------------------------------------------

    #[test]
    fn new_doc_is_empty() {
        assert_eq!(Document::new().get_content(), "");
    }

    #[test]
    fn set_content_stores_text() {
        let mut doc = Document::new();
        doc.set_content("hello").unwrap();
        assert_eq!(doc.get_content(), "hello");
    }

    #[test]
    fn set_content_overwrites_previous() {
        let mut doc = Document::new();
        doc.set_content("first").unwrap();
        doc.set_content("second").unwrap();
        assert_eq!(doc.get_content(), "second");
    }

    #[test]
    fn set_content_to_empty_clears() {
        let mut doc = Document::new();
        doc.set_content("hello").unwrap();
        doc.set_content("").unwrap();
        assert_eq!(doc.get_content(), "");
    }

    #[test]
    fn apply_op_insert_appends() {
        let mut doc = Document::new();
        doc.set_content("hello").unwrap();
        let op = TextOp { retain: 5, insert: Some(" world".into()), delete: None };
        doc.apply_op(&op, 0).unwrap();
        assert_eq!(doc.get_content(), "hello world");
    }

    #[test]
    fn apply_op_delete_removes_chars() {
        let mut doc = Document::new();
        doc.set_content("hello world").unwrap();
        let op = TextOp { retain: 5, insert: None, delete: Some(6) };
        doc.apply_op(&op, 0).unwrap();
        assert_eq!(doc.get_content(), "hello");
    }

    #[test]
    fn apply_op_returns_nonempty_update_bytes() {
        let mut doc = Document::new();
        let op = TextOp { retain: 0, insert: Some("hi".into()), delete: None };
        let (bytes, _) = doc.apply_op(&op, 0).unwrap();
        assert!(!bytes.is_empty());
    }

    #[test]
    fn apply_update_syncs_to_peer() {
        let mut doc1 = Document::new();
        let mut doc2 = Document::new();
        // Both start empty; apply op to doc1, then propagate update to doc2.
        let op = TextOp { retain: 0, insert: Some("hello".into()), delete: None };
        let (update, _) = doc1.apply_op(&op, 0).unwrap();
        let remote = doc2.apply_update(&update, "peer").unwrap().unwrap();
        assert_eq!(doc2.get_content(), "hello");
        assert_eq!((remote.seq, remote.base_seq), (1, 0), "doc2 applied no local ops of its own");
    }

    /// The position is where the author typed, also next to an equal character.
    #[test]
    fn apply_update_keeps_position_among_equal_chars() {
        let mut doc1 = Document::new();
        let mut doc2 = Document::new();
        doc1.set_content("é all").unwrap();
        doc2.apply_snapshot(&doc1.export_snapshot()).unwrap();
        let op = TextOp { retain: 3, insert: Some("l".into()), delete: None };
        let (update, _) = doc1.apply_op(&op, 0).unwrap();
        let remote = doc2.apply_update(&update, "peer").unwrap().unwrap();
        assert_eq!((remote.op.retain, remote.op.insert.as_deref()), (3, Some("l")));
        assert_eq!(remote.author, "peer");

        let op = TextOp { retain: 4, insert: None, delete: Some(1) };
        let (update, _) = doc1.apply_op(&op, 0).unwrap();
        let remote = doc2.apply_update(&update, "peer").unwrap().unwrap();
        assert_eq!((remote.op.retain, remote.op.delete), (4, Some(1)));
        assert_eq!(doc2.get_content(), "é all");
    }

    /// Our own op overtakes a remote one: the replacement op still names its author.
    #[test]
    fn catch_up_names_the_author() {
        let mut doc1 = Document::new();
        let mut doc2 = Document::new();
        doc1.set_content("ab").unwrap();
        doc2.apply_snapshot(&doc1.export_snapshot()).unwrap();
        let theirs = TextOp { retain: 2, insert: Some("X".into()), delete: None };
        let (update, _) = doc1.apply_op(&theirs, 0).unwrap();
        doc2.apply_update(&update, "peer").unwrap().unwrap();
        let ours = TextOp { retain: 0, insert: Some("Y".into()), delete: None };
        let catch_up = doc2.apply_op(&ours, 0).unwrap().1.unwrap();
        assert_eq!(catch_up.author, "peer");
        assert_eq!((catch_up.op.retain, catch_up.op.insert.as_deref()), (3, Some("X")));
        assert_eq!(doc2.get_content(), "YabX");
    }

    #[test]
    fn apply_update_reports_local_op_count() {
        let mut doc1 = Document::new();
        let mut doc2 = Document::new();
        // doc2 makes two local edits of its own before the remote update lands.
        doc2.apply_op(&TextOp { retain: 0, insert: Some("ab".into()), delete: None }, 0).unwrap();
        doc2.apply_op(&TextOp { retain: 2, insert: Some("cd".into()), delete: None }, 0).unwrap();
        let (update, _) = doc1
            .apply_op(&TextOp { retain: 0, insert: Some("X".into()), delete: None }, 0)
            .unwrap();
        assert_eq!(doc2.apply_update(&update, "peer").unwrap().unwrap().base_seq, 2);
    }

    #[test]
    fn rejected_op_still_counts() {
        let mut doc = Document::new();
        // Out of range: rejected, but the C side already numbered it.
        assert!(doc.apply_op(&TextOp { retain: 99, insert: Some("x".into()), delete: None }, 0).is_err());
        let mut peer = Document::new();
        let (update, _) = peer
            .apply_op(&TextOp { retain: 0, insert: Some("hi".into()), delete: None }, 0)
            .unwrap();
        assert_eq!(doc.apply_update(&update, "peer").unwrap().unwrap().base_seq, 1);
    }

    // ---- Convergence with the editor -----------------------------------

    /// What collab.c does on its side of the pipe.
    #[derive(Default)]
    struct Editor {
        text: Vec<char>,
        local_seq: u64,
        seen: u64,
    }

    impl Editor {
        fn splice(&mut self, op: &TextOp) {
            let end = op.retain + op.delete.unwrap_or(0);
            let ins: Vec<char> = op.insert.as_deref().unwrap_or("").chars().collect();
            self.text.splice(op.retain..end, ins);
        }

        fn type_op(&mut self, op: TextOp) -> (TextOp, u64) {
            self.splice(&op);
            self.local_seq += 1;
            (op, self.seen)
        }

        fn on_remote(&mut self, r: &RemoteOp) {
            if r.base_seq == self.local_seq {
                self.splice(&r.op);
                self.seen = r.seq;
            }
        }

        fn text(&self) -> String {
            self.text.iter().collect()
        }
    }

    /// The user types while a remote change is on its way to the editor: the
    /// typed text must land where the user put it, on both sides.
    #[test]
    fn op_typed_before_remote_change_arrived() {
        let mut host = Document::new();
        host.set_content("abc").unwrap();
        let mut node = Document::new();
        node.apply_snapshot(&host.export_snapshot()).unwrap();
        let mut ed = Editor { text: "abc".chars().collect(), ..Default::default() };

        let x = TextOp { retain: 0, insert: Some("X".into()), delete: None };
        let (update, _) = host.apply_op(&x, 0).unwrap();
        let in_flight = node.apply_update(&update, "peer").unwrap().unwrap();

        let (op, seen) =
            ed.type_op(TextOp { retain: 3, insert: Some("Y".into()), delete: None });
        ed.on_remote(&in_flight);
        let (update, fix) = node.apply_op(&op, seen).unwrap();
        ed.on_remote(&fix.unwrap());
        host.apply_update(&update, "peer").unwrap();

        assert_eq!(ed.text(), "XabcY");
        assert_eq!(node.get_content(), "XabcY");
        assert_eq!(host.get_content(), "XabcY");
    }

    /// Three editors type at random while every queue between editor, node and
    /// peers is delivered at random; once all queues are empty, all six copies
    /// must be equal.
    #[test]
    fn random_interleavings_converge() {
        const N: usize = 3;
        let mut rng = 0x2545_F491_4F6C_DD1Du64;
        let mut next = move |n: usize| {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            (rng >> 33) as usize % n
        };

        for round in 0..40 {
            let mut origin = Document::new();
            origin.set_content("äbcdef").unwrap();
            let snap = origin.export_snapshot();
            let mut nodes: Vec<Document> = (0..N).map(|_| Document::new()).collect();
            let mut eds: Vec<Editor> = (0..N).map(|_| Editor::default()).collect();
            for (node, ed) in nodes.iter_mut().zip(&mut eds) {
                node.apply_snapshot(&snap).unwrap();
                ed.text = node.get_content().chars().collect();
            }
            let mut to_node: Vec<VecDeque<(TextOp, u64)>> = vec![VecDeque::new(); N];
            let mut to_editor: Vec<VecDeque<RemoteOp>> = (0..N).map(|_| VecDeque::new()).collect();
            let mut wire: Vec<Vec<VecDeque<Vec<u8>>>> = vec![vec![VecDeque::new(); N]; N];

            let mut steps = 0;
            loop {
                steps += 1;
                let typing = steps < 120;
                let i = next(N);
                match next(4) {
                    0 if typing => {
                        let len = eds[i].text.len();
                        let retain = next(len + 1);
                        let op = if len > retain && next(3) == 0 {
                            let del = 1 + next((len - retain).min(4));
                            TextOp { retain, insert: None, delete: Some(del) }
                        } else {
                            let ins = ["x", "yz", "ü", "\n"][next(4)];
                            TextOp { retain, insert: Some(ins.into()), delete: None }
                        };
                        let sent = eds[i].type_op(op);
                        to_node[i].push_back(sent);
                    }
                    1 => {
                        if let Some((op, seen)) = to_node[i].pop_front() {
                            let (update, fix) = nodes[i].apply_op(&op, seen).unwrap();
                            to_editor[i].extend(fix);
                            for j in (0..N).filter(|&j| j != i) {
                                wire[i][j].push_back(update.clone());
                            }
                        }
                    }
                    2 => {
                        if let Some(r) = to_editor[i].pop_front() {
                            eds[i].on_remote(&r);
                        }
                    }
                    _ => {
                        let from = next(N);
                        if let Some(update) = wire[from][i].pop_front() {
                            to_editor[i].extend(nodes[i].apply_update(&update, "peer").unwrap());
                        }
                    }
                }
                if !typing
                    && to_node.iter().all(VecDeque::is_empty)
                    && to_editor.iter().all(VecDeque::is_empty)
                    && wire.iter().flatten().all(VecDeque::is_empty)
                {
                    break;
                }
            }

            let want = nodes[0].get_content();
            for i in 0..N {
                assert_eq!(nodes[i].get_content(), want, "round {round}: node {i}");
                assert_eq!(eds[i].text(), want, "round {round}: editor {i}");
            }
        }
    }

    #[test]
    fn nul_from_peer_becomes_replacement_char() {
        assert_eq!(diff("a", "a\0b").insert.as_deref(), Some("\u{FFFD}b"));
    }

    #[test]
    fn snapshot_roundtrip() {
        let mut doc1 = Document::new();
        doc1.set_content("snapshot content").unwrap();
        let snap = doc1.export_snapshot();
        assert!(!snap.is_empty());
        let mut doc2 = Document::new();
        doc2.apply_snapshot(&snap).unwrap();
        assert_eq!(doc2.get_content(), "snapshot content");
    }

    // ---- diff() --------------------------------------------------------

    #[test]
    fn diff_insert_at_end() {
        let op = diff("hello", "hello world");
        assert_eq!(op.retain, 5);
        assert_eq!(op.insert.as_deref(), Some(" world"));
        assert_eq!(op.delete, None);
    }

    #[test]
    fn diff_delete_from_end() {
        let op = diff("hello world", "hello");
        assert_eq!(op.retain, 5);
        assert_eq!(op.insert, None);
        assert_eq!(op.delete, Some(6));
    }

    #[test]
    fn diff_empty_to_nonempty() {
        let op = diff("", "hello");
        assert_eq!(op.retain, 0);
        assert_eq!(op.insert.as_deref(), Some("hello"));
        assert_eq!(op.delete, None);
    }

    #[test]
    fn diff_nonempty_to_empty() {
        let op = diff("hello", "");
        assert_eq!(op.retain, 0);
        assert_eq!(op.insert, None);
        assert_eq!(op.delete, Some(5));
    }

    #[test]
    fn diff_identical_strings_is_noop() {
        let op = diff("hello", "hello");
        assert_eq!(op.retain, 5);
        assert_eq!(op.insert, None);
        assert_eq!(op.delete, None);
    }

    #[test]
    fn diff_middle_replacement() {
        let op = diff("abc", "axc");
        assert_eq!(op.retain, 1);
        assert_eq!(op.insert.as_deref(), Some("x"));
        assert_eq!(op.delete, Some(1));
    }

    #[test]
    fn diff_unicode_counts_chars_not_bytes() {
        // 'é' is 2 UTF-8 bytes but 1 char; retain should count chars.
        let op = diff("héllo", "héllo!");
        assert_eq!(op.retain, 5);
        assert_eq!(op.insert.as_deref(), Some("!"));
        assert_eq!(op.delete, None);
    }
}
