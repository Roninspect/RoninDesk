//! A bad internet line between two endpoints on this PC, to measure freezes.
//!
//! One endpoint only speaks IPv4 and the other only IPv6, so they cannot find
//! a way around the slow, lossy relay in the middle.

use super::*;
use std::{
    collections::VecDeque,
    net::{Ipv4Addr, Ipv6Addr, SocketAddr, UdpSocket},
    sync::atomic::AtomicBool,
    time::Instant,
};

#[link(name = "winmm")]
extern "system" {
    fn timeBeginPeriod(ms: u32) -> u32;
}

#[derive(Clone, Copy)]
struct Line {
    /// One way, in milliseconds.
    delay: u64,
    /// Random extra delay, which also reorders packets.
    jitter: u64,
    loss: f64,
    mbit: f64,
}

struct Dice(u64);
impl Dice {
    fn roll(&mut self) -> f64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 11) as f64 / (1u64 << 53) as f64
    }
}

/// Carries packets from `from` to `to` until `over`.
fn carry(from: Arc<UdpSocket>, to: Arc<UdpSocket>, dest: impl Fn() -> Option<SocketAddr> + Send + 'static, seen: impl Fn(SocketAddr) + Send + 'static, line: Line, seed: u64, over: Arc<AtomicBool>) {
    let queue = Arc::new(Mutex::new(VecDeque::<(Instant, Vec<u8>)>::new()));
    let (q, o) = (queue.clone(), over.clone());
    std::thread::spawn(move || {
        while !o.load(Ordering::Relaxed) {
            let now = Instant::now();
            let mut due = Vec::new();
            {
                let mut q = q.lock().unwrap();
                let mut i = 0;
                while i < q.len() {
                    if q[i].0 <= now { due.push(q.remove(i).unwrap().1) } else { i += 1 }
                }
            }
            for p in &due {
                if let Some(d) = dest() { let _ = to.send_to(p, d); }
            }
            if due.is_empty() { std::thread::sleep(Duration::from_micros(300)); }
        }
    });
    std::thread::spawn(move || {
        let (mut dice, mut free) = (Dice(seed), Instant::now());
        let mut buf = vec![0u8; 65536];
        from.set_read_timeout(Some(Duration::from_millis(100))).unwrap();
        while !over.load(Ordering::Relaxed) {
            let Ok((n, who)) = from.recv_from(&mut buf) else { continue };
            seen(who);
            let now = Instant::now();
            if dice.roll() < line.loss { continue }
            // A full router drops what would wait too long.
            if free > now + Duration::from_millis(150) { continue }
            free = free.max(now) + Duration::from_secs_f64(n as f64 * 8.0 / (line.mbit * 1e6));
            let at = free + Duration::from_secs_f64((line.delay as f64 + dice.roll() * line.jitter as f64) / 1000.0);
            queue.lock().unwrap().push_back((at, buf[..n].to_vec()));
        }
    });
}

struct Pair {
    host: i64,
    viewer: i64,
    over: Arc<AtomicBool>,
}

impl Drop for Pair {
    fn drop(&mut self) {
        rl_close(self.host);
        rl_close(self.viewer);
        self.over.store(true, Ordering::Relaxed);
    }
}

/// `old` uses what version 0.3 did.
fn join(line: Line, old: bool) -> Pair {
    unsafe { timeBeginPeriod(1) };
    let rt = runtime().unwrap();
    let over = Arc::new(AtomicBool::new(false));
    let build = |addr: SocketAddr| {
        let how = if old {
            QuicTransportConfig::builder().send_window(SEND_WINDOW).max_idle_timeout(Some(VarInt::from_u32(DEAD_AFTER_MS).into())).keep_alive_interval(Duration::from_secs(2)).build()
        } else { transport() };
        rt.block_on(async move {
            Endpoint::builder(presets::Minimal)
                .relay_mode(iroh::RelayMode::Disabled)
                .clear_ip_transports()
                .bind_addr(addr).unwrap()
                .alpns(if old { vec![ALPN_OLD.to_vec()] } else { vec![ALPN.to_vec(), ALPN_OLD.to_vec()] })
                .transport_config(how)
                .bind().await.unwrap()
        })
    };
    let host = build((Ipv6Addr::LOCALHOST, 0).into());
    let viewer = build((Ipv4Addr::LOCALHOST, 0).into());
    let host_at = host.bound_sockets()[0];
    let near = Arc::new(UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).unwrap());
    let far = Arc::new(UdpSocket::bind((Ipv6Addr::LOCALHOST, 0)).unwrap());
    let caller = Arc::new(Mutex::new(None));
    let (c1, c2) = (caller.clone(), caller);
    carry(near.clone(), far.clone(), move || Some(host_at), move |w| *c1.lock().unwrap() = Some(w), line, 0x9E37_79B9, over.clone());
    carry(far, near.clone(), move || *c2.lock().unwrap(), |_| (), line, 0x1234_5678_9ABC, over.clone());
    let addr = EndpointAddr::new(host.id()).with_ip_addr(near.local_addr().unwrap());
    let host_node = keep_node(rt, host);
    let viewer_node = keep_node(rt, viewer);
    let answer = std::thread::spawn(move || unsafe {
        let mut who = [0u8; 32];
        rl_accept(host_node, who.as_mut_ptr(), 10_000)
    });
    let ep = node(viewer_node).unwrap();
    let viewer = rt.block_on(dial(&ep.ep, addr, 10_000));
    let host = answer.join().unwrap();
    assert!(host > 0 && viewer > 0, "no connection over the bad line: {host} {viewer}");
    assert_eq!(rl_modern(host), !old as i64);
    Pair { host, viewer, over }
}

#[derive(Debug)]
#[allow(dead_code)]
struct Report {
    fps: f64,
    freezes: usize,
    longest_ms: u64,
    delay_ms: u64,
    slow_ms: u64,
    skipped: usize,
}

/// Sends 60 pictures a second for `secs` and watches when they arrive.
fn watch(p: &Pair, secs: u64, mbit: f64) -> Report {
    let (host, viewer) = (p.host, p.viewer);
    let start = Instant::now();
    let sender = std::thread::spawn(move || {
        let mut n = 0u64;
        while start.elapsed() < Duration::from_secs(secs) {
            let size = (mbit * 1e6 / 8.0 / 60.0) as usize * if n % 7 == 0 { 2 } else { 1 };
            let mut f = vec![n as u8; size];
            f[..8].copy_from_slice(&n.to_le_bytes());
            f[8..16].copy_from_slice(&(start.elapsed().as_micros() as u64).to_le_bytes());
            unsafe { rl_send(host, 1, f.as_ptr(), f.len() as u64) };
            n += 1;
            let next = Duration::from_micros(n * 16_667);
            if let Some(w) = next.checked_sub(start.elapsed()) { std::thread::sleep(w); }
        }
    });
    let mut buf = vec![0u8; MAX_VIDEO];
    let (mut gaps, mut delays) = (Vec::new(), Vec::new());
    let (mut last, mut skipped, mut newest) = (None::<Instant>, 0, None::<u64>);
    while start.elapsed() < Duration::from_secs(secs) {
        let n = unsafe { rl_recv(viewer, 1, buf.as_mut_ptr(), buf.len() as u64, 100) };
        if n == RL_SKIPPED { skipped += 1 }
        assert!(n >= 0 || n == RL_SKIPPED, "the line broke: {n}");
        if n <= 0 { continue }
        let (id, sent) = (u64::from_le_bytes(buf[..8].try_into().unwrap()), u64::from_le_bytes(buf[8..16].try_into().unwrap()));
        assert!(newest.map_or(true, |x| id > x), "pictures must stay in order");
        assert!(buf[16..n as usize].iter().all(|&b| b == id as u8), "a picture was damaged");
        newest = Some(id);
        let now = Instant::now();
        // The first two seconds are for finding out how fast the line is.
        if start.elapsed() > Duration::from_secs(2) {
            delays.push(start.elapsed().as_micros() as u64 - sent);
            if let Some(l) = last { gaps.push((now - l).as_millis() as u64); }
        }
        last = Some(now);
    }
    sender.join().unwrap();
    delays.sort();
    let at = |q: f64| delays.get((delays.len() as f64 * q) as usize).copied().unwrap_or(0) / 1000;
    Report { fps: delays.len() as f64 / (secs - 2) as f64, freezes: gaps.iter().filter(|&&g| g > 200).count(), longest_ms: gaps.iter().max().copied().unwrap_or(0), delay_ms: at(0.5), slow_ms: at(0.99), skipped }
}

const LINES: [(&str, Line, f64); 5] = [
    ("home network", Line { delay: 1, jitter: 0, loss: 0.0, mbit: 300.0 }, 16.0),
    ("other city, 1% lost", Line { delay: 20, jitter: 3, loss: 0.01, mbit: 40.0 }, 8.0),
    ("far away, 1.5% lost", Line { delay: 120, jitter: 0, loss: 0.015, mbit: 40.0 }, 6.0),
    ("far away, 2% lost, uneven", Line { delay: 120, jitter: 12, loss: 0.02, mbit: 40.0 }, 6.0),
    ("weak mobile, 5% lost", Line { delay: 45, jitter: 15, loss: 0.05, mbit: 12.0 }, 3.0),
];

/// Prints a table: cargo test --release -- --ignored --nocapture compare
#[test]
#[ignore]
fn compare_with_version_3() {
    let runs: Vec<_> = LINES.iter().flat_map(|l| [(l, true), (l, false)]).map(|(l, old)| {
        std::thread::spawn(move || (l.0, old, watch(&join(l.1, old), 12, l.2)))
    }).collect();
    for r in runs {
        let (name, old, r) = r.join().unwrap();
        println!("{name:28} {} {r:?}", if old { "before" } else { "now   " });
    }
}

#[test]
fn lost_packets_do_not_freeze_the_picture() {
    let p = join(LINES[3].1, false);
    let r = watch(&p, 8, LINES[3].2);
    println!("{r:?}");
    assert!(r.fps > 50.0 && r.freezes <= 1 && r.skipped == 0, "{r:?}");
}

fn accept(peer: i64, dir: &std::path::Path, once: u32) {
    let d = dir.to_str().unwrap();
    assert_eq!(unsafe { rl_files_accept(peer, d.as_ptr(), d.len() as u64, 0, once) }, 1);
}

fn send(peer: i64, paths: &[&std::path::Path]) -> i64 {
    let list = paths.iter().map(|p| p.to_str().unwrap()).collect::<Vec<_>>().join("\n");
    unsafe { rl_files_send(peer, list.as_ptr(), list.len() as u64, 0) }
}

/// State of the sending or receiving side.
fn state(peer: i64, receiving: bool) -> i64 {
    rl_files_look(peer) >> if receiving { 32 } else { 0 } & 0xFFFF
}

fn text(peer: i64, what: u32) -> String {
    let mut b = [0u8; 4096];
    let n = unsafe { rl_files_text(peer, what, b.as_mut_ptr(), 4096) };
    String::from_utf8(b[..n as usize].to_vec()).unwrap()
}

/// Waits until that side is no longer busy.
fn settled(peer: i64, receiving: bool) -> i64 {
    let start = Instant::now();
    loop {
        let s = state(peer, receiving);
        if s > 1 { return s }
        assert!(start.elapsed() < Duration::from_secs(20), "files got stuck");
        std::thread::sleep(Duration::from_millis(20));
    }
}

fn scratch(name: &str) -> std::path::PathBuf {
    let d = std::env::temp_dir().join(format!("rd-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn count(dir: &std::path::Path) -> usize {
    std::fs::read_dir(dir).map_or(0, |d| d.count())
}

/// The picture must keep moving while a big file is on its way.
#[test]
fn folders_arrive_whole_while_the_picture_plays() {
    use std::fs;
    let (from, to) = (scratch("from"), scratch("to"));
    let top = from.join("Photos \u{c9}t\u{e9}");
    fs::create_dir_all(top.join("deep/er")).unwrap();
    fs::create_dir_all(top.join("nothing in here")).unwrap();
    let big: Vec<u8> = (0..12_000_003u32).map(|i| (i ^ (i >> 9)) as u8).collect();
    fs::write(top.join("big.bin"), &big).unwrap();
    fs::write(top.join("deep/er/note.txt"), "hello").unwrap();
    fs::write(top.join("empty.txt"), "").unwrap();
    fs::write(from.join("one.txt"), "1").unwrap();
    let long_ago = std::time::UNIX_EPOCH + Duration::from_secs(1_500_000_000);
    fs::File::options().write(true).open(from.join("one.txt")).unwrap().set_modified(long_ago).unwrap();

    let p = join(LINES[1].1, false);
    accept(p.host, &to, 0);
    assert_eq!(send(p.viewer, &[&top, &from.join("one.txt")]), 1);
    assert_eq!(send(p.viewer, &[&top]), 0, "one at a time");
    let r = watch(&p, 6, 6.0);
    println!("{r:?}");
    assert!(r.fps > 50.0 && r.freezes == 0, "{r:?}");
    assert_eq!((settled(p.viewer, false), settled(p.host, true)), (2, 2), "{}", text(p.viewer, 0));

    let got = to.join("Photos \u{c9}t\u{e9}");
    assert!(fs::read(got.join("big.bin")).unwrap() == big);
    assert_eq!(fs::read_to_string(got.join("deep/er/note.txt")).unwrap(), "hello");
    assert!(got.join("nothing in here").is_dir() && fs::read(got.join("empty.txt")).unwrap().is_empty());
    assert_eq!(fs::metadata(to.join("one.txt")).unwrap().modified().unwrap(), long_ago);
    assert_eq!(text(p.host, 2).lines().count(), 2);
    assert_eq!(text(p.host, 2), "", "told only once");

    // The same name again must not replace what is there.
    assert_eq!(send(p.viewer, &[&from.join("one.txt")]), 1);
    assert_eq!((settled(p.viewer, false), settled(p.host, true)), (2, 2));
    assert!(to.join("one (2).txt").is_file());
    let _ = (fs::remove_dir_all(from), fs::remove_dir_all(to));
}

#[test]
fn files_are_refused_unless_this_pc_is_open_for_them() {
    let (from, to) = (scratch("shut-from"), scratch("shut-to"));
    std::fs::write(from.join("a.txt"), "a").unwrap();
    let p = join(LINES[0].1, false);
    assert_eq!(send(p.host, &[&from.join("a.txt")]), 1);
    assert_eq!(settled(p.host, false), 3);
    assert!(text(p.host, 0).contains("does not take files"), "{}", text(p.host, 0));
    accept(p.viewer, &to, 1);
    assert_eq!(send(p.host, &[&from.join("a.txt")]), 1);
    assert_eq!((settled(p.host, false), settled(p.viewer, true)), (2, 2));
    assert_eq!(send(p.host, &[&from.join("a.txt")]), 1, "it was open for one delivery only");
    assert_eq!(settled(p.host, false), 3);
    assert_eq!(count(&to), 1);
    assert_eq!(send(p.host, &[&from.join("gone.txt")]), 1);
    assert_eq!(settled(p.host, false), 3);
    let _ = (std::fs::remove_dir_all(from), std::fs::remove_dir_all(to));
}

/// The other PC is the user's own, but it could have been broken into.
#[test]
fn a_hostile_sender_cannot_leave_the_folder() {
    let outer = scratch("hostile");
    let to = outer.join("in/box");
    let p = join(LINES[0].1, false);
    let raw = peer(p.viewer).unwrap().bulk.tx.clone();
    let file = |name: &str, body: &[u8]| {
        let mut m = b"N".to_vec();
        m.extend_from_slice(&(body.len() as u64).to_le_bytes());
        m.extend_from_slice(&0u64.to_le_bytes());
        m.extend_from_slice(name.as_bytes());
        m
    };
    let evil = |name: &str| vec![file(name, b"evil"), b"Wevil".to_vec(), b"Z".to_vec()];
    let begin = [b"B".to_vec(), vec![0; 12]].concat();
    let mut tries: Vec<Vec<Vec<u8>>> = ["../../evil.txt", "..\\evil.txt", "C:/evil.txt", "/evil.txt", "a/../../evil.txt", "evil.txt:x", "NUL"].iter().map(|n| evil(n)).collect();
    tries.push(vec![b"D../out".to_vec(), b"Z".to_vec()]);
    tries.push(vec![file("more.txt", b"1"), b"W12345".to_vec(), b"Z".to_vec()]);
    tries.push(vec![file("less.txt", b"12345"), b"W1".to_vec(), b"Z".to_vec()]);
    tries.push(vec![b"Wstray".to_vec()]);
    tries.push(vec![b"N12".to_vec()]);
    for (i, t) in tries.into_iter().enumerate() {
        accept(p.host, &to, 0);
        raw.blocking_send(begin.clone()).unwrap();
        for m in t { raw.blocking_send(m).unwrap(); }
        std::thread::sleep(Duration::from_millis(60));
        assert_eq!(settled(p.host, true), 3, "try {i}");
        assert_eq!((count(&outer), count(&outer.join("in")), count(&to)), (1, 1, 0), "try {i} left something behind");
    }
    let _ = std::fs::remove_dir_all(outer);
}

#[test]
fn cancelling_leaves_nothing_half_done() {
    let (from, to) = (scratch("stop-from"), scratch("stop-to"));
    std::fs::write(from.join("big.bin"), vec![7u8; 60_000_000]).unwrap();
    let p = join(LINES[1].1, false);
    for by in [p.viewer, p.host] {
        accept(p.host, &to, 0);
        assert_eq!(send(p.viewer, &[&from.join("big.bin")]), 1);
        std::thread::sleep(Duration::from_millis(700));
        assert_eq!(state(p.host, true), 1);
        assert_eq!(count(&to), 1);
        rl_files_cancel(by);
        assert_eq!((settled(p.viewer, false), settled(p.host, true)), (3, 3));
        assert_eq!(text(p.viewer, 0), "Cancelled.");
        std::thread::sleep(Duration::from_millis(100));
        assert_eq!(count(&to), 0, "the half file must be gone");
    }
    let _ = (std::fs::remove_dir_all(from), std::fs::remove_dir_all(to));
}

/// Copied pictures come over the bulk channel, whole.
#[test]
fn big_copies_arrive() {
    let p = join(LINES[0].1, false);
    let data: Vec<u8> = (0..3_000_000u32).map(|i| (i * 7) as u8).collect();
    assert_eq!(unsafe { rl_send(p.viewer, 2, data.as_ptr(), data.len() as u64) }, 1);
    assert_eq!(rl_copy_wait(p.host, 5000), data.len() as i64);
    let mut buf = vec![0u8; 4_000_000];
    let n = unsafe { rl_recv(p.host, 2, buf.as_mut_ptr(), buf.len() as u64, 5000) };
    assert!(buf[..n as usize] == data);
}

/// Video that needs more than the line has: fewer pictures, but never a jam.
#[test]
fn a_line_too_narrow_does_not_pile_up() {
    let p = join(Line { delay: 20, jitter: 0, loss: 0.005, mbit: 4.0 }, false);
    let r = watch(&p, 8, 8.0);
    println!("{r:?}");
    assert!(r.fps > 15.0 && r.delay_ms < 500 && r.skipped == 0, "{r:?}");
}

/// A PC that was not updated yet can still be used.
#[test]
fn an_older_pc_still_works() {
    let p = join(LINES[0].1, true);
    let r = watch(&p, 4, 8.0);
    assert!(r.fps > 50.0, "{r:?}");
    assert_eq!(unsafe { rl_send(p.host, 2, b"x".as_ptr(), 1) }, RL_BAD_ARG);
}

/// How fast a big file goes: cargo test --release -- --ignored --nocapture --test-threads=1 big_file_speed
#[test]
#[ignore]
fn big_file_speed() {
    let from = scratch("speed");
    let f = from.join("big.bin");
    std::fs::write(&f, vec![7u8; 300 << 20]).unwrap();
    for round in 0..4 {
        let to = scratch("speed-to");
        let start = |_| unsafe {
            let (mut secret, mut id) = ([0u8; 32], [0u8; 32]);
            rl_new_secret(secret.as_mut_ptr());
            (rl_start(secret.as_ptr(), id.as_mut_ptr()), id)
        };
        let ((host, host_id), (viewer, _)) = (start(0), start(1));
        // The address is handed over, so that nothing depends on the internet.
        let addr = EndpointAddr::from_parts(EndpointId::from_bytes(&host_id).unwrap(), node(host).unwrap().ep.bound_sockets().into_iter().map(|a| iroh::TransportAddr::Ip(SocketAddr::new(if a.is_ipv4() { Ipv4Addr::LOCALHOST.into() } else { Ipv6Addr::LOCALHOST.into() }, a.port()))));
        let answer = std::thread::spawn(move || unsafe { rl_accept(host, [0u8; 32].as_mut_ptr(), 10_000) });
        let v = runtime().unwrap().block_on(dial(&node(viewer).unwrap().ep, addr, 10_000));
        let h = answer.join().unwrap();
        assert!(h > 0 && v > 0);
        accept(h, &to, 0);
        let began = Instant::now();
        let playing = round % 2 == 1;
        let over = Arc::new(AtomicBool::new(false));
        let o = over.clone();
        let film = std::thread::spawn(move || {
            let frame = vec![1u8; 30_000];
            let mut b = vec![0u8; MAX_VIDEO];
            while playing && !o.load(Ordering::Relaxed) {
                unsafe { rl_send(h, 1, frame.as_ptr(), frame.len() as u64); rl_recv(v, 1, b.as_mut_ptr(), b.len() as u64, 1); }
                std::thread::sleep(Duration::from_millis(16));
            }
        });
        assert_eq!(send(v, &[&f]), 1);
        let mut line = String::new();
        while state(v, false) == 1 && began.elapsed() < Duration::from_secs(12) {
            std::thread::sleep(Duration::from_millis(500));
            let done = rl_files_look(v) >> 16 & 0xFFFF;
            let p = peer(v).unwrap();
            for x in p.conn.paths().iter().filter(|x| x.is_selected()) {
                let s = x.stats();
                line += &format!("\n   {done:4}  cwnd {:8}  rtt {:6} us  lost {}  ip {}", s.cwnd, x.rtt().as_micros(), s.lost_packets, x.is_ip());
            }
        }
        println!("round {round} picture {playing}: state {} after {} ms{line}", state(v, false), began.elapsed().as_millis());
        over.store(true, Ordering::Relaxed);
        film.join().unwrap();
        rl_close(v); rl_close(h); rl_stop(viewer); rl_stop(host);
        let _ = std::fs::remove_dir_all(to);
    }
    let _ = std::fs::remove_dir_all(from);
}
