//! The encrypted connection to a box.
//!
//! [`Connection::open`] sends the plaintext intro, runs the Noise handshake
//! `Noise_NNpsk0_25519_ChaChaPoly_SHA256` and reads the box's `hello`. Then a
//! reader thread owns the read half of the socket: it hands each answer to the
//! request that waits for its `req`, and every message without `req` to
//! [`Connection::pushes`]. Writes go through a mutex, so a chunk request and
//! its data frames are never split by another message.

use std::collections::HashMap;
use std::fmt;
use std::io::{self, ErrorKind, Read, Write};
use std::net::{Shutdown, SocketAddr, TcpStream};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use crossbeam_channel::{Receiver, RecvTimeoutError, Sender};
use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};
use snow::StatelessTransportState;
use zeroize::{Zeroize, Zeroizing};

use crate::chunks::Chunk;
use crate::error::ClientError;
use crate::messages::{BoxMsg, Hello, Request};
use crate::wire::{
    AppIntro, BoxIntro, IntroStatus, MAX_DATA, PAIRING_PSK, Plain, VERSIONS, read_frame,
    write_frame,
};

/// The Noise protocol name.
pub const NOISE_PARAMS: &str = "Noise_NNpsk0_25519_ChaChaPoly_SHA256";
/// The start of the Noise prologue; the intro bytes of both sides follow.
const PROLOGUE: &[u8] = b"maker-uplink/1";
/// Most plaintext bytes in one transport message: the kind byte and 65518 bytes.
pub const MAX_PLAINTEXT: usize = MAX_DATA + 1;
/// Longest Noise message.
const MAX_MESSAGE: usize = 65535;
/// With no request for this long, the connection sends `state`.
pub const KEEPALIVE: Duration = Duration::from_secs(10);
/// A socket that brings nothing for this long is dead.
pub const READ_TIMEOUT: Duration = Duration::from_secs(30);
/// A write that does not go through in this time fails.
const WRITE_TIMEOUT: Duration = Duration::from_secs(30);
/// The reader looks at the clock at least this often.
const READ_POLL: Duration = Duration::from_secs(1);

/// When the last chunk data frame went out completely. A box that reads a
/// long chunk sends nothing until it has all of it, and the keepalive cannot
/// ping while the chunk is written. So the reader counts its silence from the
/// later of the last frame it got and this time. Keepalive pings and other
/// JSON requests do not count: a write of a few bytes goes into the socket
/// buffer even when the box is gone.
/// The socket send buffer, in bytes. It bounds how much written data can
/// still be on its way to the box when a write ends.
const SEND_BUFFER: usize = 64 * 1024;

struct WriteClock {
    start: Instant,
    /// Nanoseconds after `start`; 0 means never.
    last_data: AtomicU64,
}

impl WriteClock {
    fn new() -> Self {
        Self {
            start: Instant::now(),
            last_data: AtomicU64::new(0),
        }
    }

    fn data_written(&self) {
        let nanos = u64::try_from(self.start.elapsed().as_nanos()).unwrap_or(u64::MAX);
        self.last_data.store(nanos.max(1), Ordering::SeqCst);
    }

    fn last_data(&self) -> Option<Instant> {
        match self.last_data.load(Ordering::SeqCst) {
            0 => None,
            n => Some(self.start + Duration::from_nanos(n)),
        }
    }
}

/// How often the connection pings and when it gives up. The defaults are the
/// protocol's: 10 s and 30 s. Shorter values are for tests.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Timing {
    /// Send `state` when no request was sent for this long.
    pub keepalive: Duration,
    /// Treat the connection as dead after this long without a frame.
    pub read_timeout: Duration,
}

impl Default for Timing {
    fn default() -> Self {
        Self {
            keepalive: KEEPALIVE,
            read_timeout: READ_TIMEOUT,
        }
    }
}

/// The key an app got from a box when it paired. Keep it secret.
///
/// In JSON `key_id` is hex and `key` is base64. `Debug` never shows the key,
/// and the key is wiped when the value is dropped.
#[derive(Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct PairedKey {
    pub box_id: String,
    #[serde(with = "hex16")]
    pub key_id: [u8; 16],
    #[serde(with = "b64_key")]
    pub key: [u8; 32],
}

impl Drop for PairedKey {
    fn drop(&mut self) {
        self.key.zeroize();
    }
}

impl fmt::Debug for PairedKey {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("PairedKey")
            .field("box_id", &self.box_id)
            .field("key_id", &hex(&self.key_id))
            .field("key", &"<secret>")
            .finish()
    }
}

/// How to open a connection: as a pairing connection, or with a paired key.
#[derive(Debug, Clone)]
pub enum Credentials {
    Pairing,
    Key(PairedKey),
}

type Answer = Result<BoxMsg, ClientError>;

/// The requests that wait for an answer.
#[derive(Default)]
struct Pending {
    waiters: HashMap<u32, Sender<Answer>>,
    /// The reader has ended. No answer comes any more.
    dead: bool,
}

/// The write half. Only one thread writes at a time.
struct Writer {
    stream: TcpStream,
    noise: Arc<StatelessTransportState>,
    nonce: u64,
    next_req: u32,
    /// A write failed or was cut short. Nothing more is sent.
    broken: bool,
    buf: Vec<u8>,
    /// When the last request went out.
    last_sent: Instant,
    clock: Arc<WriteClock>,
}

impl Writer {
    fn send(&mut self, plaintext: &[u8]) -> io::Result<()> {
        if plaintext.len() > MAX_PLAINTEXT {
            return Err(io::Error::new(
                ErrorKind::InvalidInput,
                "The message is too large.",
            ));
        }
        let n = self
            .noise
            .write_message(self.nonce, plaintext, &mut self.buf)
            .map_err(|e| io::Error::other(e.to_string()))?;
        self.nonce += 1;
        self.last_sent = Instant::now();
        write_frame(&mut self.stream, &self.buf[..n])
    }

    /// Send `state` as a keepalive. Nobody waits for the answer; the reader
    /// drops it. Gives false when nothing can be sent any more.
    fn ping(&mut self) -> bool {
        if self.broken {
            return false;
        }
        let req = self.next_req;
        let Some(next) = req.checked_add(1) else {
            return false;
        };
        self.next_req = next;
        let mut obj = request_object(&Request::State);
        obj.insert("req".into(), req.into());
        if self
            .send(&Plain::Json(Value::Object(obj)).encode())
            .is_err()
        {
            self.broken = true;
            let _ = self.stream.shutdown(Shutdown::Both);
            return false;
        }
        true
    }
}

/// An open, encrypted connection to a box.
pub struct Connection {
    stream: TcpStream,
    writer: Arc<Mutex<Writer>>,
    pending: Arc<Mutex<Pending>>,
    pushes: Receiver<BoxMsg>,
    reader: Option<JoinHandle<()>>,
    keepalive: Option<JoinHandle<()>>,
    /// Dropping it stops the keepalive thread.
    stop: Option<Sender<()>>,
    handshake_hash: [u8; 32],
}

impl fmt::Debug for Connection {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Connection")
            .field("peer", &self.stream.peer_addr().ok())
            .finish_non_exhaustive()
    }
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    // A panic in another thread does not make this state wrong.
    m.lock().unwrap_or_else(|e| e.into_inner())
}

fn remaining(deadline: Instant) -> Result<Duration, ClientError> {
    let left = deadline.saturating_duration_since(Instant::now());
    if left.is_zero() {
        Err(ClientError::Timeout)
    } else {
        Ok(left)
    }
}

fn is_timeout(e: &io::Error) -> bool {
    matches!(e.kind(), ErrorKind::WouldBlock | ErrorKind::TimedOut)
}

/// An error while reading before the handshake is done.
fn early_read_error(e: io::Error) -> ClientError {
    if is_timeout(&e) {
        ClientError::Timeout
    } else if e.kind() == ErrorKind::UnexpectedEof {
        ClientError::Disconnected
    } else {
        ClientError::Io(e.to_string())
    }
}

impl Connection {
    /// Connect, run the intro and the handshake, and read `hello`.
    ///
    /// `timeout` covers all of it. Fails with [`ClientError::Refused`] when the
    /// box refuses the intro, and with [`ClientError::Handshake`] when the key
    /// does not match.
    ///
    /// When no request was sent for 10 s the connection sends `state`, and it
    /// counts as dead after 30 s without a frame from the box. While a chunk is
    /// written, the 30 s count from the end of its last data frame that went
    /// out, when that is later.
    pub fn open(
        addr: SocketAddr,
        creds: &Credentials,
        timeout: Duration,
    ) -> Result<(Connection, Hello), ClientError> {
        Self::open_with(addr, creds, timeout, Timing::default())
    }

    /// [`Connection::open`] with other timings. For tests.
    #[doc(hidden)]
    pub fn open_with(
        addr: SocketAddr,
        creds: &Credentials,
        timeout: Duration,
        timing: Timing,
    ) -> Result<(Connection, Hello), ClientError> {
        let deadline = Instant::now() + timeout;
        let (key_id, psk) = match creds {
            Credentials::Pairing => ([0u8; 16], Zeroizing::new(PAIRING_PSK)),
            Credentials::Key(k) => {
                if k.key_id == [0; 16] {
                    return Err(ClientError::Protocol(
                        "The saved key has an empty key id. Pair again.".into(),
                    ));
                }
                (k.key_id, Zeroizing::new(k.key))
            }
        };

        let mut stream = TcpStream::connect_timeout(&addr, timeout).map_err(|e| {
            if is_timeout(&e) {
                ClientError::Timeout
            } else {
                ClientError::Io(e.to_string())
            }
        })?;
        stream.set_nodelay(true)?;
        // A small send buffer: when a write ends, the bytes are close to the
        // box. Then the time without a frame from the box counts from about
        // the moment the box got the data, even on a slow link.
        socket2::SockRef::from(&stream).set_send_buffer_size(SEND_BUFFER)?;
        let set_timeouts = |s: &TcpStream| -> Result<(), ClientError> {
            let left = remaining(deadline)?;
            s.set_read_timeout(Some(left))?;
            s.set_write_timeout(Some(left))?;
            Ok(())
        };

        // Intro.
        set_timeouts(&stream)?;
        let app_bytes = AppIntro {
            versions: VERSIONS.to_vec(),
            key_id,
        }
        .encode();
        stream.write_all(&app_bytes)?;
        let box_bytes = read_box_intro(&mut stream)?;
        let intro = BoxIntro::decode(&box_bytes)
            .map_err(|e| ClientError::Protocol(format!("The box intro is not valid. {e}")))?;
        if intro.status != IntroStatus::Ok {
            return Err(ClientError::Refused(intro.status));
        }
        if !VERSIONS.contains(&intro.version) {
            return Err(ClientError::Protocol(format!(
                "The box chose protocol version {}, which this app does not speak.",
                intro.version
            )));
        }

        // Noise handshake. A wrong PSK makes the box close the connection after
        // the first message, or makes the second message fail to decrypt.
        let mut prologue = PROLOGUE.to_vec();
        prologue.extend_from_slice(&app_bytes);
        prologue.extend_from_slice(&box_bytes);
        let params = NOISE_PARAMS.parse().map_err(|_| ClientError::Handshake)?;
        let mut hs = snow::Builder::new(params)
            .psk(0, &psk)
            .and_then(|b| b.prologue(&prologue))
            .and_then(|b| b.build_initiator())
            .map_err(|_| ClientError::Handshake)?;
        drop(psk);
        let mut buf = Zeroizing::new(vec![0u8; MAX_MESSAGE]);
        let n = hs
            .write_message(&[], &mut buf)
            .map_err(|_| ClientError::Handshake)?;
        set_timeouts(&stream)?;
        write_frame(&mut stream, &buf[..n]).map_err(|e| {
            if is_timeout(&e) {
                ClientError::Timeout
            } else {
                ClientError::Handshake
            }
        })?;
        let msg2 = read_frame(&mut stream).map_err(|e| {
            if is_timeout(&e) {
                ClientError::Timeout
            } else {
                ClientError::Handshake
            }
        })?;
        hs.read_message(&msg2, &mut buf)
            .map_err(|_| ClientError::Handshake)?;
        if !hs.is_handshake_finished() {
            return Err(ClientError::Handshake);
        }
        let handshake_hash: [u8; 32] = hs
            .get_handshake_hash()
            .try_into()
            .map_err(|_| ClientError::Handshake)?;
        let noise = Arc::new(
            hs.into_stateless_transport_mode()
                .map_err(|_| ClientError::Handshake)?,
        );

        // The first message is hello.
        set_timeouts(&stream)?;
        let frame = read_frame(&mut stream).map_err(early_read_error)?;
        let hello = match decrypt(&noise, 0, &frame, &mut buf)? {
            Plain::Json(v) => match BoxMsg::from_json(v) {
                Ok(BoxMsg::Hello(h)) => h,
                Ok(_) => {
                    return Err(ClientError::Protocol(
                        "The box did not start with hello.".into(),
                    ));
                }
                Err(e) => return Err(ClientError::Protocol(e.to_string())),
            },
            Plain::Data(_) => {
                return Err(ClientError::Protocol(
                    "The box did not start with hello.".into(),
                ));
            }
        };

        // The reader wakes up often enough to check the time itself.
        let poll = (timing.read_timeout / 4).clamp(Duration::from_millis(1), READ_POLL);
        stream.set_read_timeout(Some(poll))?;
        stream.set_write_timeout(Some(WRITE_TIMEOUT))?;
        let clock = Arc::new(WriteClock::new());
        let read_half = stream.try_clone()?;
        let write_half = stream.try_clone()?;
        let pending = Arc::new(Mutex::new(Pending::default()));
        let (push_tx, pushes) = crossbeam_channel::unbounded();
        let reader = {
            let noise = noise.clone();
            let pending = pending.clone();
            let clock = clock.clone();
            let read_timeout = timing.read_timeout;
            thread::Builder::new()
                .name("maker-uplink-reader".into())
                .spawn(move || {
                    read_loop(read_half, &noise, &pending, &push_tx, &clock, read_timeout)
                })?
        };
        let writer = Arc::new(Mutex::new(Writer {
            stream: write_half,
            noise,
            nonce: 0,
            next_req: 1,
            broken: false,
            buf: vec![0u8; MAX_MESSAGE],
            last_sent: Instant::now(),
            clock,
        }));
        let (stop, stopped) = crossbeam_channel::bounded::<()>(0);
        let keepalive = {
            let writer = writer.clone();
            let pending = pending.clone();
            thread::Builder::new()
                .name("maker-uplink-keepalive".into())
                .spawn(move || keepalive_loop(&writer, &pending, &stopped, timing.keepalive))?
        };
        let conn = Connection {
            stream,
            writer,
            pending,
            pushes,
            reader: Some(reader),
            keepalive: Some(keepalive),
            stop: Some(stop),
            handshake_hash,
        };
        Ok((conn, hello))
    }

    /// The Noise handshake hash of this connection (taken before the switch to
    /// transport mode). Pairing mixes it into the key.
    pub fn handshake_hash(&self) -> [u8; 32] {
        self.handshake_hash
    }

    /// Send a request and wait up to `timeout` for its answer. Gives the fields
    /// of an ok answer (without `type` and `req`), or [`ClientError::Box`].
    pub fn request(
        &self,
        req: Request,
        timeout: Duration,
    ) -> Result<Map<String, Value>, ClientError> {
        self.call(request_object(&req), &[], timeout)
    }

    /// Send a raw JSON object as a request. `req` is added. For tests and the
    /// fake box only.
    #[doc(hidden)]
    pub fn request_json(
        &self,
        obj: Map<String, Value>,
        timeout: Duration,
    ) -> Result<Map<String, Value>, ClientError> {
        self.call(obj, &[], timeout)
    }

    /// Send a raw JSON object as a request, followed by these data frames as
    /// they are. `req` is added. For tests of the box's frame rules only.
    #[doc(hidden)]
    pub fn request_with_frames(
        &self,
        obj: Map<String, Value>,
        frames: &[&[u8]],
        timeout: Duration,
    ) -> Result<Map<String, Value>, ClientError> {
        self.call(obj, frames, timeout)
    }

    /// Send one chunk: the `chunk` request, then its data frames. Waits until
    /// the box checked it. Gives `true` when the box already had it.
    pub fn send_chunk(
        &self,
        run_id: &str,
        chunk: &Chunk,
        timeout: Duration,
    ) -> Result<bool, ClientError> {
        // Raw deflate is never empty, so this is a chunk made by hand. The box
        // takes no empty data frame and no chunk without one.
        if chunk.packed.is_empty() {
            return Err(ClientError::Protocol("A chunk has no packed bytes.".into()));
        }
        let req = Request::Chunk {
            run_id: run_id.to_string(),
            index: chunk.index,
            size: (chunk.raw.end - chunk.raw.start) as u64,
            packed_size: chunk.packed.len() as u64,
            sha256: hex(&chunk.sha256),
        };
        // Every frame is full (65518 bytes) except the last.
        let frames: Vec<&[u8]> = chunk.packed.chunks(MAX_DATA).collect();
        let answer = self.call(request_object(&req), &frames, timeout)?;
        Ok(answer
            .get("duplicate")
            .and_then(Value::as_bool)
            .unwrap_or(false))
    }

    /// Box messages without `req`: state, want, event and the pairing pushes.
    /// It is disconnected when the connection ends.
    pub fn pushes(&self) -> &Receiver<BoxMsg> {
        &self.pushes
    }

    /// Close the connection and wait for the reader thread to end.
    pub fn close(self) {
        drop(self);
    }

    fn call(
        &self,
        mut obj: Map<String, Value>,
        frames: &[&[u8]],
        timeout: Duration,
    ) -> Result<Map<String, Value>, ClientError> {
        let (tx, rx) = crossbeam_channel::bounded(1);
        let req;
        {
            // The req is taken under the write lock, so the box sees the
            // numbers in order.
            let mut w = lock(&self.writer);
            if w.broken {
                return Err(ClientError::Disconnected);
            }
            req = w.next_req;
            obj.insert("req".into(), req.into());
            let plaintext = Plain::Json(Value::Object(obj)).encode();
            if plaintext.len() > MAX_PLAINTEXT {
                return Err(ClientError::Protocol(format!(
                    "The message has {} bytes. At most {MAX_PLAINTEXT} fit in one frame.",
                    plaintext.len()
                )));
            }
            w.next_req = req.checked_add(1).ok_or_else(|| {
                ClientError::Protocol("This connection has used up its request numbers.".into())
            })?;
            {
                let mut p = lock(&self.pending);
                if p.dead {
                    return Err(ClientError::Disconnected);
                }
                p.waiters.insert(req, tx);
            }
            let sent = w.send(&plaintext).and_then(|()| {
                frames.iter().try_for_each(|d| {
                    w.send(&data_plain(d))?;
                    w.clock.data_written();
                    Ok(())
                })
            });
            if sent.is_err() {
                // A cut frame breaks the stream: send nothing more.
                w.broken = true;
                let _ = self.stream.shutdown(Shutdown::Both);
                lock(&self.pending).waiters.remove(&req);
                return Err(ClientError::Disconnected);
            }
        }
        match rx.recv_timeout(timeout) {
            Ok(Ok(BoxMsg::Ok { extra, .. })) => Ok(extra),
            Ok(Ok(BoxMsg::Error {
                code,
                message,
                holder,
                away_s,
                ..
            })) => Err(ClientError::Box {
                code,
                message,
                holder,
                away_s,
            }),
            Ok(Ok(_)) => Err(ClientError::Protocol(
                "The answer is not ok or error.".into(),
            )),
            Ok(Err(e)) => Err(e),
            Err(RecvTimeoutError::Timeout) => {
                lock(&self.pending).waiters.remove(&req);
                Err(ClientError::Timeout)
            }
            Err(RecvTimeoutError::Disconnected) => Err(ClientError::Disconnected),
        }
    }
}

impl Drop for Connection {
    fn drop(&mut self) {
        drop(self.stop.take());
        let _ = self.stream.shutdown(Shutdown::Both);
        if let Some(keepalive) = self.keepalive.take() {
            let _ = keepalive.join();
        }
        if let Some(reader) = self.reader.take() {
            let _ = reader.join();
        }
    }
}

fn data_plain(d: &[u8]) -> Vec<u8> {
    Plain::Data(d.to_vec()).encode()
}

fn request_object(req: &Request) -> Map<String, Value> {
    match req.to_json(0) {
        Value::Object(mut o) => {
            o.remove("req");
            o
        }
        _ => unreachable!("a request is a JSON object"),
    }
}

/// Read the box intro: 7 bytes, then the version list.
fn read_box_intro(stream: &mut TcpStream) -> Result<Vec<u8>, ClientError> {
    let mut head = [0u8; 7];
    stream.read_exact(&mut head).map_err(early_read_error)?;
    let n = usize::from(head[6]);
    if n > 8 {
        return Err(ClientError::Protocol("The box intro is not valid.".into()));
    }
    let mut bytes = head.to_vec();
    bytes.resize(7 + n, 0);
    stream
        .read_exact(&mut bytes[7..])
        .map_err(early_read_error)?;
    Ok(bytes)
}

fn decrypt(
    noise: &StatelessTransportState,
    nonce: u64,
    frame: &[u8],
    buf: &mut [u8],
) -> Result<Plain, ClientError> {
    let n = noise.read_message(nonce, frame, buf).map_err(|_| {
        ClientError::Protocol("A message from the box could not be decrypted.".into())
    })?;
    if n > MAX_PLAINTEXT {
        return Err(ClientError::Protocol(
            "A message from the box is too large.".into(),
        ));
    }
    Plain::decode(&buf[..n]).map_err(|e| ClientError::Protocol(e.to_string()))
}

/// Reads whole frames from a socket with a short read timeout. A timeout in
/// the middle of a frame loses nothing: the bytes wait in `buf`.
struct FrameReader {
    stream: TcpStream,
    buf: Vec<u8>,
}

impl FrameReader {
    /// The next frame, `None` when the read timed out first, or an error when
    /// the socket failed or ended.
    fn next(&mut self) -> io::Result<Option<Vec<u8>>> {
        loop {
            if self.buf.len() >= 2 {
                let len = usize::from(u16::from_be_bytes([self.buf[0], self.buf[1]]));
                if self.buf.len() >= 2 + len {
                    let frame = self.buf[2..2 + len].to_vec();
                    self.buf.drain(..2 + len);
                    return Ok(Some(frame));
                }
            }
            let mut tmp = [0u8; 16 * 1024];
            match self.stream.read(&mut tmp) {
                Ok(0) => return Err(ErrorKind::UnexpectedEof.into()),
                Ok(n) => self.buf.extend_from_slice(&tmp[..n]),
                Err(e) if is_timeout(&e) => return Ok(None),
                Err(e) if e.kind() == ErrorKind::Interrupted => {}
                Err(e) => return Err(e),
            }
        }
    }
}

/// The reader thread. Ends on a dead socket (an error, the end of the
/// stream, or `read_timeout` without a frame from the box, counted from the
/// end of the last chunk data write when that is later) or on a message it
/// cannot read. Then every waiting request gets
/// [`ClientError::Disconnected`] and the pushes end.
fn read_loop(
    stream: TcpStream,
    noise: &StatelessTransportState,
    pending: &Mutex<Pending>,
    pushes: &Sender<BoxMsg>,
    clock: &WriteClock,
    read_timeout: Duration,
) {
    let mut buf = Zeroizing::new(vec![0u8; MAX_MESSAGE]);
    let mut reader = FrameReader {
        stream,
        buf: Vec::new(),
    };
    // Nonce 0 was the hello.
    let mut nonce = 1u64;
    let mut last_frame = Instant::now();
    loop {
        let frame = match reader.next() {
            Ok(Some(frame)) => frame,
            Ok(None) => {
                let alive = clock.last_data().map_or(last_frame, |t| t.max(last_frame));
                if alive.elapsed() >= read_timeout {
                    break;
                }
                continue;
            }
            Err(_) => break,
        };
        last_frame = Instant::now();
        let plain = decrypt(noise, nonce, &frame, &mut buf);
        nonce += 1;
        let value = match plain {
            Ok(Plain::Json(v)) => v,
            // The box never sends chunk data, and a frame that does not
            // decrypt or parse breaks the stream.
            Ok(Plain::Data(_)) | Err(_) => break,
        };
        let req = value
            .get("req")
            .and_then(Value::as_u64)
            .and_then(|r| u32::try_from(r).ok());
        match BoxMsg::from_json(value) {
            Ok(msg @ (BoxMsg::Ok { req, .. } | BoxMsg::Error { req, .. })) => {
                deliver(pending, req, Ok(msg));
            }
            Ok(msg) => {
                // Nobody listens: fine.
                let _ = pushes.send(msg);
            }
            // Without req it is a push this client does not know, from a
            // newer box: skip it.
            Err(e) => {
                if let Some(req) = req {
                    deliver(pending, req, Err(ClientError::Protocol(e.to_string())));
                }
            }
        }
    }
    let _ = reader.stream.shutdown(Shutdown::Both);
    let mut p = lock(pending);
    p.dead = true;
    // Dropping the senders wakes every waiter with Disconnected.
    p.waiters.clear();
}

/// The keepalive thread: sends `state` when no request went out for
/// `interval`. Ends when the connection closes or dies.
fn keepalive_loop(
    writer: &Mutex<Writer>,
    pending: &Mutex<Pending>,
    stopped: &Receiver<()>,
    interval: Duration,
) {
    loop {
        let wait = {
            let mut w = lock(writer);
            let idle = w.last_sent.elapsed();
            if idle >= interval {
                if lock(pending).dead || !w.ping() {
                    return;
                }
                interval
            } else {
                interval - idle
            }
        };
        match stopped.recv_timeout(wait) {
            Err(RecvTimeoutError::Timeout) => {}
            // Closed.
            _ => return,
        }
    }
}

fn deliver(pending: &Mutex<Pending>, req: u32, answer: Answer) {
    // A request that timed out is gone; its late answer is dropped.
    if let Some(tx) = lock(pending).waiters.remove(&req) {
        let _ = tx.send(answer);
    }
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

mod hex16 {
    use serde::{Deserialize, Deserializer, Serializer};

    pub fn serialize<S: Serializer>(v: &[u8; 16], s: S) -> Result<S::Ok, S::Error> {
        s.serialize_str(&super::hex(v))
    }

    pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<[u8; 16], D::Error> {
        let text = String::deserialize(d)?;
        if text.len() != 32 || !text.is_ascii() {
            return Err(serde::de::Error::custom("expected 32 hex characters"));
        }
        let mut out = [0u8; 16];
        for (i, byte) in out.iter_mut().enumerate() {
            *byte = u8::from_str_radix(&text[2 * i..2 * i + 2], 16)
                .map_err(serde::de::Error::custom)?;
        }
        Ok(out)
    }
}

mod b64_key {
    use base64::Engine as _;
    use base64::engine::general_purpose::STANDARD;
    use serde::{Deserialize, Deserializer, Serializer};
    use zeroize::Zeroizing;

    pub fn serialize<S: Serializer>(v: &[u8; 32], s: S) -> Result<S::Ok, S::Error> {
        let text = Zeroizing::new(STANDARD.encode(v));
        s.serialize_str(&text)
    }

    pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<[u8; 32], D::Error> {
        let text = Zeroizing::new(String::deserialize(d)?);
        let bytes = Zeroizing::new(
            STANDARD
                .decode(text.as_bytes())
                .map_err(serde::de::Error::custom)?,
        );
        <[u8; 32]>::try_from(bytes.as_slice())
            .map_err(|_| serde::de::Error::custom("expected a key of 32 bytes"))
    }
}
