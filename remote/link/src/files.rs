//! Files, folders and big copies between two connected PCs.
//!
//! They share the bulk channel, which gives way to the picture. Every message
//! starts with one letter:
//!   c / C   part of a copied item, and its last part
//!   B       files are coming: total bytes, number of files
//!   D       a folder: path
//!   N       a file: size, time it was changed, path
//!   W       the next bytes of that file
//!   Z       that was all            K  all of it arrived
//!   X       it stopped, and why (said by the receiver)
//!   Y       it stopped, and why (said by the sender)
//!
//! Received files only ever land in one folder. Names from the other PC are
//! checked, never trusted.

use std::{
    collections::HashMap,
    fs::{self, File, OpenOptions},
    io::{self, Read, Write},
    path::{Path, PathBuf},
    sync::{
        atomic::{AtomicBool, AtomicI64, AtomicU64, Ordering::SeqCst},
        mpsc as plain, Arc, Mutex,
    },
    time::{Duration, SystemTime, UNIX_EPOCH},
};

use tokio::sync::mpsc;

use crate::MAX_BULK;

const CHUNK: usize = 256 * 1024;
pub const MAX_COPY: usize = 64 << 20;
const MAX_DEPTH: usize = 60;
const PART: &str = ".ronindesk-part";

// States; 0 means that nothing happened yet.
const RUNNING: i64 = 1;
const DONE: i64 = 2;
const FAILED: i64 = 3;

#[link(name = "advapi32")]
extern "system" {
    fn ImpersonateLoggedOnUser(token: isize) -> i32;
}
#[link(name = "kernel32")]
extern "system" {
    fn CloseHandle(h: isize) -> i32;
}

/// The person whose files these are. The always-on part runs as Windows itself
/// and must not read or write with those rights. 0 is this process's own user.
pub struct Person(pub isize);

impl Person {
    /// Makes this thread act as that person.
    fn become_them(&self) -> io::Result<()> {
        if self.0 != 0 && unsafe { ImpersonateLoggedOnUser(self.0) } == 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }
}

impl Drop for Person {
    fn drop(&mut self) {
        if self.0 != 0 {
            unsafe { CloseHandle(self.0) };
        }
    }
}

/// Where received files go. `once` takes one delivery and then closes.
pub struct Inbox {
    pub dir: PathBuf,
    pub who: Arc<Person>,
    pub once: bool,
}

/// How one direction is doing.
#[derive(Default)]
pub struct Side {
    state: AtomicI64,
    done: AtomicU64,
    total: AtomicU64,
    stop: AtomicBool,
    why: Mutex<String>,
}

impl Side {
    fn start(&self) -> bool {
        if self.state.swap(RUNNING, SeqCst) == RUNNING {
            return false;
        }
        self.done.store(0, SeqCst);
        self.total.store(0, SeqCst);
        self.stop.store(false, SeqCst);
        true
    }

    /// Lets go of how the last delivery ended, so that the next one is news.
    pub fn forget(&self) {
        let was = self.state.load(SeqCst);
        if was != RUNNING {
            let _ = self.state.compare_exchange(was, 0, SeqCst, SeqCst);
        }
    }

    fn end(&self, state: i64, why: &str) {
        if let Ok(mut w) = self.why.lock() {
            *w = why.to_string();
        }
        self.state.store(state, SeqCst);
    }

    /// State, and how much is done in thousandths.
    pub fn look(&self) -> (i64, i64) {
        let (done, total) = (self.done.load(SeqCst), self.total.load(SeqCst));
        let part = if total == 0 { 0 } else { (done.min(total) as u128 * 1000 / total as u128) as i64 };
        (self.state.load(SeqCst), part)
    }

    pub fn why(&self) -> String {
        self.why.lock().map(|w| w.clone()).unwrap_or_default()
    }
}

/// Everything about bulk traffic with one PC.
pub struct Bulk {
    pub tx: mpsc::Sender<Vec<u8>>,
    pub sending: Side,
    pub receiving: Side,
    pub inbox: Mutex<Option<Inbox>>,
    /// Paths of what arrived last, for the clipboard.
    pub landed: Mutex<Option<String>>,
}

fn msg(tag: u8, parts: &[&[u8]]) -> Vec<u8> {
    let mut m = vec![tag];
    for p in parts {
        m.extend_from_slice(p);
    }
    m
}

impl Bulk {
    pub fn new(tx: mpsc::Sender<Vec<u8>>) -> Bulk {
        Bulk { tx, sending: Side::default(), receiving: Side::default(), inbox: Mutex::new(None), landed: Mutex::new(None) }
    }

    fn say(&self, m: Vec<u8>) -> io::Result<()> {
        self.tx.blocking_send(m).map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "the connection ended"))
    }

    pub fn cancel(&self) {
        self.sending.stop.store(true, SeqCst);
        self.receiving.stop.store(true, SeqCst);
    }
}

// ---- sending ---------------------------------------------------------------

/// Sends a copied item, such as a picture, in parts.
pub async fn send_copy(tx: &mpsc::Sender<Vec<u8>>, data: &[u8]) -> bool {
    if data.is_empty() || data.len() > MAX_COPY {
        return false;
    }
    let last = (data.len() - 1) / CHUNK;
    for (i, part) in data.chunks(CHUNK).enumerate() {
        if tx.send(msg(if i == last { b'C' } else { b'c' }, &[part])).await.is_err() {
            return false;
        }
    }
    true
}

enum Entry {
    Folder(String),
    File(PathBuf, String, u64),
}

/// Lists a file or folder with everything in it. Links are left out: they
/// could lead anywhere, even back to where we came from.
fn list(at: &Path, name: String, depth: usize, out: &mut Vec<Entry>) -> io::Result<()> {
    let info = fs::symlink_metadata(at)?;
    if info.file_type().is_symlink() {
        return Ok(());
    }
    if info.is_file() {
        out.push(Entry::File(at.to_path_buf(), name, info.len()));
        return Ok(());
    }
    if !info.is_dir() || depth > MAX_DEPTH {
        return Ok(());
    }
    out.push(Entry::Folder(name.clone()));
    for e in fs::read_dir(at)? {
        let e = e?;
        let Ok(child) = e.file_name().into_string() else { continue };
        list(&e.path(), format!("{name}/{child}"), depth + 1, out)?;
    }
    Ok(())
}

/// Starts sending in the background. False when something is already on its way.
pub fn send_files(bulk: &Arc<Bulk>, paths: Vec<PathBuf>, who: Person) -> bool {
    if paths.is_empty() || !bulk.sending.start() {
        return false;
    }
    let bulk = bulk.clone();
    std::thread::spawn(move || {
        let r = who.become_them().and_then(|_| send_all(&bulk, &paths));
        if let Err(e) = r {
            let why = plain_words(&e);
            let _ = bulk.say(msg(b'Y', &[why.as_bytes()]));
            // The other PC may already have said what went wrong there.
            if bulk.sending.state.load(SeqCst) == RUNNING {
                bulk.sending.end(FAILED, &why);
            }
        }
    });
    true
}

fn send_all(bulk: &Bulk, paths: &[PathBuf]) -> io::Result<()> {
    let mut all = Vec::new();
    for p in paths {
        let Some(name) = p.file_name().and_then(|n| n.to_str()) else {
            return Err(io::Error::other("A whole drive cannot be sent."));
        };
        list(p, name.to_string(), 0, &mut all)?;
    }
    let total: u64 = all.iter().map(|e| if let Entry::File(_, _, n) = e { *n } else { 0 }).sum();
    let count = all.iter().filter(|e| matches!(e, Entry::File(..))).count() as u32;
    bulk.sending.total.store(total, SeqCst);
    bulk.say(msg(b'B', &[&total.to_le_bytes(), &count.to_le_bytes()]))?;
    let stopped = || bulk.sending.stop.load(SeqCst) || bulk.sending.state.load(SeqCst) != RUNNING;
    let mut buf = vec![0u8; CHUNK];
    for e in all {
        if stopped() {
            return Err(io::ErrorKind::Interrupted.into());
        }
        match e {
            Entry::Folder(name) => bulk.say(msg(b'D', &[name.as_bytes()]))?,
            Entry::File(path, name, size) => {
                let mut f = File::open(&path)?;
                let when = f.metadata()?.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map_or(0, |d| d.as_secs());
                bulk.say(msg(b'N', &[&size.to_le_bytes(), &when.to_le_bytes(), name.as_bytes()]))?;
                let mut left = size;
                while left > 0 {
                    if stopped() {
                        return Err(io::ErrorKind::Interrupted.into());
                    }
                    let want = (left as usize).min(CHUNK);
                    let n = f.read(&mut buf[..want])?;
                    if n == 0 {
                        return Err(io::Error::other(format!("{name} changed while it was being sent.")));
                    }
                    bulk.say(msg(b'W', &[&buf[..n]]))?;
                    left -= n as u64;
                    bulk.sending.done.fetch_add(n as u64, SeqCst);
                }
            }
        }
    }
    bulk.say(msg(b'Z', &[]))
}

fn plain_words(e: &io::Error) -> String {
    match (e.kind(), e.raw_os_error()) {
        (io::ErrorKind::Interrupted, _) => "Cancelled.".into(),
        (io::ErrorKind::PermissionDenied, _) => "Windows does not allow access to one of the files.".into(),
        (io::ErrorKind::NotFound, _) => "A file is no longer there.".into(),
        (_, Some(39) | Some(112)) => "The disk is full.".into(),
        (_, Some(32) | Some(33)) => "A file is in use by another program.".into(),
        _ => e.to_string(),
    }
}

// ---- receiving -------------------------------------------------------------

/// Turns a path from the other PC into names that are safe to create here.
fn safe_path(raw: &[u8]) -> Option<Vec<String>> {
    let text = std::str::from_utf8(raw).ok()?;
    let names: Vec<String> = text.split('/').map(str::to_string).collect();
    (names.len() <= MAX_DEPTH + 2 && names.iter().all(|n| safe_name(n))).then_some(names)
}

fn safe_name(n: &str) -> bool {
    if n.is_empty() || n.encode_utf16().count() > 240 || n.ends_with('.') || n.ends_with(' ') || n.ends_with(PART) {
        return false;
    }
    if n.chars().any(|c| (c as u32) < 32 || "<>:\"/\\|?*".contains(c)) {
        return false;
    }
    let stem = n.split('.').next().unwrap_or("").trim_end().to_ascii_uppercase();
    let numbered = |p: &str| stem.strip_prefix(p).is_some_and(|d| d.chars().count() == 1 && d.chars().all(|c| "0123456789\u{b9}\u{b2}\u{b3}".contains(c)));
    !(["CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"].contains(&stem.as_str()) || numbered("COM") || numbered("LPT"))
}

/// `photo.jpg`, or `photo (2).jpg` when that is taken.
fn free_name(dir: &Path, name: &str) -> String {
    let (stem, ext) = match name.rfind('.') {
        Some(i) if i > 0 => name.split_at(i),
        _ => (name, ""),
    };
    let taken = |n: &str| fs::symlink_metadata(dir.join(n)).is_ok();
    if !taken(name) {
        return name.to_string();
    }
    (2..).map(|i| format!("{stem} ({i}){ext}")).find(|n| !taken(n)).unwrap_or_default()
}

struct Open {
    file: File,
    part: PathBuf,
    real: PathBuf,
    left: u64,
    when: u64,
}

struct Delivery {
    inbox: Inbox,
    /// Top names as sent, and as they are called here.
    tops: HashMap<String, String>,
    order: Vec<PathBuf>,
    open: Option<Open>,
}

impl Delivery {
    fn place(&mut self, raw: &[u8]) -> io::Result<PathBuf> {
        let names = safe_path(raw).ok_or_else(|| io::Error::other("A file has a name that Windows does not allow."))?;
        let top = match self.tops.get(&names[0]) {
            Some(t) => t.clone(),
            None => {
                let t = free_name(&self.inbox.dir, &names[0]);
                self.tops.insert(names[0].clone(), t.clone());
                self.order.push(self.inbox.dir.join(&t));
                t
            }
        };
        let mut p = self.inbox.dir.join(top);
        p.extend(&names[1..]);
        Ok(p)
    }

    fn close_file(&mut self) -> io::Result<()> {
        if let Some(o) = self.open.take() {
            if o.left > 0 {
                let _ = fs::remove_file(&o.part);
                return Err(io::Error::other("A file arrived incomplete."));
            }
            if o.when > 0 {
                let _ = o.file.set_modified(SystemTime::UNIX_EPOCH + Duration::from_secs(o.when));
            }
            drop(o.file);
            fs::rename(&o.part, &o.real)?;
        }
        Ok(())
    }

    fn take(&mut self, m: &[u8], side: &Side) -> io::Result<()> {
        let bad = || io::Error::other("The other PC sent something unexpected.");
        match m[0] {
            b'D' => {
                self.close_file()?;
                let p = self.place(&m[1..])?;
                fs::create_dir_all(p)
            }
            b'N' => {
                self.close_file()?;
                let head: &[u8; 16] = m.get(1..17).and_then(|h| h.try_into().ok()).ok_or_else(bad)?;
                let left = u64::from_le_bytes(head[..8].try_into().map_err(|_| bad())?);
                let when = u64::from_le_bytes(head[8..].try_into().map_err(|_| bad())?).min(1 << 40);
                let real = self.place(&m[17..])?;
                if let Some(up) = real.parent() {
                    fs::create_dir_all(up)?;
                }
                let mut part = real.clone().into_os_string();
                part.push(PART);
                let part = PathBuf::from(part);
                let file = OpenOptions::new().write(true).create_new(true).open(&part)?;
                self.open = Some(Open { file, part, real, left, when });
                Ok(())
            }
            b'W' => {
                let o = self.open.as_mut().ok_or_else(bad)?;
                let body = &m[1..];
                if body.len() as u64 > o.left {
                    return Err(bad());
                }
                o.file.write_all(body)?;
                o.left -= body.len() as u64;
                side.done.fetch_add(body.len() as u64, SeqCst);
                Ok(())
            }
            b'Z' => self.close_file(),
            _ => Err(bad()),
        }
    }

    fn drop_part(&mut self) {
        if let Some(o) = self.open.take() {
            drop(o.file);
            let _ = fs::remove_file(o.part);
        }
    }
}

fn begin(bulk: &Bulk, m: &[u8]) -> io::Result<Delivery> {
    let total = m.get(1..9).and_then(|b| b.try_into().ok()).map_or(0, u64::from_le_bytes);
    let mut slot = bulk.inbox.lock().map_err(|_| io::Error::other("closed"))?;
    let Some(i) = slot.as_ref() else {
        return Err(io::Error::other("The other PC does not take files right now."));
    };
    let inbox = Inbox { dir: i.dir.clone(), who: i.who.clone(), once: i.once };
    if i.once {
        *slot = None;
    }
    drop(slot);
    bulk.receiving.start();
    bulk.receiving.total.store(total, SeqCst);
    // This thread now has only that person's rights.
    inbox.who.become_them()?;
    fs::create_dir_all(&inbox.dir)?;
    Ok(Delivery { inbox, tops: HashMap::new(), order: Vec::new(), open: None })
}

/// Writes one delivery to disk, on a thread of its own.
fn receive(bulk: Arc<Bulk>, first: Vec<u8>, rest: plain::Receiver<Vec<u8>>) {
    let mut d = match begin(&bulk, &first) {
        Ok(d) => d,
        Err(e) => {
            if bulk.receiving.state.load(SeqCst) == RUNNING {
                bulk.receiving.end(FAILED, &plain_words(&e));
            }
            let _ = bulk.say(msg(b'X', &[plain_words(&e).as_bytes()]));
            return;
        }
    };
    let why = loop {
        let Ok(m) = rest.recv() else { break "The connection ended.".to_string() };
        if m[0] == b'Y' {
            break String::from_utf8_lossy(&m[1..]).chars().take(200).collect();
        }
        let r = if bulk.receiving.stop.load(SeqCst) { Err(io::ErrorKind::Interrupted.into()) } else { d.take(&m, &bulk.receiving) };
        if let Err(e) = r {
            let why = plain_words(&e);
            let _ = bulk.say(msg(b'X', &[why.as_bytes()]));
            break why;
        }
        if m[0] == b'Z' {
            let paths: Vec<String> = d.order.iter().filter_map(|p| p.to_str().map(str::to_string)).collect();
            if let Ok(mut l) = bulk.landed.lock() {
                *l = Some(paths.join("\n"));
            }
            bulk.receiving.end(DONE, "");
            let _ = bulk.say(msg(b'K', &[]));
            return;
        }
    };
    d.drop_part();
    bulk.receiving.end(FAILED, &why);
}

/// Sorts what arrives on the bulk channel. Ends when the connection does.
pub async fn sort_loop(bulk: Arc<Bulk>, mut rx: mpsc::Receiver<Vec<u8>>, copies: mpsc::Sender<Vec<u8>>) {
    let mut copy: Vec<u8> = Vec::new();
    let mut disk: Option<plain::SyncSender<Vec<u8>>> = None;
    while let Some(m) = rx.recv().await {
        match m[0] {
            b'c' | b'C' => {
                copy.extend_from_slice(&m[1..]);
                if copy.len() > MAX_COPY {
                    return;
                }
                if m[0] == b'C' && !copy.is_empty() {
                    // Only the newest copy matters.
                    let _ = copies.try_send(std::mem::take(&mut copy));
                }
            }
            b'B' => {
                let (tx, rest) = plain::sync_channel(8);
                let b = bulk.clone();
                std::thread::spawn(move || receive(b, m, rest));
                disk = Some(tx);
            }
            b'K' => {
                if bulk.sending.state.load(SeqCst) == RUNNING {
                    bulk.sending.end(DONE, "");
                }
            }
            b'X' => {
                if bulk.sending.state.load(SeqCst) == RUNNING {
                    let why: String = String::from_utf8_lossy(&m[1..]).chars().take(200).collect();
                    bulk.sending.end(FAILED, &why);
                }
            }
            _ => {
                let last = matches!(m[0], b'Z' | b'Y');
                if let Some(tx) = disk.clone() {
                    // Waits for the disk without holding up the network threads.
                    let gone = tokio::task::spawn_blocking(move || tx.send(m).is_err()).await.unwrap_or(true);
                    if gone || last {
                        disk = None;
                    }
                }
            }
        }
    }
    if bulk.sending.state.load(SeqCst) == RUNNING {
        bulk.sending.end(FAILED, "The connection ended.");
    }
}

const _: () = assert!(CHUNK + 32 < MAX_BULK);

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names_that_could_escape_or_harm_are_refused() {
        for bad in ["", ".", "..", "a/../b", "../a", "/a", "a//b", "C:/x", "C:", "a\\b", "a:stream", "x\0y", "x\ny", "trail.", "trail ", "con", "NUL.txt", "com1.log", "Lpt9", "COM\u{b9}", "what?", "a*"] {
            assert!(safe_path(bad.as_bytes()).is_none(), "{bad:?} must be refused");
        }
        assert!(safe_path(b"\xff\xfe").is_none());
        for good in ["a.txt", "Photos 2026/Été/ছবি.jpg", ".gitignore", "console.log", "com10", "a.b.c", "~$x"] {
            assert!(safe_path(good.as_bytes()).is_some(), "{good:?} is fine");
        }
    }

    #[test]
    fn a_taken_name_gets_a_number() {
        let d = std::env::temp_dir().join(format!("rd-names-{}", std::process::id()));
        fs::create_dir_all(&d).unwrap();
        fs::write(d.join("a.txt"), "1").unwrap();
        fs::write(d.join("a (2).txt"), "2").unwrap();
        fs::write(d.join(".env"), "3").unwrap();
        assert_eq!(free_name(&d, "a.txt"), "a (3).txt");
        assert_eq!(free_name(&d, ".env"), ".env (2)");
        assert_eq!(free_name(&d, "b.txt"), "b.txt");
        fs::remove_dir_all(&d).unwrap();
    }
}
