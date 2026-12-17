//! A fake box for tests (feature `fake-box`).
//!
//! It speaks the protocol of `docs/protocol.md` over TCP like a real box: the
//! intro, Noise, `hello`, the requests, the pushes, two chunk slots, `want`,
//! `stalled`, hold and release, pairing with ML-KEM, up to 8 keys and up to 4
//! connections. Its plotter is the `test` driver: it takes the run's commands
//! at a set speed and keeps them, so a test can compare them with the run.
//!
//! ```no_run
//! use maker_uplink_client::fake_box::{FakeBox, FakeBoxConfig};
//! let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
//! fb.open_pairing();
//! // ... connect to fb.addr() ...
//! fb.stop();
//! ```
//!
//! # Test hooks
//!
//! Besides the controls of a real box (the button, power, the plug) the fake
//! box has a few hooks that a real box does not have:
//!
//! - [`FakeBox::received`], [`FakeBox::duplicates`], [`FakeBox::keys`],
//!   [`FakeBox::requests`], [`FakeBox::last_handshake_hash`],
//!   [`FakeBox::last_chunk_frames`]: what the box saw.
//! - [`FakeBox::wait_state`], [`FakeBox::wait_pair_pending`],
//!   [`FakeBox::wait_answer_held`]: wait for a condition, not for a time.
//! - [`FakeBox::set_plotter_ready`]: keep a run in `sent`.
//! - [`FakeBox::hold_next_answer`]: answer two requests in the wrong order.
//! - [`FakeBox::corrupt_next_ct`]: send a broken ML-KEM ciphertext.
//! - [`FakeBox::drop_after_data_frames`], [`FakeBox::drop_connections`]: lose
//!   the network.
//! - [`FakeBox::set_data_frame_delay`]: a slow link.

mod machine;
mod net;

use std::io;
use std::net::{Ipv4Addr, SocketAddr, TcpListener, TcpStream};
use std::sync::Arc;
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use crossbeam_channel::{RecvTimeoutError, Sender};
use serde_json::Value;

use crate::conn::PairedKey;
use crate::messages::{State, StateMsg};

use machine::Machine;
use net::Shared;

/// The id the fake box gives in `hello`.
pub const BOX_ID: &str = "a1b2c3d4e5f6";

/// How often the plotter takes bytes and the timers are checked.
const TICK: Duration = Duration::from_millis(2);

/// The settings of a fake box.
#[derive(Debug, Clone)]
pub struct FakeBoxConfig {
    /// Most packed bytes of one chunk (one slot).
    pub slot_bytes: usize,
    /// Most raw bytes of one chunk.
    pub chunk_max_bytes: usize,
    /// How long the pairing window stays open after the long press.
    pub pairing_window: Duration,
    /// How long a loaded run waits for its start.
    pub load_timeout: Duration,
    /// The keys the box knows at the start.
    pub keys: Vec<PairedKey>,
    /// The driver name in `hello`: `test` or `silhouette-gpgl`. With
    /// `silhouette-gpgl` a chunk with a command that starts with `FB` or
    /// `TB72` fails its check, and the last chunk must end with `H` and ETX.
    /// The rest of the real driver's allow-list is not checked. The `test`
    /// driver refuses only framing, size and hash problems.
    pub driver: &'static str,
    /// The box closes a connection after this long without a frame from the
    /// app. 30 s like the real box; shorter for tests.
    pub idle_close: Duration,
    /// After the intro was accepted, the app must send the whole first
    /// handshake message within this time, or the box closes the connection.
    /// 5 s like the real box; shorter for tests.
    pub handshake_start: Duration,
    /// Another app may take the box with `hold` and `take_over` when the
    /// holder had no connection holding it for this long and no run is
    /// active. 30 minutes like the real box; shorter for tests. A hold never
    /// ends by itself.
    pub take_over_after: Duration,
    /// Where to listen. Port 0 picks a free port.
    pub addr: SocketAddr,
}

impl Default for FakeBoxConfig {
    fn default() -> Self {
        Self {
            slot_bytes: 2 * 1024 * 1024,
            chunk_max_bytes: 8 * 1024 * 1024,
            pairing_window: Duration::from_secs(120),
            load_timeout: Duration::from_secs(60),
            keys: Vec::new(),
            driver: "test",
            idle_close: Duration::from_secs(30),
            handshake_start: Duration::from_secs(5),
            take_over_after: Duration::from_secs(30 * 60),
            addr: SocketAddr::from((Ipv4Addr::LOCALHOST, 0)),
        }
    }
}

/// A key the box stored.
#[derive(Clone, PartialEq, Eq)]
pub struct BoxKey {
    pub key_id: [u8; 16],
    pub key: [u8; 32],
    /// Empty for keys from [`FakeBoxConfig::keys`].
    pub app_name: String,
}

impl std::fmt::Debug for BoxKey {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("BoxKey")
            .field("key_id", &self.key_id)
            .field("key", &"<secret>")
            .field("app_name", &self.app_name)
            .finish()
    }
}

/// A running fake box. Dropping it stops it.
pub struct FakeBox {
    addr: SocketAddr,
    shared: Arc<Shared>,
    listener: Option<JoinHandle<()>>,
    driver: Option<JoinHandle<()>>,
    /// Dropping it stops the driver thread.
    stop_driver: Option<Sender<()>>,
}

impl std::fmt::Debug for FakeBox {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("FakeBox").field("addr", &self.addr).finish()
    }
}

impl FakeBox {
    /// Start listening. The plotter is plugged in and the box is `idle`; the
    /// pairing window is closed.
    pub fn start(cfg: FakeBoxConfig) -> io::Result<FakeBox> {
        let listener = bind_small_window(cfg.addr)?;
        let addr = listener.local_addr()?;
        let machine = Machine::new(&cfg, Instant::now());
        let shared = Arc::new(Shared::new(
            machine,
            cfg.idle_close,
            cfg.handshake_start,
            cfg.slot_bytes,
        ));

        let listener = {
            let shared = shared.clone();
            thread::Builder::new()
                .name("fake-box-listener".into())
                .spawn(move || net::listen(shared, listener))?
        };
        let (stop_driver, stopped) = crossbeam_channel::bounded::<()>(0);
        let driver = {
            let shared = shared.clone();
            thread::Builder::new()
                .name("fake-box-driver".into())
                .spawn(move || {
                    loop {
                        match stopped.recv_timeout(TICK) {
                            Err(RecvTimeoutError::Timeout) => {}
                            _ => return,
                        }
                        shared.with(|inner| {
                            let outs = inner.machine.tick(Instant::now());
                            inner.deliver(outs);
                        });
                    }
                })
        };
        let mut fb = FakeBox {
            addr,
            shared,
            listener: Some(listener),
            driver: None,
            stop_driver: Some(stop_driver),
        };
        // On an error here, Drop stops the listener.
        fb.driver = Some(driver?);
        Ok(fb)
    }

    /// The address to connect to.
    pub fn addr(&self) -> SocketAddr {
        self.addr
    }

    /// The long press (5 s): open the pairing window.
    pub fn open_pairing(&self) {
        self.shared
            .with(|inner| inner.machine.open_pairing(Instant::now()));
    }

    /// The short press: confirms a pairing that waits, or pauses a running
    /// run, or answers what the person should do with an `event` to the
    /// holder. Otherwise it does nothing.
    pub fn press(&self) {
        self.shared.with(|inner| {
            let outs = inner.machine.press();
            inner.deliver(outs);
        });
    }

    /// The 15 s press: forget every key and close every keyed connection.
    /// The pairing window closes, and every pairing connection with it (a
    /// pair that waits gets `pair_failed` with `closed` first).
    pub fn wipe_keys(&self) {
        self.shared.with(|inner| {
            let outs = inner.machine.wipe_keys();
            inner.deliver(outs);
        });
    }

    /// How fast the test plotter takes bytes. 0 holds it still, `u64::MAX`
    /// (the start value) takes everything at once.
    pub fn set_speed(&self, bytes_per_sec: u64) {
        self.shared
            .with(|inner| inner.machine.set_speed(bytes_per_sec));
    }

    /// Whether the test plotter says it is ready after the last command
    /// (true at the start). When false, a run stays in `sent` until the app
    /// sends `machine_stopped` or this is set back to true.
    pub fn set_plotter_ready(&self, ready: bool) {
        self.shared
            .with(|inner| inner.machine.set_plotter_ready(ready));
    }

    /// Every run byte the plotter took, in order.
    pub fn received(&self) -> Vec<u8> {
        self.shared.with(|inner| inner.machine.received().to_vec())
    }

    /// The state, as the box would send it.
    pub fn state(&self) -> StateMsg {
        self.shared.with(|inner| inner.machine.state_msg())
    }

    /// Power off and on: every connection drops, the pairing window and the
    /// waiting step are gone. A run that was running, stalled, paused or sent
    /// is `failed` with the reason `interrupted`; a loaded run is dropped.
    /// Keys, the hold, results and the reset mark stay.
    pub fn power_cycle(&self) {
        self.shared.with(|inner| {
            inner.drop_all();
            let outs = inner.machine.power_cycle();
            inner.deliver(outs);
        });
    }

    /// Plug the plotter in or out. Out during a run fails the run with the
    /// reason `unplugged`. After a failed or stopped run, out and in again
    /// lets the app's `reset_done` bring the box back to `idle`.
    pub fn plug_machine(&self, on: bool) {
        self.shared.with(|inner| {
            let outs = inner.machine.plug_machine(on);
            inner.deliver(outs);
        });
    }

    /// Stop the box and wait for all its threads.
    pub fn stop(self) {
        drop(self);
    }

    // ----- Test hooks -----

    /// How many chunks arrived that the box already had (stored or sent).
    pub fn duplicates(&self) -> u32 {
        self.shared.with(|inner| inner.machine.duplicates())
    }

    /// The keys the box knows.
    pub fn keys(&self) -> Vec<BoxKey> {
        self.shared.with(|inner| inner.machine.keys().to_vec())
    }

    /// Every JSON request the box got, on any connection, in order.
    pub fn requests(&self) -> Vec<Value> {
        self.shared.with(|inner| inner.hooks.requests.clone())
    }

    /// The Noise handshake hash of the last connection that finished its
    /// handshake.
    pub fn last_handshake_hash(&self) -> Option<[u8; 32]> {
        self.shared
            .with(|inner| inner.machine.last_handshake_hash())
    }

    /// The sizes of the data frames of the last chunk the box read.
    pub fn last_chunk_frames(&self) -> Vec<usize> {
        self.shared
            .with(|inner| inner.hooks.last_chunk_frames.clone())
    }

    /// Hold back the answer to the next request until the box answered the
    /// request after it on the same connection.
    pub fn hold_next_answer(&self) {
        self.shared
            .with(|inner| inner.hooks.hold_next_answer = true);
    }

    /// Wait until an answer is held back by [`FakeBox::hold_next_answer`].
    pub fn wait_answer_held(&self, timeout: Duration) -> bool {
        self.shared
            .wait_until(timeout, |inner| inner.hooks.answer_held)
    }

    /// Flip one bit of `ct` in the next `paired` (after the box derived its
    /// key), so the app derives another key.
    pub fn corrupt_next_ct(&self) {
        self.shared.with(|inner| inner.machine.corrupt_next_ct());
    }

    /// Close the connection after `n` data frames of the next chunk that has
    /// more than `n`, as if the network dropped in the middle. The chunk is
    /// not stored. One time only.
    pub fn drop_after_data_frames(&self, n: usize) {
        self.shared
            .with(|inner| inner.hooks.drop_after_data_frames = Some(n));
    }

    /// Wait this long before reading each data frame of a chunk, like a slow
    /// link. Zero (the start value) reads at once.
    pub fn set_data_frame_delay(&self, delay: Duration) {
        self.shared
            .with(|inner| inner.hooks.data_frame_delay = delay);
    }

    /// Close every connection, as if the box lost its Wi-Fi for a moment.
    /// The box state stays.
    pub fn drop_connections(&self) {
        self.shared.with(|inner| inner.drop_all());
    }

    /// Wait until a valid `pair` waits for the short press.
    pub fn wait_pair_pending(&self, timeout: Duration) -> bool {
        self.shared
            .wait_until(timeout, |inner| inner.machine.pair_pending())
    }

    /// Wait until the box is in `state`.
    pub fn wait_state(&self, state: State, timeout: Duration) -> bool {
        self.shared
            .wait_until(timeout, |inner| inner.machine.state_msg().state == state)
    }
}

impl Drop for FakeBox {
    fn drop(&mut self) {
        self.shared.set_stopping();
        if let Some(listener) = self.listener.take() {
            // Wake the accept call with a connection of our own.
            let mut wake = self.addr;
            if wake.ip().is_unspecified() {
                wake.set_ip(Ipv4Addr::LOCALHOST.into());
            }
            let _ = TcpStream::connect_timeout(&wake, Duration::from_secs(1));
            let _ = listener.join();
        }
        self.shared.with(|inner| inner.drop_all());
        self.shared.join_connections();
        drop(self.stop_driver.take());
        if let Some(driver) = self.driver.take() {
            let _ = driver.join();
        }
    }
}

/// A listener whose connections have a small receive buffer, like the TCP
/// window of a real box. It is set before `listen`, so every accepted
/// connection starts with it and data does not wait in a big kernel buffer
/// while the fake reads slowly.
fn bind_small_window(addr: SocketAddr) -> std::io::Result<TcpListener> {
    use socket2::{Domain, Socket, Type};
    let socket = Socket::new(Domain::for_address(addr), Type::STREAM, None)?;
    socket.set_reuse_address(true)?;
    socket.set_recv_buffer_size(64 * 1024)?;
    socket.bind(&addr.into())?;
    socket.listen(16)?;
    Ok(socket.into())
}
