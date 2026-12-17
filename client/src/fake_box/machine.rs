//! The box's states and runs, without sockets.
//!
//! Every method takes the time and gives a list of [`Out`]s: messages to send
//! and connections to close. The network layer delivers them in order while it
//! still holds the lock, so every connection sees the box's messages in the
//! order the box made them.

use std::collections::{BTreeMap, HashSet, VecDeque};
use std::io::Read;
use std::ops::Range;
use std::time::{Duration, Instant};

use base64::Engine as _;
use base64::engine::general_purpose::STANDARD;
use flate2::read::DeflateDecoder;
use serde_json::{Map, Value, json};
use sha2::{Digest, Sha256};
use zeroize::Zeroizing;

use crate::chunks::{Framing, MAX_COMMAND_BYTES, split_commands};
use crate::kem::{self, KEM_NAME};
use crate::messages::{
    BoxInfo, DriverInfo, Hello, Holder, Limits, MachineInfo, State, StateMsg, Wait,
};
use crate::wire::{AppIntro, IntroStatus, PAIRING_PSK};

use super::{BOX_ID, BoxKey, FakeBoxConfig};

/// The id of one TCP connection, given by the network layer.
pub(crate) type ConnId = u64;

/// Most connections at once.
pub(crate) const MAX_CONNECTIONS: usize = 4;
/// Most paired keys.
pub(crate) const MAX_KEYS: usize = 8;
/// Chunk slots.
const SLOTS: usize = 2;
const NANOS_PER_SEC: u128 = 1_000_000_000;
/// A state push that only changes `bytes_sent` goes out at most this often
/// (4 times a second).
const PROGRESS_EVERY: Duration = Duration::from_millis(250);

/// What the network layer must do.
#[derive(Debug, Clone, PartialEq)]
pub(crate) enum Out {
    /// Send this JSON message to this connection.
    To(ConnId, Value),
    /// Close this connection (after the messages before it).
    Close(ConnId),
}

/// Chunk data as the network layer read it.
pub(crate) enum ChunkData {
    /// The packed bytes of all data frames.
    Bytes(Vec<u8>),
    /// `packed_size` was above `slot_bytes`; the frames were not kept.
    TooLarge,
    /// A frame was not full (65518 bytes) and not the last, or the last did
    /// not hold the rest. The frames were not kept.
    BadFrames,
}

struct ConnInfo {
    pairing: bool,
    key_id: Option<[u8; 16]>,
    handshake_hash: Option<[u8; 32]>,
    /// The `holder_id` this connection held with.
    holder_id: Option<String>,
}

struct HolderRec {
    job_id: String,
    job_name: String,
    holder_id: String,
    holder_name: String,
}

struct PendingPair {
    conn: ConnId,
    app_name: String,
    ek: Vec<u8>,
}

/// A chunk in a slot: its raw bytes and how far the plotter got.
struct Slot {
    raw: Vec<u8>,
    cmds: Vec<Range<usize>>,
    next_cmd: usize,
}

struct Run {
    id: String,
    name: String,
    size: u64,
    sha256: [u8; 32],
    chunks_total: u32,
    /// The next chunk index to receive.
    next: u32,
    received_bytes: u64,
    hasher: Sha256,
    slots: VecDeque<Slot>,
    bytes_sent: u64,
    /// Still loading or running. False once it ended or was dropped.
    active: bool,
    loaded_at: Option<Instant>,
    /// The last chunk index the box asked for with `want`.
    last_want: Option<u32>,
    /// A chunk failed its check after the start. The chunk that is being sent
    /// finishes, then the run fails with this reason. No more chunks are
    /// taken.
    failing: Option<String>,
}

pub(crate) struct Machine {
    slot_bytes: usize,
    chunk_max_bytes: usize,
    pairing_window: Duration,
    load_timeout: Duration,
    take_over_after: Duration,
    /// Since when the holder has had no connection that holds the box. None
    /// while it has one, or when nobody holds the box.
    away_since: Option<Instant>,
    driver: &'static str,

    keys: Vec<BoxKey>,
    /// Run ids that were started. Each can be started once.
    started: HashSet<String>,

    plugged: bool,
    /// Since the run failed or stopped, the box saw the plotter disconnect.
    unplugged_since_end: bool,
    /// ... and connect again after that. `reset_done` needs it.
    replugged_since_end: bool,
    /// The test plotter says it is ready after the last command.
    plotter_ready: bool,
    /// The run id of the last `reset_done` that worked, until the next
    /// upload. A repeat of it answers ok.
    reset_for: Option<String>,
    /// When the last state push went out that only changed `bytes_sent`.
    last_progress_push: Option<Instant>,
    state: State,
    reason: Option<String>,
    run: Option<Run>,
    holder: Option<HolderRec>,
    waiting: Option<Wait>,
    pairing_until: Option<Instant>,
    pending_pair: Option<PendingPair>,
    conns: BTreeMap<ConnId, ConnInfo>,

    speed: u64,
    /// What the plotter may take before the next command, in byte
    /// nanoseconds (bytes times 1e9), so slow speeds lose nothing per tick.
    budget: u128,
    last_tick: Instant,
    last_pushed: Option<StateMsg>,

    // Records for tests.
    received: Vec<u8>,
    duplicates: u32,
    corrupt_next_ct: bool,
    last_handshake_hash: Option<[u8; 32]>,
}

fn random<const N: usize>() -> [u8; N] {
    let mut out = [0u8; N];
    getrandom::fill(&mut out).expect("the system gives random numbers");
    out
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn unhex32(text: &str) -> Option<[u8; 32]> {
    if text.len() != 64 || !text.is_ascii() {
        return None;
    }
    let mut out = [0u8; 32];
    for (i, b) in out.iter_mut().enumerate() {
        *b = u8::from_str_radix(&text[2 * i..2 * i + 2], 16).ok()?;
    }
    Some(out)
}

fn ok(req: u64) -> Map<String, Value> {
    let mut m = Map::new();
    m.insert("type".into(), "ok".into());
    m.insert("req".into(), req.into());
    m
}

fn error(req: u64, code: &str, message: &str) -> Value {
    json!({"type": "error", "req": req, "code": code, "message": message})
}

/// Strings in requests are at most this many bytes, except `ek`.
const MAX_TEXT: usize = 256;
/// `ek` is at most this many bytes.
const MAX_EK: usize = 4096;
/// `actions` has at most this many entries.
const MAX_ACTIONS: usize = 16;
/// The string fields of the requests, without `ek` and `actions`.
const TEXT_FIELDS: [&str; 15] = [
    "type",
    "run_id",
    "app_name",
    "kem",
    "job_id",
    "job_name",
    "holder_id",
    "holder_name",
    "name",
    "kind",
    "sha256",
    "wait_id",
    "job",
    "step",
    "action",
];

/// A string of the request is too long or has a NUL in it, or `actions` has
/// too many entries.
fn text_too_long(msg: &Value) -> bool {
    let bad = |v: &Value, max: usize| {
        v.as_str()
            .is_some_and(|s| s.len() > max || s.contains('\0'))
    };
    TEXT_FIELDS
        .iter()
        .any(|f| msg.get(*f).is_some_and(|v| bad(v, MAX_TEXT)))
        || msg.get("ek").is_some_and(|v| bad(v, MAX_EK))
        || msg
            .get("actions")
            .and_then(Value::as_array)
            .is_some_and(|a| a.len() > MAX_ACTIONS || a.iter().any(|v| bad(v, MAX_TEXT)))
}

fn str_field<'a>(msg: &'a Value, name: &str) -> Option<&'a str> {
    msg.get(name).and_then(Value::as_str)
}

/// Unpack raw deflate, at most `limit` bytes. `None` when it is not valid,
/// longer, or followed by extra bytes.
fn unpack_limited(packed: &[u8], limit: u64) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let mut decoder = DeflateDecoder::new(packed);
    (&mut decoder).take(limit + 1).read_to_end(&mut out).ok()?;
    (out.len() as u64 <= limit && decoder.total_in() == packed.len() as u64).then_some(out)
}

impl Machine {
    pub(crate) fn new(cfg: &FakeBoxConfig, now: Instant) -> Self {
        let mut m = Self {
            slot_bytes: cfg.slot_bytes,
            chunk_max_bytes: cfg.chunk_max_bytes,
            pairing_window: cfg.pairing_window,
            load_timeout: cfg.load_timeout,
            take_over_after: cfg.take_over_after,
            away_since: None,
            driver: cfg.driver,
            keys: cfg
                .keys
                .iter()
                .map(|k| BoxKey {
                    key_id: k.key_id,
                    key: k.key,
                    app_name: String::new(),
                })
                .collect(),
            started: HashSet::new(),
            plugged: true,
            unplugged_since_end: false,
            replugged_since_end: false,
            plotter_ready: true,
            reset_for: None,
            last_progress_push: None,
            state: State::Idle,
            reason: None,
            run: None,
            holder: None,
            waiting: None,
            pairing_until: None,
            pending_pair: None,
            conns: BTreeMap::new(),
            speed: u64::MAX,
            budget: 0,
            last_tick: now,
            last_pushed: None,
            received: Vec::new(),
            duplicates: 0,
            corrupt_next_ct: false,
            last_handshake_hash: None,
        };
        // Every hello has the state; only changes are pushed.
        m.last_pushed = Some(m.state_msg());
        m
    }

    // ----- Views for the fake box's API -----

    pub(crate) fn state_msg(&self) -> StateMsg {
        let run = self.run.as_ref();
        let loading = matches!(
            self.state,
            State::Idle | State::Loaded | State::Running | State::Stalled | State::Paused
        );
        StateMsg {
            state: self.state,
            run_id: run.map(|r| r.id.clone()),
            run_name: run.map(|r| r.name.clone()),
            bytes_total: run.map_or(0, |r| r.size),
            bytes_sent: run.map_or(0, |r| r.bytes_sent),
            chunks_total: run.map_or(0, |r| r.chunks_total),
            chunk_next: run
                .filter(|r| r.active && r.failing.is_none() && loading && r.next < r.chunks_total)
                .map(|r| r.next),
            reason: self.reason.clone(),
            holder: self.holder.as_ref().map(|h| Holder {
                job_id: h.job_id.clone(),
                job_name: h.job_name.clone(),
                holder_name: h.holder_name.clone(),
            }),
            waiting: self.waiting.clone(),
        }
    }

    pub(crate) fn received(&self) -> &[u8] {
        &self.received
    }

    pub(crate) fn duplicates(&self) -> u32 {
        self.duplicates
    }

    pub(crate) fn keys(&self) -> &[BoxKey] {
        &self.keys
    }

    pub(crate) fn pair_pending(&self) -> bool {
        self.pending_pair.is_some()
    }

    pub(crate) fn last_handshake_hash(&self) -> Option<[u8; 32]> {
        self.last_handshake_hash
    }

    pub(crate) fn conn_ids(&self) -> Vec<ConnId> {
        self.conns.keys().copied().collect()
    }

    // ----- Controls of the fake box -----

    pub(crate) fn set_plotter_ready(&mut self, ready: bool) {
        self.plotter_ready = ready;
    }

    pub(crate) fn set_speed(&mut self, bytes_per_sec: u64) {
        self.speed = bytes_per_sec;
    }

    pub(crate) fn corrupt_next_ct(&mut self) {
        self.corrupt_next_ct = true;
    }

    /// The 15 s press: forget every key and close every keyed connection, so
    /// no session with a removed key goes on. The pairing window closes, and
    /// a pair that waits gets `pair_failed` with `closed`. Then every pairing
    /// connection closes too.
    pub(crate) fn wipe_keys(&mut self) -> Vec<Out> {
        self.keys.clear();
        self.pairing_until = None;
        let keyed: Vec<ConnId> = self
            .conns
            .iter()
            .filter(|(_, c)| !c.pairing)
            .map(|(&id, _)| id)
            .collect();
        let mut out = Vec::new();
        for id in keyed {
            self.conns.remove(&id);
            out.push(Out::Close(id));
        }
        if let Some(p) = self.pending_pair.take() {
            out.push(Out::To(
                p.conn,
                json!({"type": "pair_failed", "reason": "closed"}),
            ));
        }
        self.close_pairing(&mut out);
        out
    }

    /// The long press: open the pairing window.
    pub(crate) fn open_pairing(&mut self, now: Instant) {
        self.pairing_until = Some(now + self.pairing_window);
    }

    /// The short press.
    pub(crate) fn press(&mut self) -> Vec<Out> {
        let mut out = Vec::new();
        // A pair whose connection is gone waits for nothing: the press goes
        // on to the next thing.
        let confirmed = match self.pending_pair.take() {
            Some(pending) => self.confirm_pairing(pending, &mut out),
            None => false,
        };
        if confirmed {
            // The press confirmed a pairing and does nothing else.
        } else if matches!(self.state, State::Running | State::Stalled) {
            self.set_state(State::Paused, &mut out);
        } else if let Some(wait_id) = self.waiting.as_ref().and_then(|w| w.wait_id.clone()) {
            let event = json!({"type": "event", "source": "button", "action": "continue",
                               "wait_id": wait_id});
            self.to_holder(&event, &mut out);
        }
        self.emit(&mut out);
        out
    }

    /// Power off and on: every connection drops, RAM is lost, flash stays.
    pub(crate) fn power_cycle(&mut self) -> Vec<Out> {
        let mut out: Vec<Out> = self.conns.keys().map(|&c| Out::Close(c)).collect();
        self.conns.clear();
        self.pending_pair = None;
        self.pairing_until = None;
        // The hold is in flash: it lasts until `release` or a take-over. No
        // connection holds the box now, so the next `track_away` (at the
        // next tick, or at the next `hold` or `upload`) starts the away time
        // again.
        self.away_since = None;
        self.waiting = None;
        // RAM is lost: the repeat of a reset and the started run ids, except
        // the run in flash.
        self.reset_for = None;
        let in_flash = self
            .run
            .as_ref()
            .map(|r| r.id.clone())
            .filter(|id| self.started.contains(id));
        self.started.clear();
        self.started.extend(in_flash);
        // A disconnect of the plotter is not kept in flash, only the reset
        // mark (a disconnect and a connect).
        if !self.replugged_since_end {
            self.unplugged_since_end = false;
        }
        match self.state {
            State::Running | State::Stalled | State::Paused | State::Sent => {
                self.fail("interrupted", &mut out);
            }
            State::Idle | State::Loaded if self.run.as_ref().is_some_and(|r| r.active) => {
                self.drop_run();
                self.state = State::Idle;
                self.reason = Some("interrupted".into());
            }
            _ => {}
        }
        // Nobody is connected, so nothing is pushed; the next hello has it.
        self.last_pushed = Some(self.state_msg());
        out
    }

    pub(crate) fn plug_machine(&mut self, on: bool) -> Vec<Out> {
        let mut out = Vec::new();
        if on == self.plugged {
            return out;
        }
        self.plugged = on;
        if on {
            match self.state {
                State::NoMachine => self.set_state(State::Idle, &mut out),
                // The person still confirms the reset with `reset_done`.
                State::Failed | State::Stopped if self.unplugged_since_end => {
                    self.replugged_since_end = true;
                }
                _ => {}
            }
        } else {
            match self.state {
                State::Running | State::Stalled | State::Paused | State::Sent => {
                    self.fail("unplugged", &mut out);
                    self.unplugged_since_end = true;
                }
                State::Failed | State::Stopped => self.unplugged_since_end = true,
                State::Idle | State::Loaded | State::Done => {
                    if self.run.as_ref().is_some_and(|r| r.active) {
                        self.drop_run();
                        self.reason = Some("unplugged".into());
                    }
                    self.set_state(State::NoMachine, &mut out);
                }
                _ => {}
            }
        }
        self.emit(&mut out);
        out
    }

    // ----- Connections -----

    /// Check an app intro. Gives the PSK, or the status to refuse with.
    pub(crate) fn admit(
        &mut self,
        conn: ConnId,
        intro: &AppIntro,
        now: Instant,
    ) -> Result<Zeroizing<[u8; 32]>, IntroStatus> {
        if !intro.versions.contains(&1) {
            return Err(IntroStatus::NoCommonVersion);
        }
        if self.conns.len() >= MAX_CONNECTIONS {
            return Err(IntroStatus::Busy);
        }
        let pairing = intro.key_id == [0; 16];
        let psk = if pairing {
            if !self.pairing_until.is_some_and(|t| now < t) {
                return Err(IntroStatus::PairingClosed);
            }
            if self.conns.values().any(|c| c.pairing) {
                return Err(IntroStatus::Busy);
            }
            PAIRING_PSK
        } else {
            match self.keys.iter().find(|k| k.key_id == intro.key_id) {
                Some(k) => k.key,
                None => return Err(IntroStatus::UnknownKey),
            }
        };
        self.conns.insert(
            conn,
            ConnInfo {
                pairing,
                key_id: (!pairing).then_some(intro.key_id),
                handshake_hash: None,
                holder_id: None,
            },
        );
        Ok(Zeroizing::new(psk))
    }

    /// The handshake is done: gives the `hello` for this connection.
    pub(crate) fn connected(&mut self, conn: ConnId, handshake_hash: [u8; 32]) -> Value {
        if let Some(c) = self.conns.get_mut(&conn) {
            c.handshake_hash = Some(handshake_hash);
        }
        self.last_handshake_hash = Some(handshake_hash);
        let hello = Hello {
            protocol: 1,
            box_info: BoxInfo {
                id: BOX_ID.into(),
                name: "Fake box".into(),
                firmware: "0.0.0-fake".into(),
                board: "fake".into(),
            },
            limits: Limits {
                slots: SLOTS as u32,
                slot_bytes: self.slot_bytes as u64,
                chunk_max_bytes: self.chunk_max_bytes as u64,
            },
            kems: vec![KEM_NAME.into()],
            driver: DriverInfo {
                name: self.driver.into(),
                framing: "gpgl".into(),
            },
            machine: MachineInfo {
                connected: self.plugged,
                vendor: None,
                product: None,
                name: self.plugged.then(|| "Test plotter".into()),
            },
            state: self.state_msg(),
        };
        serde_json::to_value(hello).expect("hello serializes")
    }

    /// A connection ended. Safe to call twice.
    pub(crate) fn closed(&mut self, conn: ConnId) {
        self.conns.remove(&conn);
        if self.pending_pair.as_ref().is_some_and(|p| p.conn == conn) {
            self.pending_pair = None;
        }
    }

    // ----- Requests -----

    /// Handle one request. `data` is set for `chunk`.
    pub(crate) fn handle(
        &mut self,
        conn: ConnId,
        msg: &Value,
        data: Option<ChunkData>,
        now: Instant,
    ) -> Vec<Out> {
        let mut out = Vec::new();
        let Some(info) = self.conns.get(&conn) else {
            return out;
        };
        // req is a u32. Without one the answer has req 0.
        let Some(req) = msg
            .get("req")
            .and_then(Value::as_u64)
            .filter(|r| u32::try_from(*r).is_ok())
        else {
            out.push(Out::To(
                conn,
                error(0, "bad_request", "The message has no req."),
            ));
            return out;
        };
        let pairing = info.pairing;
        let answer = match str_field(msg, "type") {
            _ if text_too_long(msg) => {
                error(req, "bad_request", "A text in the message is too long.")
            }
            None => error(req, "bad_request", "The message has no type."),
            Some("state") => {
                let mut m = ok(req);
                m.insert(
                    "state".into(),
                    serde_json::to_value(self.state_msg()).expect("serializes"),
                );
                Value::Object(m)
            }
            Some("pair") if pairing => self.pair(conn, req, msg, now, &mut out),
            Some(
                "pair" | "unpair" | "hold" | "release" | "upload" | "chunk" | "start" | "pause"
                | "resume" | "stop" | "waiting" | "update" | "reset_done" | "machine_stopped",
            ) if pairing => error(
                req,
                "bad_request",
                "This is a pairing connection. It can only pair and ask for the state.",
            ),
            Some("pair") => error(req, "bad_request", "Pairing needs a pairing connection."),
            Some("unpair") => {
                let key_id = info.key_id;
                out.push(Out::To(conn, Value::Object(ok(req))));
                out.push(Out::Close(conn));
                self.conns.remove(&conn);
                if let Some(id) = key_id {
                    self.keys.retain(|k| k.key_id != id);
                    // Every other connection with this key closes too.
                    let same: Vec<ConnId> = self
                        .conns
                        .iter()
                        .filter(|(_, c)| c.key_id == Some(id))
                        .map(|(&c, _)| c)
                        .collect();
                    for c in same {
                        out.push(Out::Close(c));
                        self.conns.remove(&c);
                    }
                }
                return out;
            }
            Some("hold") => self.hold(conn, req, msg, now),
            Some("release") => self.release(req, msg),
            Some("upload") => self.upload(conn, req, msg, now),
            Some("chunk") => self.chunk(req, msg, data, now, &mut out),
            Some("start") => self.start(conn, req, msg, &mut out),
            Some("pause") => self.pause(req, msg, &mut out),
            Some("resume") => self.resume(conn, req, msg, &mut out),
            Some("stop") => self.stop(req, msg, &mut out),
            Some("reset_done") => self.reset_done(req, msg, &mut out),
            Some("machine_stopped") => self.machine_stopped(req, msg, &mut out),
            Some("waiting") => self.set_waiting(conn, req, msg),
            Some("update") => self.update(req, msg),
            Some(_) => error(
                req,
                "unknown_type",
                "The box does not know this message type.",
            ),
        };
        // The answer goes before the pushes it caused.
        out.insert(0, Out::To(conn, answer));
        self.emit(&mut out);
        out
    }

    fn pair(
        &mut self,
        conn: ConnId,
        req: u64,
        msg: &Value,
        now: Instant,
        out: &mut Vec<Out>,
    ) -> Value {
        // Fields first, as the box reads them: a missing app_name, or a kem
        // or ek that is not a string, is bad_request.
        let not_text = |name: &str| {
            msg.get(name)
                .is_some_and(|v| !v.is_null() && !v.is_string())
        };
        let Some(app_name) = str_field(msg, "app_name") else {
            return error(req, "bad_request", "The app name is missing.");
        };
        if not_text("kem") || not_text("ek") {
            return error(req, "bad_request", "The request is not valid.");
        }
        if str_field(msg, "kem") != Some(KEM_NAME) {
            return error(
                req,
                "kem",
                "The box pairs only with ML-KEM-1024. Update the app.",
            );
        }
        let ek = str_field(msg, "ek").and_then(|s| STANDARD.decode(s).ok());
        let Some(ek) = ek.filter(|ek| kem::encapsulate(ek, [0; 32]).is_ok()) else {
            return error(req, "kem", "The ML-KEM-1024 key is not valid.");
        };
        if self.pending_pair.is_some() {
            return error(req, "state", "A pairing already waits for the button.");
        }
        // pair_failed is the last message of a pairing connection.
        if self.keys.len() >= MAX_KEYS {
            self.last_to(conn, json!({"type": "pair_failed", "reason": "full"}), out);
        } else if !self.pairing_until.is_some_and(|t| now < t) {
            self.last_to(
                conn,
                json!({"type": "pair_failed", "reason": "closed"}),
                out,
            );
        } else {
            self.pending_pair = Some(PendingPair {
                conn,
                app_name: app_name.to_string(),
                ek,
            });
            out.push(Out::To(conn, json!({"type": "pair_wait"})));
        }
        Value::Object(ok(req))
    }

    /// Confirm the pair that waits. False when its connection is gone, so
    /// the press goes on.
    fn confirm_pairing(&mut self, pending: PendingPair, out: &mut Vec<Out>) -> bool {
        let conn = pending.conn;
        let Some(h) = self.conns.get(&conn).and_then(|c| c.handshake_hash) else {
            return false;
        };
        if self.keys.len() >= MAX_KEYS {
            self.last_to(conn, json!({"type": "pair_failed", "reason": "full"}), out);
            return true;
        }
        let seed = Zeroizing::new(random::<32>());
        let Ok((mut ct, ss)) = kem::encapsulate(&pending.ek, *seed) else {
            // The key was checked with the request.
            return true;
        };
        let ss = Zeroizing::new(ss);
        let box_random = random::<32>();
        let mut key_id = random::<16>();
        while key_id == [0; 16] || self.keys.iter().any(|k| k.key_id == key_id) {
            key_id = random::<16>();
        }
        let key = kem::derive_key(&h, &ss, &box_random, &pending.ek, &ct);
        // Stored before `paired` goes out: the app connects with it at once.
        self.keys.push(BoxKey {
            key_id,
            key,
            app_name: pending.app_name,
        });
        self.pairing_until = None;
        if std::mem::take(&mut self.corrupt_next_ct) {
            ct[0] ^= 0x01;
        }
        // paired is the last message of the pairing connection, and the
        // window is closed now.
        self.last_to(
            conn,
            json!({"type": "paired", "key_id": hex(&key_id),
                   "box_random": STANDARD.encode(box_random), "ct": STANDARD.encode(&ct)}),
            out,
        );
        self.close_pairing(out);
        true
    }

    /// Send the last message of a connection, then close it.
    fn last_to(&mut self, conn: ConnId, msg: Value, out: &mut Vec<Out>) {
        self.conns.remove(&conn);
        out.push(Out::To(conn, msg));
        out.push(Out::Close(conn));
    }

    /// The window ended: close every pairing connection.
    fn close_pairing(&mut self, out: &mut Vec<Out>) {
        let ids: Vec<ConnId> = self
            .conns
            .iter()
            .filter(|(_, c)| c.pairing)
            .map(|(&id, _)| id)
            .collect();
        for id in ids {
            self.conns.remove(&id);
            out.push(Out::Close(id));
        }
        self.pending_pair = None;
    }

    fn is_holder(&self, conn: ConnId) -> bool {
        match (&self.holder, self.conns.get(&conn)) {
            (Some(h), Some(c)) => c.holder_id.as_deref() == Some(h.holder_id.as_str()),
            _ => false,
        }
    }

    fn busy(&self, req: u64, now: Instant) -> Value {
        let h = self.holder.as_ref().expect("busy needs a holder");
        let away_s = self
            .away_since
            .map(|t| now.saturating_duration_since(t).as_secs());
        json!({"type": "error", "req": req, "code": "busy",
               "message": format!("{} holds the box for the job {}.", h.holder_name, h.job_name),
               "holder": {"job_id": h.job_id, "job_name": h.job_name, "holder_name": h.holder_name},
               "away_s": away_s})
    }

    /// A run is on the box that a take-over must not cut off.
    fn run_active(&self) -> bool {
        matches!(
            self.state,
            State::Loaded | State::Running | State::Stalled | State::Paused | State::Sent
        )
    }

    /// Keep `away_since` up to date: set it when the holder's last holding
    /// connection is gone, clear it when one holds again.
    fn track_away(&mut self, now: Instant) {
        let connected = self.holder.as_ref().is_some_and(|h| {
            self.conns
                .values()
                .any(|c| c.holder_id.as_deref() == Some(h.holder_id.as_str()))
        });
        if self.holder.is_none() || connected {
            self.away_since = None;
        } else if self.away_since.is_none() {
            self.away_since = Some(now);
        }
    }

    fn hold(&mut self, conn: ConnId, req: u64, msg: &Value, now: Instant) -> Value {
        let fields = ["job_id", "job_name", "holder_id", "holder_name"].map(|f| str_field(msg, f));
        let [
            Some(job_id),
            Some(job_name),
            Some(holder_id),
            Some(holder_name),
        ] = fields
        else {
            return error(
                req,
                "bad_request",
                "Hold needs job_id, job_name, holder_id and holder_name.",
            );
        };
        if holder_id.is_empty() {
            return error(req, "bad_request", "The holder_id is empty.");
        }
        // take_over is optional (null is the same), else a bool.
        let take_over = match msg.get("take_over") {
            None | Some(Value::Null) => false,
            Some(Value::Bool(b)) => *b,
            Some(_) => return error(req, "bad_request", "take_over must be true or false."),
        };
        self.track_away(now);
        if self
            .holder
            .as_ref()
            .is_some_and(|h| h.holder_id != holder_id)
        {
            // A hold never ends by itself. Another app may take it over only
            // when the holder was away long enough and no run is active.
            let away_long = self
                .away_since
                .is_some_and(|t| now.saturating_duration_since(t) >= self.take_over_after);
            if !(take_over && away_long && !self.run_active()) {
                return self.busy(req, now);
            }
            self.waiting = None;
        }
        self.holder = Some(HolderRec {
            job_id: job_id.into(),
            job_name: job_name.into(),
            holder_id: holder_id.into(),
            holder_name: holder_name.into(),
        });
        if let Some(c) = self.conns.get_mut(&conn) {
            c.holder_id = Some(holder_id.into());
        }
        self.away_since = None;
        Value::Object(ok(req))
    }

    fn release(&mut self, req: u64, msg: &Value) -> Value {
        let (Some(_job_id), Some(holder_id)) = (
            str_field(msg, "job_id"),
            str_field(msg, "holder_id").filter(|h| !h.is_empty()),
        ) else {
            return error(req, "bad_request", "Release needs job_id and holder_id.");
        };
        match &self.holder {
            Some(h) if h.holder_id != holder_id => {
                error(req, "not_holder", "Another app holds the box.")
            }
            _ => {
                self.holder = None;
                self.waiting = None;
                Value::Object(ok(req))
            }
        }
    }

    /// The holder check for upload: `None` when `conn` holds the box.
    fn need_holder(&mut self, conn: ConnId, req: u64, now: Instant) -> Option<Value> {
        self.track_away(now);
        if self.is_holder(conn) {
            None
        } else if self.holder.is_some() {
            Some(self.busy(req, now))
        } else {
            Some(error(req, "not_holder", "Hold the box first."))
        }
    }

    fn upload(&mut self, conn: ConnId, req: u64, msg: &Value, now: Instant) -> Value {
        if let Some(e) = self.need_holder(conn, req, now) {
            return e;
        }
        let (Some(run_id), Some(name), Some(kind)) = (
            str_field(msg, "run_id"),
            str_field(msg, "name"),
            str_field(msg, "kind"),
        ) else {
            return error(req, "bad_request", "Upload needs run_id, name and kind.");
        };
        if kind != "stream" {
            return error(req, "kind", "This box only takes runs of the kind stream.");
        }
        let size = msg.get("size").and_then(Value::as_u64);
        let chunks = msg
            .get("chunks")
            .and_then(Value::as_u64)
            .and_then(|c| u32::try_from(c).ok());
        let sha = str_field(msg, "sha256").and_then(unhex32);
        let (Some(size), Some(chunks), Some(sha256)) = (size, chunks, sha) else {
            return error(req, "bad_request", "Upload needs size, chunks and sha256.");
        };
        if size == 0 || chunks == 0 {
            return error(req, "bad_request", "The run is empty.");
        }
        if !matches!(self.state, State::Idle | State::Done | State::NoMachine) {
            return error(
                req,
                "state",
                "The box takes a new run only when it is idle or done.",
            );
        }
        if !self.plugged {
            return error(req, "state", "No plotter is connected. Plug it in first.");
        }
        if self.started.contains(run_id) {
            return error(
                req,
                "state",
                "This run id was started already. Use a new one.",
            );
        }
        self.reason = None;
        self.reset_for = None;
        self.state = State::Idle;
        self.run = Some(Run {
            id: run_id.into(),
            name: name.into(),
            size,
            sha256,
            chunks_total: chunks,
            next: 0,
            received_bytes: 0,
            hasher: Sha256::new(),
            slots: VecDeque::new(),
            bytes_sent: 0,
            active: true,
            loaded_at: None,
            last_want: None,
            failing: None,
        });
        Value::Object(ok(req))
    }

    fn chunk(
        &mut self,
        req: u64,
        msg: &Value,
        data: Option<ChunkData>,
        now: Instant,
        out: &mut Vec<Out>,
    ) -> Value {
        let run_id = str_field(msg, "run_id");
        let index = msg
            .get("index")
            .and_then(Value::as_u64)
            .and_then(|i| u32::try_from(i).ok());
        let size = msg.get("size").and_then(Value::as_u64);
        let packed_size = msg.get("packed_size").and_then(Value::as_u64);
        let sha = str_field(msg, "sha256").and_then(unhex32);
        let (Some(run_id), Some(index), Some(size), Some(packed_size), Some(sha256), Some(data)) =
            (run_id, index, size, packed_size, sha, data)
        else {
            return error(
                req,
                "bad_request",
                "A chunk needs run_id, index, size, packed_size and sha256.",
            );
        };
        let Some(run) = self.run.as_ref().filter(|r| r.id == run_id) else {
            return error(req, "unknown_run", "The box has no run with this id.");
        };
        if index >= run.chunks_total {
            return error(req, "bad_request", "The run has no chunk with this index.");
        }
        if index < run.next {
            self.duplicates += 1;
            let mut m = ok(req);
            m.insert("duplicate".into(), true.into());
            return Value::Object(m);
        }
        if !run.active || run.failing.is_some() {
            return error(req, "state", "This run is over.");
        }
        if index != run.next {
            return error(
                req,
                "state",
                &format!("The box wants chunk {} next.", run.next),
            );
        }
        if run.slots.len() >= SLOTS {
            return error(req, "state", "No slot is free. Wait for want.");
        }
        let last = index + 1 == run.chunks_total;

        let checked = match data {
            ChunkData::Bytes(packed) if packed.len() as u64 == packed_size => {
                self.check_chunk(&packed, size, &sha256, last)
            }
            _ => None,
        };
        let Some(raw) = checked else {
            self.chunk_check_failed(out);
            return error(
                req,
                "chunk_check",
                "The chunk did not pass the check. Nothing of it was sent.",
            );
        };
        let cmds = split_commands(Framing::Gpgl, &raw).expect("checked above");
        let run = self.run.as_mut().expect("the run is there");
        run.hasher.update(&raw);
        run.received_bytes += raw.len() as u64;
        run.slots.push_back(Slot {
            raw,
            cmds,
            next_cmd: 0,
        });
        run.next += 1;
        if run.next == run.chunks_total {
            let whole: [u8; 32] = run.hasher.clone().finalize().into();
            if whole != run.sha256 || run.received_bytes != run.size {
                self.check_failed("run_check", out);
                return error(
                    req,
                    "run_check",
                    "The whole run does not match its size or hash.",
                );
            }
        }
        let run = self.run.as_mut().expect("the run is there");
        match self.state {
            State::Idle if run.next >= run.chunks_total.min(SLOTS as u32) => {
                run.loaded_at = Some(now);
                self.set_state(State::Loaded, out);
            }
            State::Stalled => self.set_state(State::Running, out),
            _ => {}
        }
        self.want(out);
        let mut m = ok(req);
        m.insert("duplicate".into(), false.into());
        Value::Object(m)
    }

    /// Check a chunk: size limits, unpack, size, hash, whole commands of at
    /// most 64 KiB, and for
    /// `silhouette-gpgl` no `FB` or `TB72` and `H` with ETX at the end of the
    /// last chunk. Gives the raw bytes.
    fn check_chunk(
        &self,
        packed: &[u8],
        size: u64,
        sha256: &[u8; 32],
        last: bool,
    ) -> Option<Vec<u8>> {
        if packed.len() > self.slot_bytes || size > self.chunk_max_bytes as u64 || size == 0 {
            return None;
        }
        let raw = unpack_limited(packed, size)?;
        if raw.len() as u64 != size || Sha256::digest(&raw).as_slice() != sha256 {
            return None;
        }
        let cmds = split_commands(Framing::Gpgl, &raw).ok()?;
        // No command is longer than 64 KiB, for every driver.
        if cmds.iter().any(|c| c.len() > MAX_COMMAND_BYTES) {
            return None;
        }
        if self.driver == "silhouette-gpgl" {
            // The fake has only the forbidden part of the driver's list: `FB`
            // and `TB72` change the calibration for good.
            if cmds
                .iter()
                .any(|c| raw[c.clone()].starts_with(b"FB") || raw[c.clone()].starts_with(b"TB72"))
            {
                return None;
            }
            if last && !raw.ends_with(b"H\x03") {
                return None;
            }
        }
        Some(raw)
    }

    /// The run id of a start, pause, resume or stop, checked against the run.
    fn run_of<'a>(&self, req: u64, msg: &'a Value) -> Result<&'a str, Value> {
        let Some(run_id) = str_field(msg, "run_id") else {
            return Err(error(req, "bad_request", "The run id is missing."));
        };
        match &self.run {
            None => Err(error(req, "state", "No run is loaded.")),
            Some(r) if r.id != run_id => Err(error(
                req,
                "unknown_run",
                "The box has no run with this id.",
            )),
            Some(_) => Ok(run_id),
        }
    }

    fn start(&mut self, conn: ConnId, req: u64, msg: &Value, out: &mut Vec<Out>) -> Value {
        let run_id = match self.run_of(req, msg) {
            Ok(id) => id.to_string(),
            Err(e) => return e,
        };
        if !self.is_holder(conn) {
            return error(
                req,
                "state",
                "Only the app that holds the box can start a run.",
            );
        }
        if self.started.contains(&run_id) {
            return Value::Object(ok(req));
        }
        if self.state != State::Loaded {
            return error(req, "state", "The run is not loaded yet.");
        }
        self.started.insert(run_id);
        self.budget = 0;
        self.set_state(State::Running, out);
        Value::Object(ok(req))
    }

    fn pause(&mut self, req: u64, msg: &Value, out: &mut Vec<Out>) -> Value {
        if let Err(e) = self.run_of(req, msg) {
            return e;
        }
        match self.state {
            State::Running | State::Stalled => self.set_state(State::Paused, out),
            State::Paused => {}
            _ => return error(req, "state", "The run is not running."),
        }
        Value::Object(ok(req))
    }

    fn resume(&mut self, conn: ConnId, req: u64, msg: &Value, out: &mut Vec<Out>) -> Value {
        if let Err(e) = self.run_of(req, msg) {
            return e;
        }
        if !self.is_holder(conn) {
            return error(
                req,
                "state",
                "Only the app that holds the box can resume a run.",
            );
        }
        match self.state {
            State::Paused => {
                self.budget = 0;
                self.set_state(State::Running, out);
            }
            State::Running | State::Stalled => {}
            _ => return error(req, "state", "The run is not paused."),
        }
        Value::Object(ok(req))
    }

    fn stop(&mut self, req: u64, msg: &Value, out: &mut Vec<Out>) -> Value {
        if let Err(e) = self.run_of(req, msg) {
            return e;
        }
        match self.state {
            State::Running | State::Stalled | State::Paused | State::Sent => {
                self.drop_run();
                self.reason = None;
                self.set_state(State::Stopped, out);
            }
            // Not started: nothing was sent, so the box just drops it.
            State::Idle | State::Loaded if self.run.as_ref().is_some_and(|r| r.active) => {
                self.drop_run();
                self.reason = Some("stopped".into());
                self.set_state(State::Idle, out);
            }
            _ => {}
        }
        Value::Object(ok(req))
    }

    /// The person reset the plotter. Needs a failed or stopped run and a
    /// disconnect and connect of the plotter since then.
    fn reset_done(&mut self, req: u64, msg: &Value, out: &mut Vec<Out>) -> Value {
        let run_id = match self.run_of(req, msg) {
            Ok(id) => id.to_string(),
            Err(e) => return e,
        };
        match self.state {
            State::Failed | State::Stopped if self.replugged_since_end && self.plugged => {
                self.reset_for = Some(run_id);
                self.reason = None;
                self.unplugged_since_end = false;
                self.replugged_since_end = false;
                self.set_state(State::Idle, out);
            }
            State::Failed | State::Stopped => {
                return error(
                    req,
                    "state",
                    "Unplug the plotter, reset it with its own button and plug it in again first.",
                );
            }
            // A repeat after the reset.
            State::Idle if self.reset_for.as_deref() == Some(run_id.as_str()) => {}
            _ => return error(req, "state", "The run did not fail and was not stopped."),
        }
        Value::Object(ok(req))
    }

    /// The person says the plotter stopped moving: a sent run is done.
    fn machine_stopped(&mut self, req: u64, msg: &Value, out: &mut Vec<Out>) -> Value {
        if let Err(e) = self.run_of(req, msg) {
            return e;
        }
        match self.state {
            State::Sent => self.set_state(State::Done, out),
            // A repeat.
            State::Done => {}
            _ => return error(req, "state", "The run is not sent yet."),
        }
        Value::Object(ok(req))
    }

    fn set_waiting(&mut self, conn: ConnId, req: u64, msg: &Value) -> Value {
        if !self.is_holder(conn) {
            return error(
                req,
                "not_holder",
                "Only the app that holds the box can say what to do next.",
            );
        }
        let mut fields = msg.clone();
        if let Some(o) = fields.as_object_mut() {
            o.remove("type");
            o.remove("req");
        }
        match serde_json::from_value::<Wait>(fields) {
            Ok(w) if w.wait_id.is_none() && w.actions.is_empty() => self.waiting = None,
            Ok(w) => self.waiting = Some(w),
            Err(_) => {
                return error(
                    req,
                    "bad_request",
                    "Waiting needs wait_id, job, step and actions.",
                );
            }
        }
        Value::Object(ok(req))
    }

    fn update(&mut self, req: u64, msg: &Value) -> Value {
        match str_field(msg, "action") {
            Some("check") => {}
            Some("install") => {
                if matches!(
                    self.state,
                    State::Loaded | State::Running | State::Stalled | State::Paused | State::Sent
                ) {
                    return error(req, "update", "The box does not update during a run.");
                }
            }
            _ => return error(req, "bad_request", "The action must be check or install."),
        }
        let mut m = ok(req);
        m.insert("available".into(), Value::Null);
        Value::Object(m)
    }

    // ----- Time -----

    /// Move time on: the plotter takes bytes, timers run out.
    pub(crate) fn tick(&mut self, now: Instant) -> Vec<Out> {
        let mut out = Vec::new();
        let dt = now.saturating_duration_since(self.last_tick);
        self.last_tick = now;

        if self.pairing_until.is_some_and(|t| now >= t) {
            self.pairing_until = None;
            if let Some(p) = self.pending_pair.take() {
                out.push(Out::To(
                    p.conn,
                    json!({"type": "pair_failed", "reason": "timeout"}),
                ));
            }
            // The window ended: every pairing connection closes.
            self.close_pairing(&mut out);
        }

        if self.state == State::Loaded
            && self
                .run
                .as_ref()
                .and_then(|r| r.loaded_at)
                .is_some_and(|t| now.saturating_duration_since(t) >= self.load_timeout)
        {
            self.drop_run();
            self.reason = Some("not started".into());
            self.set_state(State::Idle, &mut out);
        }

        if self.state == State::Sent && self.plotter_ready {
            self.set_state(State::Done, &mut out);
        }

        self.track_away(now);

        if self.state == State::Running {
            self.budget = if self.speed == u64::MAX {
                u128::MAX
            } else {
                self.budget
                    .saturating_add(u128::from(self.speed).saturating_mul(dt.as_nanos()))
            };
            self.feed_plotter(&mut out);
        } else if self.state == State::Stalled
            && self.run.as_ref().is_some_and(|r| !r.slots.is_empty())
        {
            self.set_state(State::Running, &mut out);
        }
        self.emit(&mut out);
        out
    }

    /// Give whole commands to the plotter while the budget lasts. Every point
    /// between two commands is a safe point for a pause.
    fn feed_plotter(&mut self, out: &mut Vec<Out>) {
        loop {
            let run = self.run.as_mut().expect("a running run");
            let Some(slot) = run.slots.front_mut() else {
                if let Some(reason) = run.failing.clone() {
                    // The chunk boundary before the chunk that failed.
                    self.fail(&reason, out);
                } else if run.next < run.chunks_total {
                    self.budget = 0;
                    self.set_state(State::Stalled, out);
                } else {
                    // The last command was accepted. The test plotter is ready
                    // at once.
                    run.active = false;
                    self.set_state(State::Sent, out);
                    if self.plotter_ready {
                        self.set_state(State::Done, out);
                    }
                }
                return;
            };
            let Some(cmd) = slot.cmds.get(slot.next_cmd).cloned() else {
                run.slots.pop_front();
                self.want(out);
                continue;
            };
            let len = cmd.len() as u64;
            let cost = u128::from(len) * NANOS_PER_SEC;
            if cost > self.budget {
                return;
            }
            self.budget -= cost;
            self.received.extend_from_slice(&slot.raw[cmd]);
            run.bytes_sent += len;
            slot.next_cmd += 1;
        }
    }

    // ----- Helpers -----

    /// Ask for the next chunk when a slot is free. The box asks for one chunk
    /// at a time and never twice for the same index. `want` goes to every
    /// connection: sending a chunk needs no hold, so an app that reconnected
    /// gets it without holding again.
    fn want(&mut self, out: &mut Vec<Out>) {
        if !matches!(self.state, State::Running | State::Stalled | State::Paused) {
            return;
        }
        let Some(run) = self.run.as_mut() else {
            return;
        };
        if !run.active
            || run.failing.is_some()
            || run.slots.len() >= SLOTS
            || run.next >= run.chunks_total
            || run.last_want == Some(run.next)
        {
            return;
        }
        run.last_want = Some(run.next);
        let want = json!({"type": "want", "run_id": run.id, "index": run.next});
        for &id in self.conns.keys() {
            out.push(Out::To(id, want.clone()));
        }
    }

    fn to_holder(&self, msg: &Value, out: &mut Vec<Out>) {
        for (&id, _) in self.conns.iter().filter(|&(&id, _)| self.is_holder(id)) {
            out.push(Out::To(id, msg.clone()));
        }
    }

    fn drop_run(&mut self) {
        if let Some(r) = self.run.as_mut() {
            r.active = false;
            r.slots.clear();
        }
    }

    /// A chunk or the whole run failed its check. Before the start nothing
    /// was sent, so the run is dropped and the box is `idle` with the reason;
    /// a started run is `failed`.
    fn check_failed(&mut self, reason: &str, out: &mut Vec<Out>) {
        if matches!(self.state, State::Idle | State::Loaded) {
            self.drop_run();
            self.reason = Some(reason.into());
            self.set_state(State::Idle, out);
        } else {
            self.fail(reason, out);
        }
    }

    /// A chunk failed its check. Before the start the run is dropped. After
    /// the start the chunk that is being sent finishes and the run fails at the
    /// chunk boundary before the bad chunk: nothing after it is sent, not even
    /// `H`. With no chunk in a slot (stalled, or paused while stalled) that is
    /// at once: the fake plotter has no buffer, so every byte it was given is
    /// already accepted. Otherwise a paused run stays paused; after `resume`
    /// it finishes its chunk and fails.
    fn chunk_check_failed(&mut self, out: &mut Vec<Out>) {
        let started = matches!(self.state, State::Running | State::Stalled | State::Paused);
        match self.run.as_mut() {
            Some(run) if started && !run.slots.is_empty() => {
                run.failing = Some("chunk_check".into());
            }
            _ => self.check_failed("chunk_check", out),
        }
    }

    fn fail(&mut self, reason: &str, out: &mut Vec<Out>) {
        self.drop_run();
        self.reason = Some(reason.into());
        self.set_state(State::Failed, out);
    }

    /// Change the state and push it.
    fn set_state(&mut self, state: State, out: &mut Vec<Out>) {
        if matches!(state, State::Failed | State::Stopped) && state != self.state {
            // A new end: the plotter must be replugged after it.
            self.unplugged_since_end = false;
            self.replugged_since_end = false;
        }
        self.state = state;
        self.emit(out);
    }

    /// Push the state to every connection when it changed since the last push.
    ///
    /// A push that only changes `bytes_sent` goes out at most every
    /// [`PROGRESS_EVERY`]; a later push carries the newest count.
    fn emit(&mut self, out: &mut Vec<Out>) {
        let now = self.state_msg();
        let Some(last) = self.last_pushed.as_ref() else {
            self.last_pushed = Some(now);
            return;
        };
        if *last == now {
            return;
        }
        let only_progress = StateMsg {
            bytes_sent: now.bytes_sent,
            ..last.clone()
        } == now;
        if only_progress {
            let t = Instant::now();
            if self
                .last_progress_push
                .is_some_and(|p| t.saturating_duration_since(p) < PROGRESS_EVERY)
            {
                return;
            }
            self.last_progress_push = Some(t);
        }
        let v = serde_json::to_value(&now).expect("serializes");
        for &id in self.conns.keys() {
            out.push(Out::To(id, v.clone()));
        }
        self.last_pushed = Some(now);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::chunks::prepare_run;
    use crate::conn::PairedKey;

    #[test]
    fn slow_speed_moves_at_its_rate() {
        let t0 = Instant::now();
        let cfg = FakeBoxConfig {
            keys: vec![PairedKey {
                box_id: BOX_ID.into(),
                key_id: [1; 16],
                key: [9; 32],
            }],
            ..FakeBoxConfig::default()
        };
        let mut m = Machine::new(&cfg, t0);
        let intro = AppIntro {
            versions: vec![1],
            key_id: [1; 16],
        };
        assert!(m.admit(1, &intro, t0).is_ok());
        m.connected(1, [0; 32]);
        let run: Vec<u8> = (0..40)
            .flat_map(|i| format!("M{i},{i}\x03").into_bytes())
            .collect();
        let p = prepare_run(&run, Framing::Gpgl, 8 << 20, 2 << 20).unwrap();
        let c = &p.chunks[0];
        m.handle(
            1,
            &json!({"type": "hold", "req": 1, "job_id": "j", "job_name": "J",
                    "holder_id": "h", "holder_name": "H"}),
            None,
            t0,
        );
        m.handle(
            1,
            &json!({"type": "upload", "req": 2, "run_id": "r", "name": "R", "kind": "stream",
                    "size": p.size, "sha256": hex(&p.sha256), "chunks": p.chunks.len()}),
            None,
            t0,
        );
        m.handle(
            1,
            &json!({"type": "chunk", "req": 3, "run_id": "r", "index": 0,
                    "size": c.raw.len(), "packed_size": c.packed.len(), "sha256": hex(&c.sha256)}),
            Some(ChunkData::Bytes(c.packed.clone())),
            t0,
        );
        assert_eq!(m.state, State::Loaded);
        m.set_speed(100);
        m.handle(
            1,
            &json!({"type": "start", "req": 4, "run_id": "r"}),
            None,
            t0,
        );
        assert_eq!(m.state, State::Running);
        // One second in ticks of 2 ms, at 100 bytes per second.
        let mut t = t0;
        for _ in 0..500 {
            t += Duration::from_millis(2);
            m.tick(t);
        }
        let sent = m.state_msg().bytes_sent;
        assert!(sent > 90 && sent <= 100, "{sent} bytes in one second");
        assert_eq!(m.received(), &run[..sent as usize]);
    }

    fn connected_machine(t0: Instant) -> Machine {
        let cfg = FakeBoxConfig {
            keys: vec![PairedKey {
                box_id: BOX_ID.into(),
                key_id: [1; 16],
                key: [9; 32],
            }],
            ..FakeBoxConfig::default()
        };
        let mut m = Machine::new(&cfg, t0);
        let intro = AppIntro {
            versions: vec![1],
            key_id: [1; 16],
        };
        assert!(m.admit(1, &intro, t0).is_ok());
        m.connected(1, [0; 32]);
        m
    }

    fn answer(outs: &[Out]) -> &Value {
        match outs.first() {
            Some(Out::To(1, v)) => v,
            _ => panic!("no answer"),
        }
    }

    #[test]
    fn missing_or_bad_req_gets_bad_request_with_req_0() {
        let t0 = Instant::now();
        let mut m = connected_machine(t0);
        for msg in [
            json!({"type": "state"}),
            json!({"type": "state", "req": "1"}),
            json!({"type": "state", "req": 4_294_967_296u64}),
            json!([1]),
        ] {
            let outs = m.handle(1, &msg, None, t0);
            let a = answer(&outs);
            assert_eq!(a["code"], "bad_request", "{msg}");
            assert_eq!(a["req"], 0, "{msg}");
        }
        let outs = m.handle(
            1,
            &json!({"type": "state", "req": 4_294_967_295u64}),
            None,
            t0,
        );
        assert_eq!(answer(&outs)["type"], "ok");
    }

    #[test]
    fn long_or_nul_text_gets_bad_request() {
        let t0 = Instant::now();
        let mut m = connected_machine(t0);
        let max = "x".repeat(256);
        let over = "x".repeat(257);
        let hold = |id: &str| {
            json!({"type": "hold", "req": 1, "job_id": "j", "job_name": "J",
                   "holder_id": id, "holder_name": "H"})
        };
        assert_eq!(
            answer(&m.handle(1, &hold(&over), None, t0))["code"],
            "bad_request"
        );
        assert_eq!(
            answer(&m.handle(1, &hold("h\0"), None, t0))["code"],
            "bad_request"
        );
        assert_eq!(answer(&m.handle(1, &hold(&max), None, t0))["type"], "ok");
        let actions: Vec<&str> = vec!["a"; 17];
        let wait = json!({"type": "waiting", "req": 2, "wait_id": "w", "job": "j", "step": "s",
                          "actions": actions});
        assert_eq!(answer(&m.handle(1, &wait, None, t0))["code"], "bad_request");
        let wait = json!({"type": "waiting", "req": 3, "wait_id": "w", "job": "j", "step": "s",
                          "actions": &actions[..16]});
        assert_eq!(answer(&m.handle(1, &wait, None, t0))["type"], "ok");
        // The limits hold in every request, also for fields the type does not
        // use. A value that is not a string is not checked.
        for msg in [
            json!({"type": "state", "req": 4, "run_id": over}),
            json!({"type": "frobnicate", "req": 5, "job_id": over}),
            json!({"type": "state", "req": 6, "step": "a\0"}),
        ] {
            assert_eq!(
                answer(&m.handle(1, &msg, None, t0))["code"],
                "bad_request",
                "{msg}"
            );
        }
        let msg = json!({"type": "state", "req": 7, "run_id": 5, "actions": [1, 2]});
        assert_eq!(answer(&m.handle(1, &msg, None, t0))["type"], "ok");
    }
    #[test]
    fn press_goes_on_when_the_waiting_pair_is_gone() {
        // A pair waits, but its connection is gone before the press. The
        // press is not used up: it pauses the running run, as the core does.
        let t0 = Instant::now();
        let mut m = connected_machine(t0);
        m.set_speed(0);
        let run: Vec<u8> = (0..40)
            .flat_map(|i| format!("M{i},{i}\x03").into_bytes())
            .collect();
        let p = prepare_run(&run, Framing::Gpgl, 8 << 20, 2 << 20).unwrap();
        let c = &p.chunks[0];
        m.handle(
            1,
            &json!({"type": "hold", "req": 1, "job_id": "j", "job_name": "J",
                    "holder_id": "h", "holder_name": "H"}),
            None,
            t0,
        );
        m.handle(
            1,
            &json!({"type": "upload", "req": 2, "run_id": "r", "name": "R", "kind": "stream",
                    "size": p.size, "sha256": hex(&p.sha256), "chunks": p.chunks.len()}),
            None,
            t0,
        );
        m.handle(
            1,
            &json!({"type": "chunk", "req": 3, "run_id": "r", "index": 0,
                    "size": c.raw.len(), "packed_size": c.packed.len(), "sha256": hex(&c.sha256)}),
            Some(ChunkData::Bytes(c.packed.clone())),
            t0,
        );
        m.handle(
            1,
            &json!({"type": "start", "req": 4, "run_id": "r"}),
            None,
            t0,
        );
        assert_eq!(m.state, State::Running);
        // The pair of a connection that is not there any more.
        m.pending_pair = Some(PendingPair {
            conn: 99,
            app_name: "Gone".into(),
            ek: Vec::new(),
        });
        m.press();
        assert!(m.pending_pair.is_none());
        assert_eq!(m.state, State::Paused);
    }
}
