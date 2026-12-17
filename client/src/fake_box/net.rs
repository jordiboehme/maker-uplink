//! The network side of the fake box: the listener, the intro, the Noise
//! responder and one thread per connection.
//!
//! All box state, the write halves of the connections and the test records sit
//! behind one mutex ([`Inner`]). Messages are written while that lock is held,
//! so every connection gets the box's messages in the order the box made them.

use std::collections::HashMap;
use std::io::{self, Read, Write};
use std::net::{Shutdown, TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use serde_json::Value;
use snow::StatelessTransportState;
use zeroize::Zeroizing;

use crate::conn::{MAX_PLAINTEXT, NOISE_PARAMS};
use crate::wire::{AppIntro, BoxIntro, IntroStatus, MAX_DATA, Plain, read_frame, write_frame};

use super::machine::{ChunkData, ConnId, Machine, Out};

const PROLOGUE: &[u8] = b"maker-uplink/1";
const MAX_MESSAGE: usize = 65535;
/// A write to an app that does not go through in this time ends that
/// connection.
const WRITE_TIMEOUT: Duration = Duration::from_secs(5);

/// The write half of a connection after the handshake.
struct Link {
    stream: TcpStream,
    noise: Arc<StatelessTransportState>,
    nonce: u64,
    buf: Vec<u8>,
}

impl Link {
    fn send(&mut self, msg: &Value) -> io::Result<()> {
        let plain = Plain::Json(msg.clone()).encode();
        let n = self
            .noise
            .write_message(self.nonce, &plain, &mut self.buf)
            .map_err(|e| io::Error::other(e.to_string()))?;
        self.nonce += 1;
        write_frame(&mut self.stream, &self.buf[..n])
    }
}

/// Test hooks and records that live with the network side.
#[derive(Default)]
pub(crate) struct Hooks {
    /// Every JSON request as it arrived, before any chunk data.
    pub(crate) requests: Vec<Value>,
    /// The sizes of the data frames of the last chunk.
    pub(crate) last_chunk_frames: Vec<usize>,
    /// Hold back the answer to the next request until the one after it.
    pub(crate) hold_next_answer: bool,
    /// An answer is held back now.
    pub(crate) answer_held: bool,
    /// Close the connection after this many data frames of the next chunk
    /// that has more.
    pub(crate) drop_after_data_frames: Option<usize>,
    /// Wait this long before reading each data frame, like a slow link.
    pub(crate) data_frame_delay: Duration,
}

pub(crate) struct Inner {
    pub(crate) machine: Machine,
    pub(crate) hooks: Hooks,
    links: HashMap<ConnId, Link>,
    /// Every accepted socket, for shutdown.
    sockets: HashMap<ConnId, TcpStream>,
}

impl Inner {
    /// Deliver the machine's messages. A failed write ends only that
    /// connection.
    pub(crate) fn deliver(&mut self, outs: Vec<Out>) {
        for out in outs {
            match out {
                Out::To(id, msg) => {
                    let failed = self
                        .links
                        .get_mut(&id)
                        .is_some_and(|l| l.send(&msg).is_err());
                    if failed {
                        self.close(id);
                    }
                }
                Out::Close(id) => self.close(id),
            }
        }
    }

    fn close(&mut self, id: ConnId) {
        self.links.remove(&id);
        if let Some(s) = self.sockets.get(&id) {
            let _ = s.shutdown(Shutdown::Both);
        }
        self.machine.closed(id);
    }

    /// Shut down every socket (the box loses its network).
    pub(crate) fn drop_all(&mut self) {
        for s in self.sockets.values() {
            let _ = s.shutdown(Shutdown::Both);
        }
        self.links.clear();
        for id in self.machine.conn_ids() {
            self.machine.closed(id);
        }
    }
}

pub(crate) struct Shared {
    inner: Mutex<Inner>,
    /// Notified after every change of `inner`.
    changed: Condvar,
    stopping: AtomicBool,
    next_id: AtomicU64,
    threads: Mutex<Vec<JoinHandle<()>>>,
    idle_close: Duration,
    handshake_start: Duration,
    slot_bytes: usize,
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    // A panic in a connection thread does not make the box state unusable.
    m.lock().unwrap_or_else(|e| e.into_inner())
}

impl Shared {
    pub(crate) fn new(
        machine: Machine,
        idle_close: Duration,
        handshake_start: Duration,
        slot_bytes: usize,
    ) -> Self {
        Self {
            inner: Mutex::new(Inner {
                machine,
                hooks: Hooks::default(),
                links: HashMap::new(),
                sockets: HashMap::new(),
            }),
            changed: Condvar::new(),
            stopping: AtomicBool::new(false),
            next_id: AtomicU64::new(1),
            threads: Mutex::new(Vec::new()),
            idle_close,
            handshake_start,
            slot_bytes,
        }
    }

    /// Run `f` on the box under the lock, then wake the waiters.
    pub(crate) fn with<R>(&self, f: impl FnOnce(&mut Inner) -> R) -> R {
        let r = f(&mut lock(&self.inner));
        self.changed.notify_all();
        r
    }

    /// Wait until `cond` holds, at most `timeout`.
    pub(crate) fn wait_until(&self, timeout: Duration, cond: impl Fn(&Inner) -> bool) -> bool {
        let deadline = Instant::now() + timeout;
        let mut guard = lock(&self.inner);
        loop {
            if cond(&guard) {
                return true;
            }
            let left = deadline.saturating_duration_since(Instant::now());
            if left.is_zero() {
                return false;
            }
            guard = self
                .changed
                .wait_timeout(guard, left)
                .unwrap_or_else(|e| e.into_inner())
                .0;
        }
    }

    pub(crate) fn set_stopping(&self) {
        self.stopping.store(true, Ordering::SeqCst);
    }

    /// Join every connection thread. Call after the listener ended and every
    /// socket was shut down.
    pub(crate) fn join_connections(&self) {
        let handles = std::mem::take(&mut *lock(&self.threads));
        for h in handles {
            let _ = h.join();
        }
    }
}

/// The listener thread: accept until the box stops.
pub(crate) fn listen(shared: Arc<Shared>, listener: TcpListener) {
    for stream in listener.incoming() {
        if shared.stopping.load(Ordering::SeqCst) {
            return;
        }
        let Ok(stream) = stream else { continue };
        let id = shared.next_id.fetch_add(1, Ordering::SeqCst);
        let Ok(clone) = stream.try_clone() else {
            continue;
        };
        shared.with(|inner| inner.sockets.insert(id, clone));
        let s = shared.clone();
        let handle = thread::Builder::new()
            .name(format!("fake-box-conn-{id}"))
            .spawn(move || serve(&s, id, stream));
        let mut threads = lock(&shared.threads);
        threads.retain(|h| !h.is_finished());
        match handle {
            Ok(h) => threads.push(h),
            Err(_) => shared.with(|inner| inner.close(id)),
        }
    }
}

/// Removes the connection from the box when its thread ends.
struct Guard<'a> {
    shared: &'a Shared,
    id: ConnId,
}

impl Drop for Guard<'_> {
    fn drop(&mut self) {
        self.shared.with(|inner| {
            inner.close(self.id);
            inner.sockets.remove(&self.id);
        });
    }
}

fn serve(shared: &Shared, id: ConnId, mut stream: TcpStream) {
    let _guard = Guard { shared, id };
    // The box closes a connection after this long without a frame.
    if stream.set_read_timeout(Some(shared.idle_close)).is_err()
        || stream.set_write_timeout(Some(WRITE_TIMEOUT)).is_err()
        || stream.set_nodelay(true).is_err()
    {
        return;
    }

    // Intro.
    let Some(app_bytes) = read_app_intro(&mut stream) else {
        return;
    };
    let Ok(app) = AppIntro::decode(&app_bytes) else {
        return;
    };
    let admitted = shared.with(|inner| inner.machine.admit(id, &app, Instant::now()));
    let status = match &admitted {
        Ok(_) => IntroStatus::Ok,
        Err(s) => *s,
    };
    let box_bytes = BoxIntro {
        status,
        version: if status == IntroStatus::Ok { 1 } else { 0 },
        versions: vec![1],
    }
    .encode();
    if stream.write_all(&box_bytes).is_err() {
        return;
    }
    let Ok(psk) = admitted else { return };

    // Noise, the box is the responder.
    let mut prologue = PROLOGUE.to_vec();
    prologue.extend_from_slice(&app_bytes);
    prologue.extend_from_slice(&box_bytes);
    let Ok(params) = NOISE_PARAMS.parse() else {
        return;
    };
    let Ok(mut hs) = snow::Builder::new(params)
        .psk(0, &psk)
        .and_then(|b| b.prologue(&prologue))
        .and_then(|b| b.build_responder())
    else {
        return;
    };
    drop(psk);
    let mut buf = Zeroizing::new(vec![0u8; MAX_MESSAGE]);
    // The whole first handshake message must come soon after the intro. A
    // connection in the handshake holds one of the 4 places. The fake times
    // each read, so an app that drips the message byte by byte can take
    // longer; the real box counts from the intro.
    if stream
        .set_read_timeout(Some(shared.handshake_start.min(shared.idle_close)))
        .is_err()
    {
        return;
    }
    let Ok(msg1) = read_frame(&mut stream) else {
        return;
    };
    if stream.set_read_timeout(Some(shared.idle_close)).is_err() {
        return;
    }
    // A wrong PSK fails here: close.
    if hs.read_message(&msg1, &mut buf).is_err() {
        return;
    }
    let Ok(n) = hs.write_message(&[], &mut buf) else {
        return;
    };
    if write_frame(&mut stream, &buf[..n]).is_err() {
        return;
    }
    let Ok(hh) = <[u8; 32]>::try_from(hs.get_handshake_hash()) else {
        return;
    };
    let Ok(noise) = hs.into_stateless_transport_mode() else {
        return;
    };
    let noise = Arc::new(noise);
    let Ok(write_half) = stream.try_clone() else {
        return;
    };
    shared.with(|inner| {
        let hello = inner.machine.connected(id, hh);
        inner.links.insert(
            id,
            Link {
                stream: write_half,
                noise: noise.clone(),
                nonce: 0,
                buf: vec![0u8; MAX_MESSAGE],
            },
        );
        // hello is the first message: nothing else can be sent before it.
        inner.deliver(vec![Out::To(id, hello)]);
    });

    let mut reader = Reader {
        stream,
        noise: &noise,
        nonce: 0,
        buf,
    };
    let mut held: Option<Value> = None;
    loop {
        let Some(Plain::Json(msg)) = reader.next() else {
            // Data outside a chunk, garbage, a dead socket or the idle time.
            return;
        };
        shared.with(|inner| inner.hooks.requests.push(msg.clone()));
        let data = if msg.get("type").and_then(Value::as_str) == Some("chunk") {
            match msg.get("packed_size").and_then(Value::as_u64) {
                Some(packed) => match read_chunk_data(shared, &mut reader, packed) {
                    Some(d) => Some(d),
                    None => return,
                },
                None => None,
            }
        } else {
            None
        };
        shared.with(|inner| {
            let outs = inner.machine.handle(id, &msg, data, Instant::now());
            if std::mem::take(&mut inner.hooks.hold_next_answer) {
                let req = msg.get("req").cloned();
                let (answer, rest): (Vec<Out>, Vec<Out>) = outs.into_iter().partition(
                    |o| matches!(o, Out::To(c, v) if *c == id && v.get("req") == req.as_ref() && req.is_some()),
                );
                held = answer.into_iter().next().and_then(|o| match o {
                    Out::To(_, v) => Some(v),
                    Out::Close(_) => None,
                });
                inner.hooks.answer_held = held.is_some();
                inner.deliver(rest);
            } else {
                inner.deliver(outs);
                if let Some(h) = held.take() {
                    inner.hooks.answer_held = false;
                    inner.deliver(vec![Out::To(id, h)]);
                }
            }
        });
    }
}

struct Reader<'a> {
    stream: TcpStream,
    noise: &'a StatelessTransportState,
    nonce: u64,
    buf: Zeroizing<Vec<u8>>,
}

impl Reader<'_> {
    /// The next transport message. `None` ends the connection.
    fn next(&mut self) -> Option<Plain> {
        let frame = read_frame(&mut self.stream).ok()?;
        let n = self
            .noise
            .read_message(self.nonce, &frame, &mut self.buf)
            .ok()?;
        self.nonce += 1;
        if n > MAX_PLAINTEXT {
            return None;
        }
        Plain::decode(&self.buf[..n]).ok()
    }
}

/// Read the data frames of a chunk. `None` ends the connection: a frame that is
/// not data, a dead socket, or the drop hook.
fn read_chunk_data(shared: &Shared, reader: &mut Reader<'_>, packed: u64) -> Option<ChunkData> {
    let frames = packed.div_ceil(MAX_DATA as u64);
    let keep = packed <= shared.slot_bytes as u64;
    let (drop_after, delay) = shared.with(|inner| {
        let drop_after = match inner.hooks.drop_after_data_frames {
            Some(n) if (n as u64) < frames => inner.hooks.drop_after_data_frames.take(),
            _ => None,
        };
        (drop_after, inner.hooks.data_frame_delay)
    });
    let mut data = Vec::new();
    let mut sizes = Vec::new();
    // Every frame is full except the last, which holds the rest. So no frame
    // is empty.
    let mut layout_ok = true;
    for i in 0..frames {
        if drop_after == Some(i as usize) {
            return None;
        }
        if !delay.is_zero() {
            thread::sleep(delay);
        }
        // A JSON frame here ends the connection.
        let Some(Plain::Data(d)) = reader.next() else {
            return None;
        };
        let want = if i + 1 < frames {
            MAX_DATA as u64
        } else {
            packed - MAX_DATA as u64 * (frames - 1)
        };
        layout_ok &= d.len() as u64 == want;
        sizes.push(d.len());
        if keep && layout_ok {
            data.extend_from_slice(&d);
        }
    }
    shared.with(|inner| inner.hooks.last_chunk_frames = sizes);
    Some(if !layout_ok {
        ChunkData::BadFrames
    } else if keep {
        ChunkData::Bytes(data)
    } else {
        ChunkData::TooLarge
    })
}

/// Read the app intro: 5 bytes, then the versions and the key id.
fn read_app_intro(stream: &mut TcpStream) -> Option<Vec<u8>> {
    let mut head = [0u8; 5];
    stream.read_exact(&mut head).ok()?;
    let n = usize::from(head[4]);
    if &head[..4] != b"MKUP" || !(1..=8).contains(&n) {
        return None;
    }
    let mut bytes = head.to_vec();
    bytes.resize(5 + n + 16, 0);
    stream.read_exact(&mut bytes[5..]).ok()?;
    Some(bytes)
}
