//! Sending a run to the fake box with `RunSender`.

use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

use maker_uplink_client::chunks::{Framing, prepare_run};
use maker_uplink_client::fake_box::{FakeBox, FakeBoxConfig};
use maker_uplink_client::messages::{Event, Hello, Request, State, StateMsg};
use maker_uplink_client::{
    ClientError, Connection, Credentials, PairedKey, Progress, RunSender, RunSpec,
};

const T: Duration = Duration::from_secs(20);
const KEY_ID: [u8; 16] = [1; 16];
const KEY: [u8; 32] = [9; 32];
const HOLDER_ID: &str = "holder-run-tests";

fn creds() -> Credentials {
    Credentials::Key(PairedKey {
        box_id: "a1b2c3d4e5f6".into(),
        key_id: KEY_ID,
        key: KEY,
    })
}

fn config() -> FakeBoxConfig {
    let Credentials::Key(k) = creds() else {
        unreachable!()
    };
    FakeBoxConfig {
        keys: vec![k],
        driver: "silhouette-gpgl",
        ..FakeBoxConfig::default()
    }
}

fn open(fb: &FakeBox) -> (Connection, Hello) {
    Connection::open(fb.addr(), &creds(), T).unwrap()
}

fn hold(conn: &Connection) {
    conn.request(
        Request::Hold {
            job_id: "job-1".into(),
            job_name: "Test job".into(),
            holder_id: HOLDER_ID.into(),
            holder_name: "Run tests".into(),
            take_over: false,
        },
        T,
    )
    .unwrap();
}

/// A small, fast pseudo-random generator (xorshift64), so the runs are the
/// same on every test run without a dependency.
struct Rng(u64);

impl Rng {
    fn next(&mut self) -> u64 {
        let mut x = self.0;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        self.0 = x;
        x
    }

    fn below(&mut self, n: u64) -> u64 {
        self.next() % n
    }
}

/// How the coordinates of a generated job move.
#[derive(Clone, Copy)]
enum Coords {
    /// Small steps, like the outline of a real shape.
    Walk,
    /// Anywhere on the mat, so the job packs badly.
    Jump,
}

/// A GPGL job of about `len` bytes: `ESC 0x04` first, some settings, then
/// moves and draws, and `H` with ETX at the end.
fn gpgl_job(len: usize, seed: u64, coords: Coords) -> Vec<u8> {
    let mut rng = Rng(seed);
    let mut run = b"\x1b\x04FN0\x03TB50,0\x03FX10,0\x03!5,0\x03FC18\x03".to_vec();
    let (mut y, mut x) = (1000i64, 1000i64);
    while run.len() + 2 < len {
        match coords {
            Coords::Walk => {
                y = (y + rng.below(81) as i64 - 40).clamp(0, 6000);
                x = (x + rng.below(81) as i64 - 40).clamp(0, 6000);
            }
            Coords::Jump => {
                y = rng.below(100_000) as i64;
                x = rng.below(100_000) as i64;
            }
        }
        let cmd = match rng.below(8) {
            0 => format!("M{y},{x}\x03"),
            1 => format!(
                "BZ1,{y},{x},{},{},{},{},{},{}\x03",
                y + 3,
                x + 5,
                y + 9,
                x + 2,
                y + 12,
                x + 7
            ),
            _ => format!("D{y},{x}\x03"),
        };
        run.extend_from_slice(cmd.as_bytes());
    }
    run.extend_from_slice(b"H\x03");
    run
}

fn sender(hello: &Hello, run_id: &str, bytes: &[u8]) -> RunSender {
    let spec = RunSpec {
        run_id: run_id.into(),
        name: format!("Run {run_id}"),
        bytes,
    };
    RunSender::prepare(&spec, hello).unwrap()
}

/// A sender with a chosen raw chunk size, so a small run is streamed.
fn sender_with(hello: &Hello, run_id: &str, bytes: &[u8], chunk_max: usize) -> RunSender {
    let framing: Framing = hello.driver.framing.parse().unwrap();
    let prepared =
        prepare_run(bytes, framing, chunk_max, hello.limits.slot_bytes as usize).unwrap();
    RunSender::new(prepared, run_id.into(), format!("Run {run_id}"))
}

fn pump_to_end(s: &mut RunSender, conn: &Connection) -> (StateMsg, Vec<Progress>) {
    let mut seen = Vec::new();
    let end = s.pump(conn, &mut |p| seen.push(p)).unwrap();
    (end, seen)
}

#[test]
fn whole_run_arrives_byte_for_byte() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(20_000, 1, Coords::Walk);
    let mut s = sender(&hello, "run-1", &run);
    assert!(!s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    assert_eq!(fb.state().state, State::Loaded);
    s.start(&conn).unwrap();
    let (end, _) = pump_to_end(&mut s, &conn);
    assert_eq!(end.state, State::Done);
    assert_eq!(end.run_id.as_deref(), Some("run-1"));
    assert_eq!(fb.received(), run);
    assert_eq!(fb.duplicates(), 0);
}

#[test]
fn streamed_50_mb_run_arrives() {
    let fb = FakeBox::start(config()).unwrap();
    fb.set_speed(u64::MAX);
    let (conn, hello) = open(&fb);
    assert_eq!(hello.limits.chunk_max_bytes, 8 * 1024 * 1024);
    let run = gpgl_job(50 * 1024 * 1024, 2, Coords::Walk);
    // Time what the client and the box do, not making up the test job.
    let t0 = Instant::now();
    assert!(run.starts_with(b"\x1b\x04"));
    assert!(run.ends_with(b"H\x03"));
    let mut s = sender(&hello, "run-50", &run);
    assert!(s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    let mut total = 0;
    let mut sent = 0;
    let end = s
        .pump(&conn, &mut |p| {
            if let Progress::Uploading {
                chunks_sent,
                chunks_total,
            } = p
            {
                sent = chunks_sent;
                total = chunks_total;
            }
        })
        .unwrap();
    assert_eq!(end.state, State::Done);
    assert!(total >= 7, "only {total} chunks");
    assert_eq!(sent, total);
    assert_eq!(end.chunks_total, total);
    assert!(fb.received() == run, "the box got other bytes");
    assert_eq!(fb.duplicates(), 0);
    let took = t0.elapsed();
    eprintln!("50 MiB run: {total} chunks in {took:?}");
    assert!(took < Duration::from_secs(60), "took {took:?}");
}

#[test]
fn resume_after_disconnect() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(40_000, 3, Coords::Walk);
    let mut s = sender_with(&hello, "run-r", &run, 4_000);
    assert!(s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    // Nobody answers want, so the box plots two chunks and stalls.
    assert!(fb.wait_state(State::Stalled, T));
    fb.drop_connections();
    let err = s.pump(&conn, &mut |_| {}).unwrap_err();
    assert_eq!(err, ClientError::Disconnected);
    drop(conn);

    // Same key, new connection. Chunks need no hold.
    let (conn2, _) = open(&fb);
    s.resume_on(&conn2).unwrap();
    let (end, _) = pump_to_end(&mut s, &conn2);
    assert_eq!(end.state, State::Done);
    assert_eq!(fb.received(), run);
    assert_eq!(fb.duplicates(), 0);
}

#[test]
fn resume_after_drop_mid_chunk() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    // Badly packing commands, so each chunk needs more than one data frame.
    let run = gpgl_job(1_500_000, 4, Coords::Jump);
    let mut s = sender_with(&hello, "run-m", &run, 300_000);
    assert!(s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    // The next chunk (2, asked for with want) is cut after its first frame.
    fb.drop_after_data_frames(1);
    let err = s.pump(&conn, &mut |_| {}).unwrap_err();
    assert_eq!(err, ClientError::Disconnected);
    drop(conn);

    let (conn2, _) = open(&fb);
    s.resume_on(&conn2).unwrap();
    let (end, _) = pump_to_end(&mut s, &conn2);
    assert_eq!(end.state, State::Done);
    assert_eq!(fb.received(), run);
    // The cut chunk was not stored, so sending it again is no duplicate.
    assert_eq!(fb.duplicates(), 0);
}

#[test]
fn chunk_larger_than_one_frame() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(500_000, 5, Coords::Jump);
    let mut s = sender(&hello, "run-f", &run);
    assert!(!s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    let frames = fb.last_chunk_frames();
    assert!(frames.len() > 1, "frames: {frames:?}");
    let packed: usize = frames.iter().sum();
    assert!(packed >= 150_000, "packed {packed} bytes");
    s.start(&conn).unwrap();
    let (end, _) = pump_to_end(&mut s, &conn);
    assert_eq!(end.state, State::Done);
    assert_eq!(fb.received(), run);
}

#[test]
fn run_id_mismatch_on_resume_is_an_error() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(20_000, 6, Coords::Walk);
    let mut a = sender(&hello, "run-a", &run);
    hold(&conn);
    a.load(&conn).unwrap();

    let mut b = sender(&hello, "run-b", &run);
    let err = b.resume_on(&conn).unwrap_err();
    assert!(matches!(err, ClientError::Protocol(_)), "{err:?}");
}

#[test]
fn pump_returns_when_the_run_ended_while_away() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(20_000, 7, Coords::Walk);
    let mut s = sender(&hello, "run-w", &run);
    hold(&conn);
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    assert!(fb.wait_state(State::Done, T));
    drop(conn);

    // No state change comes any more; pump must still return.
    let (conn2, _) = open(&fb);
    s.resume_on(&conn2).unwrap();
    let (end, seen) = pump_to_end(&mut s, &conn2);
    assert_eq!(end.state, State::Done);
    assert!(matches!(seen.last(), Some(Progress::State(m)) if m.state == State::Done));
}

#[test]
fn pump_returns_when_the_loaded_run_is_dropped() {
    let fb = FakeBox::start(FakeBoxConfig {
        load_timeout: Duration::from_millis(200),
        ..config()
    })
    .unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(20_000, 8, Coords::Walk);
    let mut s = sender(&hello, "run-n", &run);
    hold(&conn);
    s.load(&conn).unwrap();
    // Never started: the box drops it after the load timeout.
    let (end, _) = pump_to_end(&mut s, &conn);
    assert_eq!(end.state, State::Idle);
    assert_eq!(end.reason.as_deref(), Some("not started"));
}

/// Run `f`; if it has not finished after `after`, call `rescue` so a test
/// that would hang fails instead.
fn with_watchdog<R>(after: Duration, rescue: impl FnOnce() + Send, f: impl FnOnce() -> R) -> R {
    let (done_tx, done_rx) = mpsc::channel::<()>();
    thread::scope(|scope| {
        scope.spawn(move || {
            if done_rx.recv_timeout(after).is_err() {
                rescue();
            }
        });
        let r = f();
        drop(done_tx);
        r
    })
}

#[test]
fn pump_passes_events_to_the_caller() {
    let fb = FakeBox::start(config()).unwrap();
    fb.set_plotter_ready(false);
    let (conn, hello) = open(&fb);
    let run = gpgl_job(20_000, 9, Coords::Walk);
    let mut s = sender(&hello, "run-e", &run);
    hold(&conn);
    conn.request(
        Request::Waiting {
            wait_id: Some("w-1".into()),
            job: "Test job".into(),
            step: "Check the cut".into(),
            actions: vec!["continue".into()],
        },
        T,
    )
    .unwrap();
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();

    let mut events: Vec<Event> = Vec::new();
    let end = with_watchdog(
        Duration::from_secs(10),
        || fb.set_plotter_ready(true),
        || {
            s.pump(&conn, &mut |p| match p {
                // The run waits in sent; the person presses the button.
                Progress::State(m) if m.state == State::Sent => fb.press(),
                Progress::Event(e) => {
                    events.push(e);
                    conn.request(
                        Request::MachineStopped {
                            run_id: "run-e".into(),
                        },
                        T,
                    )
                    .unwrap();
                }
                _ => {}
            })
            .unwrap()
        },
    );
    assert_eq!(end.state, State::Done);
    assert_eq!(events.len(), 1, "events: {events:?}");
    assert_eq!(events[0].wait_id, "w-1");
    assert_eq!(events[0].source, "button");
}

#[test]
fn pump_after_a_chunk_timeout_does_not_hang() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(40_000, 10, Coords::Walk);
    let mut s = sender_with(&hello, "run-t", &run, 4_000);
    assert!(s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    // The answer to the next chunk comes only after the next request.
    s.set_request_timeout(Duration::from_millis(300));
    fb.hold_next_answer();
    let err = s.pump(&conn, &mut |_| {}).unwrap_err();
    assert_eq!(err, ClientError::Timeout);
    assert!(fb.wait_answer_held(T));

    // The link is still up. The box asked for that chunk once and will not
    // ask again, so pump must find its place by itself.
    s.set_request_timeout(T);
    let end = with_watchdog(
        Duration::from_secs(10),
        || fb.drop_connections(),
        || s.pump(&conn, &mut |_| {}),
    )
    .unwrap();
    assert_eq!(end.state, State::Done);
    assert_eq!(fb.received(), run);
    assert_eq!(fb.duplicates(), 0);
}

#[test]
fn pump_after_a_failed_resume_does_not_hang() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(40_000, 11, Coords::Walk);
    let mut s = sender_with(&hello, "run-q", &run, 4_000);
    hold(&conn);
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    assert!(fb.wait_state(State::Stalled, T));
    // The want for the next chunk went to this connection; nobody answers.
    fb.drop_connections();
    drop(conn);

    let (conn2, _) = open(&fb);
    // The answer to resume's state request comes too late.
    s.set_request_timeout(Duration::from_millis(300));
    fb.hold_next_answer();
    assert_eq!(s.resume_on(&conn2).unwrap_err(), ClientError::Timeout);
    assert!(fb.wait_answer_held(T));

    // The box will not ask for the missing chunk again, so pump must find its
    // place by itself.
    s.set_request_timeout(T);
    let end = with_watchdog(
        Duration::from_secs(10),
        || fb.drop_connections(),
        || s.pump(&conn2, &mut |_| {}),
    )
    .unwrap();
    assert_eq!(end.state, State::Done);
    assert_eq!(fb.received(), run);
    assert_eq!(fb.duplicates(), 0);
}

#[test]
fn start_answer_lost_then_reconnect_does_not_hang() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(40_000, 12, Coords::Walk);
    let mut s = sender_with(&hello, "run-z", &run, 4_000);
    assert!(s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    // The start works on the box, but its answer comes too late.
    s.set_request_timeout(Duration::from_millis(300));
    fb.hold_next_answer();
    assert_eq!(s.start(&conn).unwrap_err(), ClientError::Timeout);
    // The box sent want for chunk 2 to this connection; nobody answers it.
    assert!(fb.wait_state(State::Stalled, T));
    fb.drop_connections();
    drop(conn);

    let (conn2, _) = open(&fb);
    hold(&conn2);
    s.set_request_timeout(T);
    // A second start has no effect. The box will not ask for chunk 2 again.
    s.start(&conn2).unwrap();
    let end = with_watchdog(
        Duration::from_secs(10),
        || fb.drop_connections(),
        || s.pump(&conn2, &mut |_| {}),
    )
    .unwrap();
    assert_eq!(end.state, State::Done);
    assert_eq!(fb.received(), run);
}

#[test]
fn resume_after_reconnect_does_not_hang() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(40_000, 13, Coords::Walk);
    let mut s = sender_with(&hello, "run-r", &run, 4_000);
    assert!(s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    // The box sent want for chunk 2 to this connection; nobody answers it.
    assert!(fb.wait_state(State::Stalled, T));
    conn.request(
        Request::Pause {
            run_id: "run-r".into(),
        },
        T,
    )
    .unwrap();
    assert!(fb.wait_state(State::Paused, T));
    fb.drop_connections();
    drop(conn);

    let (conn2, _) = open(&fb);
    hold(&conn2);
    conn2
        .request(
            Request::Resume {
                run_id: "run-r".into(),
            },
            T,
        )
        .unwrap();
    let end = with_watchdog(
        Duration::from_secs(10),
        || fb.drop_connections(),
        || s.pump(&conn2, &mut |_| {}),
    )
    .unwrap();
    assert_eq!(end.state, State::Done);
    assert_eq!(fb.received(), run);
}

#[test]
fn pump_returns_the_state_when_the_box_has_another_run() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(20_000, 14, Coords::Walk);
    let mut a = sender(&hello, "run-a", &run);
    hold(&conn);
    a.load(&conn).unwrap();

    let mut b = sender(&hello, "run-b", &run);
    let end = with_watchdog(
        Duration::from_secs(10),
        || fb.drop_connections(),
        || b.pump(&conn, &mut |_| {}),
    )
    .unwrap();
    assert_eq!(end.run_id.as_deref(), Some("run-a"));
}

#[test]
fn pump_reports_states_in_order() {
    let fb = FakeBox::start(config()).unwrap();
    let (conn, hello) = open(&fb);
    let run = gpgl_job(40_000, 15, Coords::Walk);
    let mut s = sender_with(&hello, "run-o", &run, 4_000);
    assert!(s.is_streamed());
    hold(&conn);
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    let (end, seen) = pump_to_end(&mut s, &conn);
    assert_eq!(end.state, State::Done);
    let states: Vec<State> = seen
        .iter()
        .filter_map(|p| match p {
            Progress::State(m) => Some(m.state),
            _ => None,
        })
        .collect();
    // A state the box left is never reported after a newer one.
    let first_running = states.iter().position(|s| *s == State::Running);
    let last_loaded = states.iter().rposition(|s| *s == State::Loaded);
    if let (Some(r), Some(l)) = (first_running, last_loaded) {
        assert!(l < r, "{states:?}");
    }
    assert_eq!(
        states.iter().filter(|s| **s == State::Done).count(),
        1,
        "{states:?}"
    );
}
