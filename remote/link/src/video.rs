//! Pictures over a line that loses packets.
//!
//! Every picture is cut into pieces that travel on their own, with a few spare
//! ones: any `k` of the `k + m` pieces rebuild it, so a lost piece costs no
//! time. When more are lost than there are spares, the other side asks for just
//! those, and they come over a reliable stream. Pictures always come out
//! complete and in order, because each one builds on the one before.

use std::{
    collections::{BTreeMap, VecDeque},
    sync::{Arc, Mutex},
    time::{Duration, Instant},
};

use bytes::{BufMut, Bytes, BytesMut};
use iroh::endpoint::{Connection, RecvStream, SendDatagramError, SendStream, VarInt};
use tokio::{sync::mpsc, time::timeout};

use crate::MAX_VIDEO;

const HEAD: usize = 14;
/// Sent pictures kept for a while, in case a piece is asked for again.
const KEEP_BYTES: usize = 12 << 20;
const KEEP_COUNT: usize = 240;
/// A piece that is this late was lost, when nothing newer has arrived either.
const TAIL: Duration = Duration::from_millis(30);
/// Pictures the receiving side holds while it waits for an older one.
const HOLD: u32 = 600;
const HOLD_BYTES: usize = 48 << 20;

#[derive(Clone, Copy, Debug, PartialEq)]
struct Head {
    frame: u32,
    index: u16,
    /// Pieces that hold the picture, and spare ones after them.
    k: u16,
    m: u16,
    /// Size of the whole picture; the last piece is padded.
    len: u32,
}

impl Head {
    fn put(&self, out: &mut BytesMut) {
        out.put_u32_le(self.frame);
        out.put_u16_le(self.index);
        out.put_u16_le(self.k);
        out.put_u16_le(self.m);
        out.put_u32_le(self.len);
    }

    fn read(b: &[u8]) -> Option<Head> {
        let b: &[u8; HEAD] = b.get(..HEAD)?.try_into().ok()?;
        let two = |i: usize| u16::from_le_bytes([b[i], b[i + 1]]);
        let four = |i: usize| u32::from_le_bytes([b[i], b[i + 1], b[i + 2], b[i + 3]]);
        Some(Head { frame: four(0), index: two(4), k: two(6), m: two(8), len: four(10) })
    }

    /// Whether a piece of `size` bytes can belong to such a picture.
    fn sane(&self, size: usize) -> bool {
        let (k, len) = (self.k as usize, self.len as usize);
        k > 0
            && size > 0
            && size % 2 == 0
            && len > 0
            && len <= MAX_VIDEO
            && len <= k * size
            && len > (k - 1) * size
            && (self.index as usize) < k + self.m as usize
    }
}

/// How many spare pieces keep the chance of having too few below 1 in 2000.
fn spares(k: usize, loss: f64) -> usize {
    let p = (loss * 1.5 + 0.001).min(0.3);
    let top = k / 2 + 2;
    for m in 1..top {
        let mean = (k + m) as f64 * p;
        let (mut term, mut sum) = ((-mean).exp(), 0.0);
        for i in 0..=m {
            sum += term;
            term *= mean / (i + 1) as f64;
        }
        if 1.0 - sum < 0.0005 {
            return m;
        }
    }
    top
}

/// Follows how much the line loses: quick to notice, slow to forget.
struct Loss {
    sent: u64,
    lost: u64,
    at: Instant,
    now: f64,
}

impl Loss {
    fn look(&mut self, conn: &Connection) -> f64 {
        if self.at.elapsed() < Duration::from_millis(400) {
            return self.now;
        }
        let paths = conn.paths();
        if let Some(s) = paths.iter().find(|p| p.is_selected()).map(|p| p.stats()) {
            // Another route starts counting from zero again.
            let sent = s.sent_packets.saturating_sub(self.sent);
            let lost = s.lost_packets.saturating_sub(self.lost);
            if s.sent_packets < self.sent || sent > 50 {
                if s.sent_packets >= self.sent {
                    self.now = (lost as f64 / sent as f64).max(self.now * 0.93);
                }
                self.sent = s.sent_packets;
                self.lost = s.lost_packets;
                self.at = Instant::now();
            }
        }
        self.now
    }
}

struct Kept {
    frame: u32,
    size: usize,
    data: Bytes,
}

#[derive(Default)]
struct History {
    kept: VecDeque<Kept>,
    bytes: usize,
}

impl History {
    fn add(&mut self, k: Kept) {
        self.bytes += k.data.len();
        self.kept.push_back(k);
        while self.kept.len() > KEEP_COUNT || (self.bytes > KEEP_BYTES && self.kept.len() > 1) {
            if let Some(old) = self.kept.pop_front() {
                self.bytes -= old.data.len();
            }
        }
    }

    fn find(&self, frame: u32) -> Option<(usize, Bytes)> {
        let first = self.kept.front()?.frame;
        let k = self.kept.get(frame.checked_sub(first)? as usize)?;
        Some((k.size, k.data.clone()))
    }
}

fn piece(data: &Bytes, size: usize, i: usize) -> BytesMut {
    let from = (i * size).min(data.len());
    let part = &data[from..(from + size).min(data.len())];
    let mut out = BytesMut::with_capacity(HEAD + size);
    out.put_bytes(0, HEAD);
    out.put_slice(part);
    out.resize(HEAD + size, 0);
    out
}

fn stamp(mut b: BytesMut, h: Head) -> Bytes {
    let mut head = BytesMut::with_capacity(HEAD);
    h.put(&mut head);
    b[..HEAD].copy_from_slice(&head);
    b.freeze()
}

/// Sends one picture. False when the line is gone.
async fn send_picture(conn: &Connection, frame: u32, data: &Bytes, size: usize, loss: f64) -> bool {
    let k = data.len().div_ceil(size);
    let m = spares(k, loss);
    let head = Head { frame, index: 0, k: k as u16, m: m as u16, len: data.len() as u32 };
    let pieces: Vec<BytesMut> = (0..k).map(|i| piece(data, size, i)).collect();
    let extra = reed_solomon_simd::encode(k, m, pieces.iter().map(|p| &p[HEAD..])).unwrap_or_default();
    let extra = extra.into_iter().map(|e| {
        let mut b = BytesMut::with_capacity(HEAD + size);
        b.put_bytes(0, HEAD);
        b.put_slice(&e);
        b
    });
    for (i, p) in pieces.into_iter().chain(extra).enumerate() {
        match conn.send_datagram_wait(stamp(p, Head { index: i as u16, ..head })).await {
            Ok(()) => {}
            // The route just changed to one with smaller packets. The rest is
            // asked for again, which works at any size.
            Err(SendDatagramError::TooLarge) => break,
            Err(_) => return false,
        }
    }
    true
}

/// The sending side: pictures from `rx`, and answers to what the other PC missed.
pub async fn send_loop(conn: Connection, mut rx: mpsc::Receiver<Vec<u8>>, mut fix_out: SendStream, fix_in: RecvStream) {
    let history = Arc::new(Mutex::new(History::default()));
    let (say, mut said) = mpsc::channel::<Bytes>(64);
    let answers = tokio::spawn(answer_loop(fix_in, history.clone(), say.clone()));
    let writer = tokio::spawn(async move {
        while let Some(b) = said.recv().await {
            if fix_out.write_all(&b).await.is_err() {
                break;
            }
        }
    });
    let mut loss = Loss { sent: 0, lost: 0, at: Instant::now(), now: 0.0 };
    let mut frame = 0u32;
    let mut told = true;
    loop {
        let next = if told {
            rx.recv().await
        } else {
            match timeout(TAIL, rx.recv()).await {
                Ok(n) => n,
                Err(_) => {
                    // Nothing follows, so say what the newest picture was: it may
                    // have been lost whole.
                    told = true;
                    let mut b = BytesMut::new();
                    Head { frame: frame - 1, index: 0, k: 0, m: 0, len: 0 }.put(&mut b);
                    b.put_u16_le(0);
                    if say.send(b.freeze()).await.is_err() {
                        break;
                    }
                    continue;
                }
            }
        };
        let Some(data) = next else { break };
        let Some(room) = conn.max_datagram_size() else { break };
        let size = room.saturating_sub(HEAD) & !1;
        if size < 200 || data.len().div_ceil(size) > 20_000 {
            break;
        }
        let data = Bytes::from(data);
        if let Ok(mut h) = history.lock() {
            h.add(Kept { frame, size, data: data.clone() });
        }
        let p = loss.look(&conn);
        if !send_picture(&conn, frame, &data, size, p).await {
            break;
        }
        frame = frame.wrapping_add(1);
        told = false;
    }
    answers.abort();
    writer.abort();
    conn.close(VarInt::from_u32(0), b"done");
}

/// Requests are: picture, how many, then that many piece numbers. No numbers
/// means the whole picture.
async fn answer_loop(mut inp: RecvStream, history: Arc<Mutex<History>>, say: mpsc::Sender<Bytes>) {
    loop {
        let mut b = [0u8; 6];
        if inp.read_exact(&mut b).await.is_err() {
            return;
        }
        let frame = u32::from_le_bytes([b[0], b[1], b[2], b[3]]);
        let n = u16::from_le_bytes([b[4], b[5]]) as usize;
        let mut raw = vec![0u8; n * 2];
        if inp.read_exact(&mut raw).await.is_err() {
            return;
        }
        let found = history.lock().ok().and_then(|h| h.find(frame));
        let Some((size, data)) = found else {
            let mut b = BytesMut::new();
            Head { frame, index: 0, k: 0, m: 1, len: 0 }.put(&mut b);
            b.put_u16_le(0);
            if say.send(b.freeze()).await.is_err() {
                return;
            }
            continue;
        };
        let k = data.len().div_ceil(size);
        let list: Vec<usize> = if n == 0 {
            (0..k).collect()
        } else {
            raw.chunks_exact(2).map(|c| u16::from_le_bytes([c[0], c[1]]) as usize).filter(|&i| i < k).collect()
        };
        for i in list {
            let p = piece(&data, size, i);
            let mut b = BytesMut::with_capacity(HEAD + 2 + size);
            Head { frame, index: i as u16, k: k as u16, m: 0, len: data.len() as u32 }.put(&mut b);
            b.put_u16_le(size as u16);
            b.put_slice(&p[HEAD..]);
            if say.send(b.freeze()).await.is_err() {
                return;
            }
        }
    }
}

/// A picture on its way in.
struct Coming {
    k: usize,
    len: usize,
    size: usize,
    parts: Vec<Option<Bytes>>,
    extra: Vec<(usize, usize, Bytes)>,
    have: usize,
    last: Instant,
    asked: bool,
    done: Option<Vec<u8>>,
}

impl Coming {
    fn unknown(now: Instant) -> Coming {
        Coming { k: 0, len: 0, size: 0, parts: Vec::new(), extra: Vec::new(), have: 0, last: now, asked: false, done: None }
    }

    /// Adds a piece. True once the picture is whole.
    fn add(&mut self, h: Head, body: Bytes, now: Instant) -> bool {
        if self.done.is_some() || !h.sane(body.len()) {
            return false;
        }
        if self.k == 0 {
            self.k = h.k as usize;
            self.len = h.len as usize;
            self.size = body.len();
            self.parts = vec![None; self.k];
        }
        if self.k != h.k as usize || self.len != h.len as usize || self.size != body.len() {
            return false;
        }
        self.last = now;
        let i = h.index as usize;
        if i < self.k {
            if self.parts[i].is_some() {
                return false;
            }
            self.parts[i] = Some(body);
        } else {
            if self.extra.iter().any(|e| e.0 == i - self.k) {
                return false;
            }
            self.extra.push((i - self.k, h.m as usize, body));
        }
        self.have += 1;
        if self.have < self.k {
            return false;
        }
        self.done = self.rebuild();
        self.done.is_some()
    }

    fn rebuild(&mut self) -> Option<Vec<u8>> {
        if self.parts.iter().any(|p| p.is_none()) {
            let m = self.extra.first()?.1;
            let good = self.parts.iter().enumerate().filter_map(|(i, p)| p.as_ref().map(|p| (i, p)));
            let back = reed_solomon_simd::decode(self.k, m, good, self.extra.iter().map(|e| (e.0, &e.2))).ok()?;
            for (i, b) in back {
                self.parts[i] = Some(Bytes::from(b));
            }
        }
        let mut out = Vec::with_capacity(self.k * self.size);
        for p in &self.parts {
            out.extend_from_slice(p.as_ref()?);
        }
        out.truncate(self.len);
        self.parts = Vec::new();
        self.extra = Vec::new();
        Some(out)
    }

    fn missing(&self) -> Vec<u16> {
        let need = self.k - self.have.min(self.k);
        self.parts.iter().enumerate().filter(|(_, p)| p.is_none()).take(need).map(|(i, _)| i as u16).collect()
    }
}

/// Puts pictures back together, in order.
struct Desk {
    frames: BTreeMap<u32, Coming>,
    /// The next picture to hand on, and the first one nobody has mentioned yet.
    next: u32,
    end: u32,
}

impl Desk {
    fn new() -> Desk {
        Desk { frames: BTreeMap::new(), next: 0, end: 0 }
    }

    /// Notes that everything up to `frame` was sent. False when it is so far
    /// ahead that waiting for the ones before it makes no sense.
    fn mention(&mut self, frame: u32, now: Instant) -> bool {
        if frame < self.end {
            return true;
        }
        if frame - self.next > HOLD {
            return false;
        }
        for f in self.end..=frame {
            self.frames.insert(f, Coming::unknown(now));
        }
        self.end = frame + 1;
        true
    }

    fn piece(&mut self, h: Head, body: Bytes, now: Instant) {
        if h.frame < self.next || !h.sane(body.len()) {
            return;
        }
        if !self.mention(h.frame, now) {
            // Give up on what is missing. The caller sees a gap.
            self.frames.clear();
            self.next = h.frame;
            self.end = h.frame;
            self.mention(h.frame, now);
        }
        if let Some(c) = self.frames.get_mut(&h.frame) {
            c.add(h, body, now);
        }
    }

    /// The other PC no longer has this picture either.
    fn gone(&mut self, frame: u32) {
        if frame >= self.next && frame < self.end {
            self.frames = self.frames.split_off(&(frame + 1));
            self.next = frame + 1;
        }
    }

    fn take(&mut self) -> Option<Vec<u8>> {
        let done = self.frames.get_mut(&self.next)?.done.take()?;
        self.frames.remove(&self.next);
        self.next += 1;
        Some(done)
    }

    /// What to ask for now, and when to look again.
    fn lost(&mut self, now: Instant, late: Duration) -> (Vec<(u32, Vec<u16>)>, Option<Instant>) {
        let mut ask = Vec::new();
        let mut look: Option<Instant> = None;
        let end = self.end;
        for (&f, c) in self.frames.iter_mut() {
            if c.asked || c.done.is_some() {
                continue;
            }
            let due = c.last + if f + 1 < end || c.k == 0 { late } else { TAIL };
            if now >= due {
                c.asked = true;
                ask.push((f, c.missing()));
            } else if look.map_or(true, |l| due < l) {
                look = Some(due);
            }
        }
        (ask, look)
    }

    fn bytes(&self) -> usize {
        self.frames.values().map(|c| c.k * c.size).sum()
    }
}

async fn read_fixes(mut inp: RecvStream, tx: mpsc::Sender<(Head, Bytes)>) {
    loop {
        let mut b = [0u8; HEAD + 2];
        if inp.read_exact(&mut b).await.is_err() {
            return;
        }
        let Some(h) = Head::read(&b) else { return };
        let mut body = vec![0u8; u16::from_le_bytes([b[HEAD], b[HEAD + 1]]) as usize];
        if inp.read_exact(&mut body).await.is_err() || tx.send((h, body.into())).await.is_err() {
            return;
        }
    }
}

/// The receiving side. An empty message stands for each picture lost for good.
pub async fn recv_loop(conn: Connection, tx: mpsc::Sender<Vec<u8>>, mut fix_out: SendStream, fix_in: RecvStream) {
    let (fix_tx, mut fixes) = mpsc::channel(64);
    let reader = tokio::spawn(read_fixes(fix_in, fix_tx));
    let mut desk = Desk::new();
    let mut look: Option<Instant> = None;
    'all: loop {
        let wait = look.unwrap_or_else(|| Instant::now() + Duration::from_secs(60));
        let before = desk.next;
        tokio::select! {
            biased;
            d = conn.read_datagram() => {
                let Ok(d) = d else { break };
                if let Some(h) = Head::read(&d) {
                    desk.piece(h, d.slice(HEAD..), Instant::now());
                }
            }
            f = fixes.recv() => {
                let Some((h, body)) = f else { break };
                if h.k > 0 {
                    desk.piece(h, body, Instant::now());
                } else if h.m > 0 {
                    desk.gone(h.frame);
                } else {
                    desk.mention(h.frame, Instant::now());
                }
            }
            _ = tokio::time::sleep_until(wait.into()) => {}
        }
        if desk.bytes() > HOLD_BYTES {
            break;
        }
        for _ in before..desk.next.min(before + 2 * HOLD) {
            if tx.send(Vec::new()).await.is_err() {
                break 'all;
            }
        }
        while let Some(p) = desk.take() {
            if tx.send(p).await.is_err() {
                break 'all;
            }
        }
        let rtt = conn.paths().iter().find(|p| p.is_selected()).map_or(Duration::ZERO, |p| p.rtt());
        let late = (rtt / 16).clamp(Duration::from_millis(5), Duration::from_millis(25));
        let (ask, again) = desk.lost(Instant::now(), late);
        look = again;
        for (frame, list) in ask {
            let mut b = Vec::with_capacity(6 + list.len() * 2);
            b.extend_from_slice(&frame.to_le_bytes());
            b.extend_from_slice(&(list.len() as u16).to_le_bytes());
            for i in list {
                b.extend_from_slice(&i.to_le_bytes());
            }
            if fix_out.write_all(&b).await.is_err() {
                break 'all;
            }
        }
    }
    reader.abort();
    conn.close(VarInt::from_u32(0), b"done");
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cut(frame: u32, data: &[u8], size: usize, m: usize) -> Vec<(Head, Bytes)> {
        let data = Bytes::copy_from_slice(data);
        let k = data.len().div_ceil(size);
        let parts: Vec<BytesMut> = (0..k).map(|i| piece(&data, size, i)).collect();
        let extra = reed_solomon_simd::encode(k, m, parts.iter().map(|p| &p[HEAD..])).unwrap();
        let head = |i: usize| Head { frame, index: i as u16, k: k as u16, m: m as u16, len: data.len() as u32 };
        let mut all: Vec<_> = parts.iter().enumerate().map(|(i, p)| (head(i), Bytes::copy_from_slice(&p[HEAD..]))).collect();
        all.extend(extra.into_iter().enumerate().map(|(i, e)| (head(k + i), Bytes::from(e))));
        all
    }

    fn picture(n: usize, seed: u8) -> Vec<u8> {
        (0..n).map(|i| (i as u8).wrapping_mul(31).wrapping_add(seed)).collect()
    }

    #[test]
    fn spare_pieces_replace_lost_ones() {
        for (n, m, drop) in [(1usize, 1usize, vec![0usize]), (999, 2, vec![0, 9]), (12_345, 4, vec![0, 5, 11, 12]), (400_001, 20, (30..50).collect())] {
            let data = picture(n, 7);
            let mut desk = Desk::new();
            for (i, (h, b)) in cut(0, &data, 100.max(n / 300 * 2), m).into_iter().enumerate() {
                if !drop.contains(&i) {
                    desk.piece(h, b, Instant::now());
                }
            }
            assert!(desk.take() == Some(data), "size {n}");
        }
    }

    #[test]
    fn pictures_come_out_in_order_and_only_missing_pieces_are_asked_for() {
        let (a, b) = (picture(1000, 1), picture(1000, 2));
        let (pa, pb) = (cut(0, &a, 100, 1), cut(1, &b, 100, 1));
        let mut desk = Desk::new();
        let t = Instant::now();
        for (i, (h, p)) in pa.iter().cloned().enumerate() {
            if ![2, 4, 6].contains(&i) {
                desk.piece(h, p, t);
            }
        }
        for (h, p) in pb {
            desk.piece(h, p, t);
        }
        assert!(desk.take().is_none(), "picture 1 must wait for picture 0");
        let late = Duration::from_millis(5);
        assert!(desk.lost(t, late).0.is_empty(), "pieces may still be on their way");
        let (ask, _) = desk.lost(t + late, late);
        assert_eq!(ask, vec![(0, vec![2, 4])], "one spare piece already covers the third");
        assert!(desk.lost(t + late * 9, late).0.is_empty(), "asked only once");
        desk.piece(Head { m: 0, ..pa[2].0 }, pa[2].1.clone(), t);
        desk.piece(Head { m: 0, ..pa[4].0 }, pa[4].1.clone(), t);
        assert!(desk.take() == Some(a) && desk.take() == Some(b) && desk.take().is_none());
    }

    #[test]
    fn a_picture_lost_whole_is_noticed() {
        let mut desk = Desk::new();
        let t = Instant::now();
        assert!(desk.mention(0, t));
        let (ask, _) = desk.lost(t + TAIL, Duration::from_millis(5));
        assert_eq!(ask, vec![(0, vec![])]);
        desk.gone(0);
        assert_eq!((desk.next, desk.end), (1, 1));
    }

    #[test]
    fn nonsense_is_ignored() {
        let mut desk = Desk::new();
        let t = Instant::now();
        let ok = Head { frame: 0, index: 0, k: 1, m: 0, len: 10 };
        for h in [Head { k: 0, ..ok }, Head { index: 1, ..ok }, Head { len: 0, ..ok }, Head { len: 99, ..ok }, Head { len: u32::MAX, k: u16::MAX, ..ok }] {
            desk.piece(h, Bytes::from_static(&[0; 10]), t);
        }
        desk.piece(ok, Bytes::from_static(&[0; 9]), t);
        assert!(desk.take().is_none());
        assert!(Head::read(&[0; 5]).is_none());
        desk.piece(ok, Bytes::from_static(&[1; 10]), t);
        assert!(desk.take() == Some(vec![1; 10]));
        desk.piece(ok, Bytes::from_static(&[1; 10]), t);
        assert!(desk.take().is_none(), "the same picture never comes twice");
    }

    #[test]
    fn more_loss_means_more_spares() {
        assert_eq!(spares(20, 0.0), 1);
        assert!(spares(20, 0.02) >= 3 && spares(20, 0.02) <= 6);
        assert!(spares(200, 0.02) < 25);
        assert!(spares(20, 0.9) <= 12);
    }
}
