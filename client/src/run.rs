//! Send a run to a box: upload, load, start, answer `want`, follow the state,
//! and go on after a reconnect.
//!
//! The rules are in the sections Loading and streaming, Holding and Reconnect
//! of `docs/protocol.md`.
//!
//! # Holding
//!
//! [`RunSender`] does not hold or release the box. The caller holds it before
//! [`RunSender::load`] and [`RunSender::start`] and releases it at the end of
//! the job. After a reconnect, [`RunSender::resume_on`] needs no hold: sending
//! chunks and reading the state work on any connection. To start a run that
//! was only loaded, or to resume a paused one, the caller sends `hold` again
//! with the same `holder_id` on the new connection first.
//!
//! ```no_run
//! # use maker_uplink_client::{Connection, Credentials, RunSender, RunSpec};
//! # use maker_uplink_client::messages::Request;
//! # fn demo(addr: std::net::SocketAddr, creds: Credentials, hold: Request, release: Request, bytes: &[u8])
//! # -> Result<(), maker_uplink_client::ClientError> {
//! # let t = std::time::Duration::from_secs(10);
//! let (conn, hello) = Connection::open(addr, &creds, t)?;
//! let spec = RunSpec { run_id: "run-1".into(), name: "Stickers".into(), bytes };
//! let mut sender = RunSender::prepare(&spec, &hello)?;
//! conn.request(hold, t)?;
//! sender.load(&conn)?;
//! sender.start(&conn)?;
//! let end = sender.pump(&conn, &mut |progress| println!("{progress:?}"))?;
//! conn.request(release, t)?;
//! # let _ = end; Ok(()) }
//! ```

use std::time::Duration;

use crate::chunks::{Framing, PreparedRun, prepare_run};
use crate::conn::Connection;
use crate::error::ClientError;
use crate::messages::{BoxMsg, ErrorCode, Event, Hello, Request, State, StateMsg};

/// How long one request of a run may take, a chunk included. A box that
/// unpacks and checks a large chunk needs a moment.
pub const RUN_REQUEST_TIMEOUT: Duration = Duration::from_secs(60);

/// The chunks a run needs on the box before it counts as loaded.
const LOAD_CHUNKS: u32 = 2;

/// A run to send: its id, a name for people and the raw plotter bytes.
#[derive(Debug, Clone)]
pub struct RunSpec<'a> {
    /// A new id for each run. The box refuses an id it started before.
    pub run_id: String,
    pub name: String,
    pub bytes: &'a [u8],
}

/// What [`RunSender::pump`] reports while it works.
// A state is large, but one goes out per change, so boxing it buys nothing.
#[allow(clippy::large_enum_variant)]
#[derive(Debug, Clone, PartialEq)]
pub enum Progress {
    /// The box took one more chunk.
    Uploading { chunks_sent: u32, chunks_total: u32 },
    /// The box pushed its state.
    State(StateMsg),
    /// The person pressed the button or used Home Assistant while a wait was
    /// set. Comes only to the holder.
    Event(Event),
}

/// Sends one run to a box.
#[derive(Debug)]
pub struct RunSender {
    prepared: PreparedRun,
    run_id: String,
    name: String,
    /// One past the highest chunk the box took. Every chunk below it is on the
    /// box, so a `want` for it is old and needs no answer.
    next: u32,
    /// How long one request may take.
    timeout: Duration,
}

impl RunSender {
    /// A sender for a run that is already cut into chunks.
    pub fn new(prepared: PreparedRun, run_id: String, name: String) -> Self {
        Self {
            prepared,
            run_id,
            name,
            next: 0,
            timeout: RUN_REQUEST_TIMEOUT,
        }
    }

    /// How long one request of this run may take, a chunk included. The
    /// default is [`RUN_REQUEST_TIMEOUT`].
    pub fn set_request_timeout(&mut self, timeout: Duration) {
        self.timeout = timeout;
    }

    /// Cut a run into chunks with the limits and the framing rule from the
    /// box's `hello`.
    pub fn prepare(spec: &RunSpec<'_>, hello: &Hello) -> Result<Self, ClientError> {
        let framing: Framing = hello.driver.framing.parse()?;
        let size = |v: u64| usize::try_from(v).unwrap_or(usize::MAX);
        let prepared = prepare_run(
            spec.bytes,
            framing,
            size(hello.limits.chunk_max_bytes),
            size(hello.limits.slot_bytes),
        )?;
        Ok(Self::new(prepared, spec.run_id.clone(), spec.name.clone()))
    }

    /// The run id.
    pub fn run_id(&self) -> &str {
        &self.run_id
    }

    /// How many chunks the run has.
    pub fn chunks_total(&self) -> u32 {
        self.prepared.chunks.len() as u32
    }

    /// How many chunks the box took so far.
    pub fn chunks_sent(&self) -> u32 {
        self.next
    }

    /// True when the run has 3 or more chunks. Then the box asks for the rest
    /// after the start, and the app must stay connected (or come back) until
    /// all chunks are there.
    pub fn is_streamed(&self) -> bool {
        self.chunks_total() > LOAD_CHUNKS
    }

    /// The chunks that must be on the box before the start.
    fn load_chunks(&self) -> u32 {
        self.chunks_total().min(LOAD_CHUNKS)
    }

    /// Upload the run and send its first chunks (all of them for a run of 1
    /// or 2 chunks), until the box says `loaded`. Needs the hold.
    ///
    /// Start the run within 60 s, or the box drops it.
    ///
    /// While it runs it must be the only reader of [`Connection::pushes`].
    pub fn load(&mut self, conn: &Connection) -> Result<(), ClientError> {
        self.next = 0;
        conn.request(
            Request::Upload {
                run_id: self.run_id.clone(),
                name: self.name.clone(),
                kind: "stream".into(),
                size: self.prepared.size,
                sha256: hex(&self.prepared.sha256),
                chunks: self.chunks_total(),
            },
            self.timeout,
        )?;
        // Pushes come in order with the answers, so every push before this
        // answer is about an earlier run.
        while conn.pushes().try_recv().is_ok() {}
        self.finish_load(conn)
    }

    /// Send the chunks from `self.next` up to the load chunks, then check that
    /// the run is loaded.
    fn finish_load(&mut self, conn: &Connection) -> Result<(), ClientError> {
        while self.next < self.load_chunks() {
            self.send(conn, self.next)?;
        }
        let state = state_of(conn, self.timeout)?;
        self.check_run(&state)?;
        if state.state == State::Loaded {
            return Ok(());
        }
        Err(ClientError::Protocol(match state.reason {
            Some(reason) => format!(
                "The box did not load run {}. It is {} with the reason \"{reason}\".",
                self.run_id,
                name_of(state.state)
            ),
            None => format!(
                "The box did not load run {}. It is {}.",
                self.run_id,
                name_of(state.state)
            ),
        }))
    }

    /// Start the loaded run. Needs the hold. A second start of the same run
    /// has no effect.
    pub fn start(&mut self, conn: &Connection) -> Result<(), ClientError> {
        conn.request(
            Request::Start {
                run_id: self.run_id.clone(),
            },
            self.timeout,
        )?;
        Ok(())
    }

    /// Answer each `want` with the chunk the box asks for and report every
    /// state, until the run is over. Gives the last state:
    ///
    /// - `done`, `failed` or `stopped` of this run;
    /// - `idle` with a reason (`not started`, `chunk_check`, `run_check`,
    ///   `stopped`, `interrupted`): the box dropped the run before it started;
    /// - `no_machine`, or a state of another run or of no run: this run is no
    ///   longer on the box.
    ///
    /// `pump` first reads the state and sends the chunk the box wants next,
    /// as [`RunSender::resume_on`] does, and reports that state. The box sends
    /// each `want` only once, and the one for this chunk may have gone to a
    /// connection that is dead now, or been lost with an answer that timed
    /// out. So `pump` works after a reconnect, after a `start` or `resume`
    /// whose answer was lost, and after any earlier error.
    ///
    /// A run in `sent` waits for the plotter. When it does not say it is ready,
    /// the person may confirm that it stopped; sending `machine_stopped` is the
    /// caller's choice, so `pump` reports `sent` and keeps waiting.
    ///
    /// An `event` (a button press or a Home Assistant action while a wait is
    /// set) is passed on as [`Progress::Event`]. Other pushes are skipped.
    ///
    /// While it runs `pump` must be the only reader of [`Connection::pushes`]:
    /// the box asks for each chunk only once, so a `want` that someone else
    /// takes is lost and a streamed run would wait for ever.
    ///
    /// Fails with [`ClientError::Disconnected`] when the connection drops.
    /// Then open a new connection and call `pump` on it again.
    pub fn pump(
        &mut self,
        conn: &Connection,
        on: &mut dyn FnMut(Progress),
    ) -> Result<StateMsg, ClientError> {
        let mut last: Option<StateMsg> = None;
        // Pushes that came before this call are older than the state that
        // `sync` reads, so they go first.
        while let Ok(msg) = conn.pushes().try_recv() {
            if let Some(end) = self.on_push(conn, msg, on, &mut last)? {
                return Ok(end);
            }
        }
        let state = self.sync(conn)?;
        if let Some(end) = self.on_push(conn, BoxMsg::State(state), on, &mut last)? {
            return Ok(end);
        }
        loop {
            let msg = conn
                .pushes()
                .recv()
                .map_err(|_| ClientError::Disconnected)?;
            if let Some(end) = self.on_push(conn, msg, on, &mut last)? {
                return Ok(end);
            }
        }
    }

    /// Handle one push for [`RunSender::pump`]. Gives the end state when the
    /// run is over. A state equal to the last one reported is not reported
    /// again.
    fn on_push(
        &mut self,
        conn: &Connection,
        msg: BoxMsg,
        on: &mut dyn FnMut(Progress),
        last: &mut Option<StateMsg>,
    ) -> Result<Option<StateMsg>, ClientError> {
        match msg {
            BoxMsg::Want { run_id, index } if run_id == self.run_id => {
                // An old want: the box has this chunk already.
                if index >= self.next {
                    self.send(conn, index)?;
                    on(Progress::Uploading {
                        chunks_sent: self.next,
                        chunks_total: self.chunks_total(),
                    });
                }
            }
            BoxMsg::State(state) => {
                if last.as_ref() != Some(&state) {
                    *last = Some(state.clone());
                    on(Progress::State(state.clone()));
                }
                if self.is_end(&state) {
                    return Ok(Some(state));
                }
            }
            BoxMsg::Event(event) => on(Progress::Event(event)),
            _ => {}
        }
        Ok(None)
    }

    /// Go on after a reconnect, on the new connection: read the state, check
    /// that the box still has this run, and send the chunk the box wants next.
    /// Then call [`RunSender::pump`], which does the same again first.
    ///
    /// Needs no hold. A run that was loading before the start gets its first
    /// chunks here. A run that is only loaded (not started) or paused needs
    /// `hold` on this connection before [`RunSender::start`] or `resume`.
    ///
    /// Fails with [`ClientError::Protocol`] when the box has another run or no
    /// run.
    pub fn resume_on(&mut self, conn: &Connection) -> Result<(), ClientError> {
        let state = self.sync(conn)?;
        self.check_run(&state)
    }

    /// Read the state. When the box has this run, send the chunk it wants
    /// next (or the load chunks while it loads). Gives the state that was
    /// read. A state of another run or of no run is given as it is.
    fn sync(&mut self, conn: &Connection) -> Result<StateMsg, ClientError> {
        let state = state_of(conn, self.timeout)?;
        if self.check_run(&state).is_err() {
            return Ok(state);
        }
        if let Some(index) = state.chunk_next {
            if index >= self.chunks_total() {
                return Err(ClientError::Protocol(format!(
                    "The box wants chunk {index}, but run {} has only {} chunks.",
                    self.run_id,
                    self.chunks_total()
                )));
            }
            self.next = index;
            match state.state {
                State::Idle if state.reason.is_none() => self.finish_load(conn)?,
                State::Running | State::Stalled | State::Paused => {
                    match self.send(conn, index) {
                        Ok(()) => {}
                        // Both slots are full. The box sends want when one is
                        // free.
                        Err(ClientError::Box {
                            code: ErrorCode::State,
                            ..
                        }) => {}
                        Err(e) => return Err(e),
                    }
                }
                _ => {}
            }
        } else if matches!(
            state.state,
            State::Running | State::Stalled | State::Paused | State::Sent | State::Done
        ) {
            // The box has every chunk.
            self.next = self.chunks_total();
        }
        Ok(state)
    }

    /// Send chunk `index`. On success the box has every chunk up to it.
    fn send(&mut self, conn: &Connection, index: u32) -> Result<(), ClientError> {
        let chunk = self.prepared.chunks.get(index as usize).ok_or_else(|| {
            ClientError::Protocol(format!(
                "The box wants chunk {index}, but run {} has only {} chunks.",
                self.run_id,
                self.chunks_total()
            ))
        })?;
        conn.send_chunk(&self.run_id, chunk, self.timeout)?;
        self.next = self.next.max(index + 1);
        Ok(())
    }

    /// The box must have this run.
    fn check_run(&self, state: &StateMsg) -> Result<(), ClientError> {
        match state.run_id.as_deref() {
            Some(id) if id == self.run_id => Ok(()),
            Some(id) => Err(ClientError::Protocol(format!(
                "The box has run {id}, not run {}.",
                self.run_id
            ))),
            None => Err(ClientError::Protocol(format!(
                "The box has no run. Run {} is gone.",
                self.run_id
            ))),
        }
    }

    /// True when this run is over, or no longer on the box.
    fn is_end(&self, state: &StateMsg) -> bool {
        if state.run_id.as_deref() != Some(self.run_id.as_str()) {
            return true;
        }
        match state.state {
            State::Done | State::Failed | State::Stopped | State::NoMachine => true,
            // Idle while loading has no reason. With a reason the run was
            // dropped.
            State::Idle => state.reason.is_some(),
            _ => false,
        }
    }
}

/// Ask the box for its state.
fn state_of(conn: &Connection, timeout: Duration) -> Result<StateMsg, ClientError> {
    let answer = conn.request(Request::State, timeout)?;
    let value = answer
        .get("state")
        .cloned()
        .ok_or_else(|| ClientError::Protocol("The answer to state has no state.".into()))?;
    serde_json::from_value(value)
        .map_err(|e| ClientError::Protocol(format!("The state is not valid: {e}")))
}

fn name_of(state: State) -> String {
    serde_json::to_value(state)
        .ok()
        .and_then(|v| v.as_str().map(str::to_string))
        .unwrap_or_else(|| "in an unknown state".into())
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}
