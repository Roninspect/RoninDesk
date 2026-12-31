//! Small blocking C interface over iroh, used by the Blood app.
//!
//! It only moves bytes between two identified PCs. Deciding who is trusted is
//! the Blood side's job: `rl_accept` reports the verified identity of the
//! caller and the app closes the connection if it is not on its list.
//!
//! Every connection has two channels:
//!   0 = control (reliable, never dropped: input, clipboard, permissions)
//!   1 = video   (a frame is refused while the previous one is still queued)

use std::{
    collections::HashMap,
    slice,
    sync::{
        atomic::{AtomicI64, Ordering},
        Arc, Mutex, OnceLock,
    },
    time::Duration,
};

use iroh::{
    endpoint::{presets, Connection, QuicTransportConfig, RecvStream, SendStream, VarInt},
    Endpoint, EndpointId, SecretKey,
};
use tokio::{
    runtime::Runtime,
    sync::{mpsc, Mutex as AsyncMutex},
    time::timeout,
};

const ALPN: &[u8] = b"remote-desk/1";
const HELLO: &[u8; 4] = b"RDK1";
const MAX_CONTROL: usize = 1 << 20;
const MAX_VIDEO: usize = 16 << 20;
/// Unsent bytes allowed in flight. Small enough to keep delay low.
const SEND_WINDOW: u64 = 768 * 1024;
const SETUP_TIMEOUT: Duration = Duration::from_secs(10);
/// A line this long without any answer is dead, and is dialled again.
const DEAD_AFTER_MS: u32 = 8000;

pub const RL_TIMEOUT: i64 = 0;
pub const RL_CLOSED: i64 = -1;
pub const RL_BAD_ARG: i64 = -2;
pub const RL_FAILED: i64 = -3;
pub const RL_TOO_SMALL: i64 = -4;

struct Peer {
    conn: Connection,
    tx: [mpsc::Sender<Vec<u8>>; 2],
    rx: [AsyncMutex<mpsc::Receiver<Vec<u8>>>; 2],
}

struct Node {
    ep: Endpoint,
    incoming: AsyncMutex<mpsc::Receiver<Arc<Peer>>>,
}

#[derive(Default)]
struct State {
    nodes: HashMap<i64, Arc<Node>>,
    peers: HashMap<i64, Arc<Peer>>,
}

fn state() -> &'static Mutex<State> {
    static S: OnceLock<Mutex<State>> = OnceLock::new();
    S.get_or_init(Default::default)
}

fn runtime() -> Option<&'static Runtime> {
    static R: OnceLock<Option<Runtime>> = OnceLock::new();
    R.get_or_init(|| {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .ok()
    })
    .as_ref()
}

fn next_id() -> i64 {
    static N: AtomicI64 = AtomicI64::new(1);
    N.fetch_add(1, Ordering::Relaxed)
}

fn with_state<T>(f: impl FnOnce(&mut State) -> T) -> T {
    let mut guard = state().lock().unwrap_or_else(|e| e.into_inner());
    f(&mut guard)
}

fn node(id: i64) -> Option<Arc<Node>> {
    with_state(|s| s.nodes.get(&id).cloned())
}

fn peer(id: i64) -> Option<Arc<Peer>> {
    with_state(|s| s.peers.get(&id).cloned())
}

fn millis(ms: u32) -> Duration {
    Duration::from_millis(ms as u64)
}

async fn write_loop(mut out: SendStream, mut rx: mpsc::Receiver<Vec<u8>>, conn: Connection) {
    while let Some(msg) = rx.recv().await {
        let len = (msg.len() as u32).to_le_bytes();
        if out.write_all(&len).await.is_err() || out.write_all(&msg).await.is_err() {
            break;
        }
    }
    conn.close(VarInt::from_u32(0), b"done");
}

async fn read_loop(mut inp: RecvStream, tx: mpsc::Sender<Vec<u8>>, max: usize, conn: Connection) {
    loop {
        let mut len = [0u8; 4];
        if inp.read_exact(&mut len).await.is_err() {
            break;
        }
        let len = u32::from_le_bytes(len) as usize;
        if len == 0 || len > max {
            break;
        }
        let mut msg = vec![0u8; len];
        if inp.read_exact(&mut msg).await.is_err() || tx.send(msg).await.is_err() {
            break;
        }
    }
    conn.close(VarInt::from_u32(0), b"done");
}

/// Opens both channels. Each side sends a short greeting on the streams it
/// opens, because QUIC only announces a stream once it carries data.
async fn open_channels(conn: Connection, dialer: bool) -> Option<Arc<Peer>> {
    let setup = async {
        let (mut ctl_out, mut ctl_in) = if dialer {
            conn.open_bi().await.ok()?
        } else {
            conn.accept_bi().await.ok()?
        };
        let mut vid_out = conn.open_uni().await.ok()?;
        ctl_out.write_all(HELLO).await.ok()?;
        vid_out.write_all(HELLO).await.ok()?;
        let mut vid_in = conn.accept_uni().await.ok()?;
        let mut hello = [0u8; 4];
        ctl_in.read_exact(&mut hello).await.ok()?;
        if &hello != HELLO {
            return None;
        }
        vid_in.read_exact(&mut hello).await.ok()?;
        if &hello != HELLO {
            return None;
        }
        // Mouse and keyboard overtake video when the line is busy.
        let _ = ctl_out.set_priority(10);
        let _ = vid_out.set_priority(0);
        Some((ctl_out, ctl_in, vid_out, vid_in))
    };
    let Some((ctl_out, ctl_in, vid_out, vid_in)) = timeout(SETUP_TIMEOUT, setup).await.ok()? else {
        conn.close(VarInt::from_u32(1), b"setup");
        return None;
    };

    let (ctl_tx, ctl_q) = mpsc::channel(256);
    let (vid_tx, vid_q) = mpsc::channel(1);
    let (ctl_push, ctl_rx) = mpsc::channel(256);
    let (vid_push, vid_rx) = mpsc::channel(4);
    tokio::spawn(write_loop(ctl_out, ctl_q, conn.clone()));
    tokio::spawn(write_loop(vid_out, vid_q, conn.clone()));
    tokio::spawn(read_loop(ctl_in, ctl_push, MAX_CONTROL, conn.clone()));
    tokio::spawn(read_loop(vid_in, vid_push, MAX_VIDEO, conn.clone()));
    Some(Arc::new(Peer {
        conn,
        tx: [ctl_tx, vid_tx],
        rx: [AsyncMutex::new(ctl_rx), AsyncMutex::new(vid_rx)],
    }))
}

fn keep(p: Arc<Peer>) -> i64 {
    let id = next_id();
    with_state(|s| s.peers.insert(id, p));
    id
}

/// Fills `out32` with a new secret key.
///
/// # Safety
/// `out32` must point to 32 writable bytes.
#[no_mangle]
pub unsafe extern "C" fn rl_new_secret(out32: *mut u8) -> i64 {
    if out32.is_null() {
        return RL_BAD_ARG;
    }
    let key = SecretKey::generate().to_bytes();
    slice::from_raw_parts_mut(out32, 32).copy_from_slice(&key);
    1
}

/// Works out the public ID of a secret key without going online.
///
/// # Safety
/// `secret32` must point to 32 readable bytes and `out_id32` to 32 writable ones.
#[no_mangle]
pub unsafe extern "C" fn rl_public_id(secret32: *const u8, out_id32: *mut u8) -> i64 {
    if secret32.is_null() || out_id32.is_null() {
        return RL_BAD_ARG;
    }
    let mut secret = [0u8; 32];
    secret.copy_from_slice(slice::from_raw_parts(secret32, 32));
    let id = SecretKey::from_bytes(&secret).public();
    slice::from_raw_parts_mut(out_id32, 32).copy_from_slice(id.as_bytes());
    1
}

/// Starts this PC's endpoint and writes its public ID to `out_id32`.
///
/// # Safety
/// `secret32` must point to 32 readable bytes and `out_id32` to 32 writable ones.
#[no_mangle]
pub unsafe extern "C" fn rl_start(secret32: *const u8, out_id32: *mut u8) -> i64 {
    if secret32.is_null() || out_id32.is_null() {
        return RL_BAD_ARG;
    }
    let Some(rt) = runtime() else { return RL_FAILED };
    let mut secret = [0u8; 32];
    secret.copy_from_slice(slice::from_raw_parts(secret32, 32));
    let key = SecretKey::from_bytes(&secret);
    slice::from_raw_parts_mut(out_id32, 32).copy_from_slice(key.public().as_bytes());

    let transport = QuicTransportConfig::builder()
        .send_window(SEND_WINDOW)
        .max_idle_timeout(Some(VarInt::from_u32(DEAD_AFTER_MS).into()))
        .keep_alive_interval(Duration::from_secs(2))
        .build();
    let Ok(ep) = rt.block_on(
        Endpoint::builder(presets::N0)
            .secret_key(key)
            .alpns(vec![ALPN.to_vec()])
            .transport_config(transport)
            .bind(),
    ) else {
        return RL_FAILED;
    };

    let (tx, rx) = mpsc::channel(8);
    let listener = ep.clone();
    rt.spawn(async move {
        while let Some(incoming) = listener.accept().await {
            let tx = tx.clone();
            // One slow or hostile caller must not hold up the next one.
            tokio::spawn(async move {
                let Ok(Ok(conn)) = timeout(SETUP_TIMEOUT, incoming).await else { return };
                if let Some(p) = open_channels(conn, false).await {
                    let _ = tx.send(p).await;
                }
            });
        }
    });

    let id = next_id();
    let node = Arc::new(Node { ep, incoming: AsyncMutex::new(rx) });
    with_state(|s| s.nodes.insert(id, node));
    id
}

/// Waits until this PC can be reached from the internet. 1 = yes, 0 = timed out.
#[no_mangle]
pub extern "C" fn rl_online(node_id: i64, timeout_ms: u32) -> i64 {
    let (Some(rt), Some(n)) = (runtime(), node(node_id)) else { return RL_BAD_ARG };
    rt.block_on(async { timeout(millis(timeout_ms), n.ep.online()).await.is_ok() }) as i64
}

/// Connects to the PC with the given ID. Returns a connection handle.
///
/// # Safety
/// `id32` must point to 32 readable bytes.
#[no_mangle]
pub unsafe extern "C" fn rl_connect(node_id: i64, id32: *const u8, timeout_ms: u32) -> i64 {
    if id32.is_null() {
        return RL_BAD_ARG;
    }
    let (Some(rt), Some(n)) = (runtime(), node(node_id)) else { return RL_BAD_ARG };
    let mut raw = [0u8; 32];
    raw.copy_from_slice(slice::from_raw_parts(id32, 32));
    let Ok(id) = EndpointId::from_bytes(&raw) else { return RL_BAD_ARG };
    rt.block_on(async {
        match timeout(millis(timeout_ms), n.ep.connect(id, ALPN)).await {
            Err(_) => RL_TIMEOUT,
            Ok(Err(_)) => RL_FAILED,
            Ok(Ok(conn)) => open_channels(conn, true).await.map_or(RL_FAILED, keep),
        }
    })
}

/// Waits for a caller, and writes its verified ID to `out_id32`.
///
/// # Safety
/// `out_id32` must point to 32 writable bytes.
#[no_mangle]
pub unsafe extern "C" fn rl_accept(node_id: i64, out_id32: *mut u8, timeout_ms: u32) -> i64 {
    if out_id32.is_null() {
        return RL_BAD_ARG;
    }
    let (Some(rt), Some(n)) = (runtime(), node(node_id)) else { return RL_BAD_ARG };
    let got = rt.block_on(async {
        timeout(millis(timeout_ms), async { n.incoming.lock().await.recv().await }).await
    });
    match got {
        Err(_) => RL_TIMEOUT,
        Ok(None) => RL_CLOSED,
        Ok(Some(p)) => {
            slice::from_raw_parts_mut(out_id32, 32).copy_from_slice(p.conn.remote_id().as_bytes());
            keep(p)
        }
    }
}

/// Queues a message. On the video channel, 0 means "busy, skip this frame".
///
/// # Safety
/// `data` must point to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn rl_send(peer_id: i64, channel: u32, data: *const u8, len: u64) -> i64 {
    let max = if channel == 0 { MAX_CONTROL } else { MAX_VIDEO };
    if data.is_null() || channel > 1 || len == 0 || len > max as u64 {
        return RL_BAD_ARG;
    }
    let (Some(rt), Some(p)) = (runtime(), peer(peer_id)) else { return RL_CLOSED };
    if p.conn.close_reason().is_some() {
        return RL_CLOSED;
    }
    let msg = slice::from_raw_parts(data, len as usize).to_vec();
    if channel == 1 {
        return match p.tx[1].try_send(msg) {
            Ok(()) => 1,
            Err(mpsc::error::TrySendError::Full(_)) => 0,
            Err(mpsc::error::TrySendError::Closed(_)) => RL_CLOSED,
        };
    }
    match rt.block_on(p.tx[0].send(msg)) {
        Ok(()) => 1,
        Err(_) => RL_CLOSED,
    }
}

/// 1 when the video channel can take another frame, so encoding is not wasted.
#[no_mangle]
pub extern "C" fn rl_video_ready(peer_id: i64) -> i64 {
    match peer(peer_id) {
        Some(p) if p.conn.close_reason().is_none() => (p.tx[1].capacity() > 0) as i64,
        _ => RL_CLOSED,
    }
}

/// Receives one message and returns its size, 0 on timeout.
///
/// # Safety
/// `out` must point to `cap` writable bytes.
#[no_mangle]
pub unsafe extern "C" fn rl_recv(
    peer_id: i64,
    channel: u32,
    out: *mut u8,
    cap: u64,
    timeout_ms: u32,
) -> i64 {
    if out.is_null() || channel > 1 {
        return RL_BAD_ARG;
    }
    let (Some(rt), Some(p)) = (runtime(), peer(peer_id)) else { return RL_CLOSED };
    let got = rt.block_on(async {
        timeout(millis(timeout_ms), async { p.rx[channel as usize].lock().await.recv().await }).await
    });
    match got {
        Err(_) => RL_TIMEOUT,
        Ok(None) => RL_CLOSED,
        Ok(Some(m)) if m.len() as u64 > cap => RL_TOO_SMALL,
        Ok(Some(m)) => {
            slice::from_raw_parts_mut(out, m.len()).copy_from_slice(&m);
            m.len() as i64
        }
    }
}

/// Connection quality: bit 32 is set for a direct path, low 32 bits are the
/// round trip in microseconds.
#[no_mangle]
pub extern "C" fn rl_info(peer_id: i64) -> i64 {
    let Some(p) = peer(peer_id) else { return RL_CLOSED };
    if p.conn.close_reason().is_some() {
        return RL_CLOSED;
    }
    let paths = p.conn.paths();
    let Some(path) = paths.iter().find(|x| x.is_selected()) else { return 0 };
    let rtt = path.rtt().as_micros().min(u32::MAX as u128) as i64;
    ((path.is_ip() as i64) << 32) | rtt
}

#[no_mangle]
pub extern "C" fn rl_close(peer_id: i64) {
    if let Some(p) = with_state(|s| s.peers.remove(&peer_id)) {
        p.conn.close(VarInt::from_u32(0), b"bye");
    }
}

#[no_mangle]
pub extern "C" fn rl_stop(node_id: i64) {
    let n = with_state(|s| s.nodes.remove(&node_id));
    if let (Some(rt), Some(n)) = (runtime(), n) {
        let _ = rt.block_on(async { timeout(Duration::from_secs(3), n.ep.close()).await });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Instant;

    unsafe fn start() -> (i64, [u8; 32]) {
        let (mut secret, mut id) = ([0u8; 32], [0u8; 32]);
        assert_eq!(rl_new_secret(secret.as_mut_ptr()), 1);
        let n = rl_start(secret.as_ptr(), id.as_mut_ptr());
        assert!(n > 0, "start failed: {n}");
        (n, id)
    }

    /// Two identities find each other over the internet by ID alone.
    #[test]
    fn two_pcs_connect_by_id() {
        unsafe {
            let t = Instant::now();
            let (host, host_id) = start();
            assert_ne!(host_id, [0u8; 32]);
            let (viewer, viewer_id) = start();
            assert_eq!(rl_online(host, 20_000), 1, "host never came online");
            assert_eq!(rl_online(viewer, 20_000), 1, "viewer never came online");
            println!("both online after {:?}", t.elapsed());

            let accept = std::thread::spawn(move || {
                let mut who = [0u8; 32];
                (rl_accept(host, who.as_mut_ptr(), 40_000), who)
            });
            let t = Instant::now();
            let mut v = 0;
            // A brand-new ID can take a few seconds to become findable.
            for _ in 0..6 {
                v = rl_connect(viewer, host_id.as_ptr(), 6_000);
                if v > 0 {
                    break;
                }
                std::thread::sleep(Duration::from_secs(1));
            }
            assert!(v > 0, "connect failed: {v}");
            let (h, who) = accept.join().unwrap();
            assert!(h > 0, "accept failed: {h}");
            assert_eq!(who, viewer_id, "caller identity must be the verified one");
            println!("connected after {:?}", t.elapsed());

            let mut buf = vec![0u8; MAX_VIDEO];
            assert_eq!(rl_send(v, 0, b"mouse".as_ptr(), 5), 1);
            assert_eq!(rl_recv(h, 0, buf.as_mut_ptr(), buf.len() as u64, 5_000), 5);
            assert_eq!(&buf[..5], b"mouse");

            let frame = vec![7u8; 100_000];
            let t = Instant::now();
            let mut got = 0;
            while got < 100 {
                rl_send(h, 1, frame.as_ptr(), frame.len() as u64);
                let n = rl_recv(v, 1, buf.as_mut_ptr(), buf.len() as u64, 50);
                assert!(n >= 0, "video channel failed: {n}");
                if n > 0 {
                    assert_eq!(n, 100_000);
                    got += 1;
                }
                assert!(t.elapsed() < Duration::from_secs(30), "video too slow: {got}/100");
            }
            println!("100 video frames (10 MB) in {:?}", t.elapsed());

            let info = rl_info(v);
            println!("direct: {}, round trip: {} us", info >> 32 == 1, info & 0xffff_ffff);

            rl_close(v);
            assert_eq!(rl_recv(h, 0, buf.as_mut_ptr(), buf.len() as u64, 5_000), RL_CLOSED);
            assert_eq!(rl_send(h, 0, b"x".as_ptr(), 1), RL_CLOSED);
            rl_stop(viewer);
            rl_stop(host);
        }
    }

    #[test]
    fn bad_arguments_are_refused() {
        unsafe {
            assert_eq!(rl_new_secret(std::ptr::null_mut()), RL_BAD_ARG);
            assert_eq!(rl_send(999_999, 0, b"x".as_ptr(), 1), RL_CLOSED);
            assert_eq!(rl_send(1, 2, b"x".as_ptr(), 1), RL_BAD_ARG);
            assert_eq!(rl_send(1, 0, b"x".as_ptr(), MAX_CONTROL as u64 + 1), RL_BAD_ARG);
            assert_eq!(rl_info(999_999), RL_CLOSED);
        }
    }
}
