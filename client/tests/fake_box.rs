//! The fake box, driven through `Connection` like a real box.

use std::thread;
use std::time::{Duration, Instant};

use base64::Engine as _;
use base64::engine::general_purpose::STANDARD;
use maker_uplink_client::chunks::{Framing, PreparedRun, prepare_run};
use maker_uplink_client::fake_box::{FakeBox, FakeBoxConfig};
use maker_uplink_client::kem;
use maker_uplink_client::messages::{BoxMsg, ErrorCode, PairFailReason, Request, State};
use maker_uplink_client::wire::IntroStatus;
use maker_uplink_client::{ClientError, Connection, Credentials, PairedKey, pair, pair_with};
use serde_json::{Map, Value, json};

const T: Duration = Duration::from_secs(20);
const KEY_ID: [u8; 16] = [1; 16];
const KEY: [u8; 32] = [9; 32];
const OTHER_KEY_ID: [u8; 16] = [2; 16];
const OTHER_KEY: [u8; 32] = [8; 32];

fn paired(key_id: [u8; 16], key: [u8; 32]) -> PairedKey {
    PairedKey {
        box_id: "a1b2c3d4e5f6".into(),
        key_id,
        key,
    }
}

fn config() -> FakeBoxConfig {
    FakeBoxConfig {
        keys: vec![paired(KEY_ID, KEY), paired(OTHER_KEY_ID, OTHER_KEY)],
        ..FakeBoxConfig::default()
    }
}

fn open(fb: &FakeBox) -> Connection {
    Connection::open(fb.addr(), &Credentials::Key(paired(KEY_ID, KEY)), T)
        .unwrap()
        .0
}

fn open_other(fb: &FakeBox) -> Connection {
    Connection::open(
        fb.addr(),
        &Credentials::Key(paired(OTHER_KEY_ID, OTHER_KEY)),
        T,
    )
    .unwrap()
    .0
}

fn obj(v: Value) -> Map<String, Value> {
    v.as_object().unwrap().clone()
}

/// A GPGL-framed run of `n` commands, each ending with ETX.
fn gpgl_run(n: usize) -> Vec<u8> {
    let mut run = Vec::new();
    for i in 0..n {
        run.extend_from_slice(format!("M{},{}\x03D{},{}\x03", i, i * 2, i + 7, i * 3).as_bytes());
    }
    run
}

fn prepare(run: &[u8], chunk_max: usize) -> PreparedRun {
    prepare_run(run, Framing::Gpgl, chunk_max, 2 * 1024 * 1024).unwrap()
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn hold(conn: &Connection, holder_id: &str, name: &str) -> Result<Map<String, Value>, ClientError> {
    conn.request(
        Request::Hold {
            job_id: format!("job-{holder_id}"),
            job_name: format!("Job of {name}"),
            holder_id: holder_id.into(),
            holder_name: name.into(),
            take_over: false,
        },
        T,
    )
}

fn upload(
    conn: &Connection,
    run_id: &str,
    p: &PreparedRun,
) -> Result<Map<String, Value>, ClientError> {
    conn.request(
        Request::Upload {
            run_id: run_id.into(),
            name: "Test run".into(),
            kind: "stream".into(),
            size: p.size,
            sha256: hex(&p.sha256),
            chunks: p.chunks.len() as u32,
        },
        T,
    )
}

fn run_req(conn: &Connection, req: Request) -> Result<Map<String, Value>, ClientError> {
    conn.request(req, T)
}

fn start(run_id: &str) -> Request {
    Request::Start {
        run_id: run_id.into(),
    }
}

fn code(err: ClientError) -> ErrorCode {
    match err {
        ClientError::Box { code, .. } => code,
        other => panic!("not a box error: {other:?}"),
    }
}

/// Hold, upload and send the first chunks until the run is loaded.
fn load(conn: &Connection, run_id: &str, p: &PreparedRun) {
    hold(conn, "h1", "Desk").unwrap();
    upload(conn, run_id, p).unwrap();
    for c in p.chunks.iter().take(2) {
        assert!(!conn.send_chunk(run_id, c, T).unwrap());
    }
}

/// The state names of the state pushes, until `last` or the timeout.
fn states_until(conn: &Connection, last: State) -> Vec<State> {
    let deadline = Instant::now() + T;
    let mut seen = Vec::new();
    loop {
        let left = deadline.saturating_duration_since(Instant::now());
        match conn.pushes().recv_timeout(left) {
            Ok(BoxMsg::State(s)) => {
                if seen.last() != Some(&s.state) {
                    seen.push(s.state);
                }
                if s.state == last {
                    return seen;
                }
            }
            Ok(_) => {}
            Err(e) => panic!("no {last:?} push, saw {seen:?}: {e}"),
        }
    }
}

fn is_subsequence(want: &[State], seen: &[State]) -> bool {
    let mut it = seen.iter();
    want.iter().all(|w| it.any(|s| s == w))
}

#[test]
fn small_run_loads_then_runs_to_done() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    assert_eq!(p.chunks.len(), 2);
    load(&conn, "r1", &p);
    assert_eq!(fb.state().state, State::Loaded);
    run_req(&conn, start("r1")).unwrap();
    let seen = states_until(&conn, State::Done);
    assert!(
        is_subsequence(
            &[State::Loaded, State::Running, State::Sent, State::Done],
            &seen
        ),
        "{seen:?}"
    );
    assert_eq!(fb.received(), run);
    let state = fb.state();
    assert_eq!(state.bytes_sent, run.len() as u64);
    assert_eq!(state.bytes_total, run.len() as u64);
    assert_eq!(state.chunk_next, None);
    fb.stop();
}

#[test]
fn start_before_loaded_is_refused() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    conn.send_chunk("r1", &p.chunks[0], T).unwrap();
    assert_eq!(
        code(run_req(&conn, start("r1")).unwrap_err()),
        ErrorCode::State
    );
    assert_eq!(fb.state().state, State::Idle);
    assert_eq!(fb.state().chunk_next, Some(1));
    assert!(fb.received().is_empty());
}

#[test]
fn start_twice_has_no_second_effect() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    run_req(&conn, start("r1")).unwrap();
    assert!(fb.wait_state(State::Done, T));
    run_req(&conn, start("r1")).unwrap();
    assert_eq!(fb.received(), run);
    assert_eq!(fb.state().state, State::Done);
}

#[test]
fn loaded_run_times_out() {
    let fb = FakeBox::start(FakeBoxConfig {
        load_timeout: Duration::from_secs(1),
        ..config()
    })
    .unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    load(&conn, "r1", &p);
    assert_eq!(fb.state().state, State::Loaded);
    assert!(fb.wait_state(State::Idle, T));
    let state = fb.state();
    assert_eq!(state.reason.as_deref(), Some("not started"));
    assert_eq!(
        code(run_req(&conn, start("r1")).unwrap_err()),
        ErrorCode::State
    );
    assert!(fb.received().is_empty());
}

#[test]
fn streamed_run_wants_more_and_stalls() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 5 + 10);
    assert_eq!(p.chunks.len(), 5, "the run must give 5 chunks");
    fb.set_speed(0);
    load(&conn, "r1", &p);
    assert_eq!(fb.state().state, State::Loaded);
    assert_eq!(fb.state().chunk_next, Some(2));
    run_req(&conn, start("r1")).unwrap();
    assert_eq!(fb.state().state, State::Running);
    // Both slots are full, so the next chunk is refused until a slot is free.
    assert_eq!(
        code(conn.send_chunk("r1", &p.chunks[2], T).unwrap_err()),
        ErrorCode::State
    );

    fb.set_speed(u64::MAX);
    assert!(fb.wait_state(State::Stalled, T));
    // The client reads frames in order, so after this answer every push the
    // box sent before it is in the channel.
    run_req(&conn, Request::State).unwrap();
    let mut wants = Vec::new();
    while let Ok(msg) = conn.pushes().try_recv() {
        if let BoxMsg::Want { run_id, index } = msg {
            assert_eq!(run_id, "r1");
            wants.push(index);
        }
    }
    assert_eq!(wants, vec![2]);
    let state = fb.state();
    assert_eq!(state.chunk_next, Some(2));
    let first_two = p.chunks[1].raw.end;
    assert_eq!(fb.received(), run[..first_two]);
    assert_eq!(state.bytes_sent, first_two as u64);

    fb.set_speed(0);
    conn.send_chunk("r1", &p.chunks[2], T).unwrap();
    assert_eq!(fb.state().state, State::Running);

    fb.set_speed(u64::MAX);
    for c in &p.chunks[3..] {
        // Wait for the box to ask for each chunk.
        let deadline = Instant::now() + T;
        loop {
            match conn
                .pushes()
                .recv_timeout(deadline.saturating_duration_since(Instant::now()))
            {
                Ok(BoxMsg::Want { index, .. }) if index == c.index => break,
                Ok(_) => {}
                Err(e) => panic!("no want for chunk {}: {e}", c.index),
            }
        }
        conn.send_chunk("r1", c, T).unwrap();
    }
    assert!(fb.wait_state(State::Done, T));
    assert_eq!(fb.received(), run);
    assert_eq!(fb.duplicates(), 0);
}

#[test]
fn bad_chunk_hash_fails_the_run() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    let mut bad = p.chunks[0].clone();
    bad.sha256[0] ^= 0x01;
    assert_eq!(
        code(conn.send_chunk("r1", &bad, T).unwrap_err()),
        ErrorCode::ChunkCheck
    );
    let state = fb.state();
    assert_eq!(state.state, State::Idle);
    assert_eq!(state.reason.as_deref(), Some("chunk_check"));
    assert!(fb.received().is_empty());
}

#[test]
fn trailing_bytes_after_deflate_end_fail_the_chunk_check() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    let mut bad = p.chunks[0].clone();
    bad.packed.push(0);
    assert_eq!(
        code(conn.send_chunk("r1", &bad, T).unwrap_err()),
        ErrorCode::ChunkCheck
    );
    assert_eq!(fb.state().state, State::Idle);
    assert!(fb.received().is_empty());
}

#[test]
fn whole_run_hash_is_checked_at_the_last_chunk() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let mut p = prepare(&run, run.len() / 2 + 20);
    p.sha256[0] ^= 0x01;
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    conn.send_chunk("r1", &p.chunks[0], T).unwrap();
    assert_eq!(
        code(conn.send_chunk("r1", &p.chunks[1], T).unwrap_err()),
        ErrorCode::RunCheck
    );
    assert_eq!(fb.state().state, State::Idle);
    assert_eq!(fb.state().reason.as_deref(), Some("run_check"));
}

#[test]
fn duplicate_chunk_is_ignored() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    assert!(!conn.send_chunk("r1", &p.chunks[0], T).unwrap());
    assert!(conn.send_chunk("r1", &p.chunks[0], T).unwrap());
    assert_eq!(fb.duplicates(), 1);
    assert!(!conn.send_chunk("r1", &p.chunks[1], T).unwrap());
    run_req(&conn, start("r1")).unwrap();
    assert!(fb.wait_state(State::Done, T));
    // A chunk that was already sent to the plotter is a duplicate too.
    assert!(conn.send_chunk("r1", &p.chunks[1], T).unwrap());
    assert_eq!(fb.duplicates(), 2);
    assert_eq!(fb.received(), run);
}

#[test]
fn wrong_index_is_refused() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    assert_eq!(
        code(conn.send_chunk("r1", &p.chunks[1], T).unwrap_err()),
        ErrorCode::State
    );
    // The connection is still in step: the right chunk goes through.
    assert!(!conn.send_chunk("r1", &p.chunks[0], T).unwrap());
    assert_eq!(fb.state().chunk_next, Some(1));
    // A chunk of another run.
    assert_eq!(
        code(conn.send_chunk("r2", &p.chunks[1], T).unwrap_err()),
        ErrorCode::UnknownRun
    );
}

#[test]
fn second_app_cannot_start() {
    let fb = FakeBox::start(config()).unwrap();
    let a = open(&fb);
    let b = open_other(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_speed(0);
    load(&a, "r1", &p);
    run_req(&a, start("r1")).unwrap();

    match hold(&b, "h2", "Laptop").unwrap_err() {
        ClientError::Box {
            code: ErrorCode::Busy,
            holder: Some(h),
            ..
        } => {
            assert_eq!(h.holder_name, "Desk");
            assert_eq!(h.job_name, "Job of Desk");
            assert_eq!(h.job_id, "job-h1");
        }
        other => panic!("{other:?}"),
    }
    assert_eq!(
        code(run_req(&b, start("r1")).unwrap_err()),
        ErrorCode::State
    );
    assert_eq!(
        code(
            run_req(
                &b,
                Request::Resume {
                    run_id: "r1".into()
                }
            )
            .unwrap_err()
        ),
        ErrorCode::State
    );
    run_req(
        &b,
        Request::Stop {
            run_id: "r1".into(),
        },
    )
    .unwrap();
    assert_eq!(fb.state().state, State::Stopped);
}

#[test]
fn button_event_goes_to_holder_only() {
    let fb = FakeBox::start(config()).unwrap();
    let a = open(&fb);
    let b = open_other(&fb);
    hold(&a, "h1", "Desk").unwrap();
    run_req(
        &a,
        Request::Waiting {
            wait_id: Some("w-1".into()),
            job: "Cards".into(),
            step: "Load the mat".into(),
            actions: vec!["continue".into()],
        },
    )
    .unwrap();
    assert_eq!(fb.state().waiting.unwrap().wait_id.as_deref(), Some("w-1"));
    // Only the holder may set what the person should do.
    assert_eq!(
        code(
            run_req(
                &b,
                Request::Waiting {
                    wait_id: None,
                    job: "Other".into(),
                    step: String::new(),
                    actions: vec![],
                }
            )
            .unwrap_err()
        ),
        ErrorCode::NotHolder
    );

    fb.press();
    let deadline = Instant::now() + T;
    let event = loop {
        match a
            .pushes()
            .recv_timeout(deadline.saturating_duration_since(Instant::now()))
        {
            Ok(BoxMsg::Event(e)) => break e,
            Ok(_) => {}
            Err(e) => panic!("no event: {e}"),
        }
    };
    assert_eq!(event.source, "button");
    assert_eq!(event.action, "continue");
    assert_eq!(event.wait_id, "w-1");

    // The box pushes in order, so after this answer B would have the event.
    run_req(&b, Request::State).unwrap();
    while let Ok(msg) = b.pushes().try_recv() {
        assert!(!matches!(msg, BoxMsg::Event(_)), "B got {msg:?}");
    }
}

/// Run `pair` in a thread and press the button once the box waits for it.
fn pair_with_press(fb: &FakeBox, app_name: &str) -> Result<PairedKey, ClientError> {
    thread::scope(|s| {
        let addr = fb.addr();
        let handle = s.spawn(move || pair(addr, app_name, T));
        if fb.wait_pair_pending(T) {
            fb.press();
        }
        handle.join().unwrap()
    })
}

#[test]
fn pairing_stores_the_key() {
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    let key = pair_with_press(&fb, "Test app").unwrap();
    let keys = fb.keys();
    assert_eq!(keys.len(), 1);
    assert_eq!(keys[0].key_id, key.key_id);
    assert_eq!(keys[0].key, key.key);
    assert_eq!(keys[0].app_name, "Test app");
    // The window closed with the pairing.
    assert_eq!(
        Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap_err(),
        ClientError::Refused(IntroStatus::PairingClosed)
    );
}

#[test]
fn ninth_pairing_is_full() {
    let keys = (1..=8u8).map(|i| paired([i; 16], [i; 32])).collect();
    let fb = FakeBox::start(FakeBoxConfig {
        keys,
        ..FakeBoxConfig::default()
    })
    .unwrap();
    fb.open_pairing();
    assert_eq!(
        pair(fb.addr(), "Ninth", T).unwrap_err(),
        ClientError::PairFailed(PairFailReason::Full)
    );
    assert_eq!(fb.keys().len(), 8);
}

#[test]
fn pair_without_kem_is_refused() {
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    let (conn, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    // `state` works on a pairing connection.
    conn.request(Request::State, T).unwrap();
    let (ek, _) = kem::keygen([5; 64]);
    let no_kem = obj(json!({"type": "pair", "app_name": "Old app", "ek": STANDARD.encode(&ek)}));
    assert_eq!(
        code(conn.request_json(no_kem, T).unwrap_err()),
        ErrorCode::Kem
    );
    let other_kem = obj(
        json!({"type": "pair", "app_name": "Old app", "kem": "X25519",
                               "ek": STANDARD.encode(&ek)}),
    );
    assert_eq!(
        code(conn.request_json(other_kem, T).unwrap_err()),
        ErrorCode::Kem
    );
    assert!(!fb.wait_pair_pending(Duration::from_millis(50)));
    fb.press();
    conn.request(Request::State, T).unwrap();
    assert!(fb.keys().is_empty());
    while let Ok(msg) = conn.pushes().try_recv() {
        assert!(!matches!(msg, BoxMsg::Paired(_)), "{msg:?}");
    }
}

#[test]
fn pair_checks_fields_before_kem() {
    // As protocol.md says: a missing app_name, or a field of the wrong type,
    // gets bad_request before the kem checks.
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    let (conn, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    let (ek, _) = kem::keygen([5; 64]);
    let ek = STANDARD.encode(&ek);
    for msg in [
        json!({"type": "pair", "kem": "X", "ek": "AAAA"}),
        json!({"type": "pair", "app_name": "a", "kem": 1024, "ek": ek}),
        json!({"type": "pair", "app_name": "a", "kem": kem::KEM_NAME, "ek": 5}),
        json!({"type": "pair", "app_name": 7, "kem": kem::KEM_NAME, "ek": ek}),
    ] {
        assert_eq!(
            code(conn.request_json(obj(msg.clone()), T).unwrap_err()),
            ErrorCode::BadRequest,
            "{msg}"
        );
    }
    assert!(!fb.wait_pair_pending(Duration::from_millis(50)));
}

#[test]
fn pair_with_bad_ek_is_refused() {
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    let (conn, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    let (ek, _) = kem::keygen([5; 64]);
    let try_ek = |ek: &[u8]| {
        conn.request(
            Request::Pair {
                app_name: "Test app".into(),
                kem: kem::KEM_NAME.into(),
                ek: ek.to_vec(),
            },
            T,
        )
    };
    assert_eq!(code(try_ek(&ek[..100]).unwrap_err()), ErrorCode::Kem);
    // A coefficient of 4095 is not below q = 3329 (FIPS 203 modulus check).
    let mut bad = ek.clone();
    bad[0] = 0xff;
    bad[1] |= 0x0f;
    assert_eq!(code(try_ek(&bad).unwrap_err()), ErrorCode::Kem);
    fb.press();
    conn.request(Request::State, T).unwrap();
    assert!(fb.keys().is_empty());
}

#[test]
fn power_cycle_marks_interrupted() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_speed(0);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    fb.power_cycle();
    // The connection is gone.
    let deadline = Instant::now() + T;
    while conn.pushes().recv_deadline(deadline).is_ok() {}
    assert!(Instant::now() < deadline);
    let state = fb.state();
    assert_eq!(state.state, State::Failed);
    assert_eq!(state.reason.as_deref(), Some("interrupted"));
    assert_eq!(state.run_id.as_deref(), Some("r1"));
    // It never goes on by itself.
    fb.set_speed(u64::MAX);
    let again = open(&fb);
    let answer = again.request(Request::State, T).unwrap();
    assert_eq!(answer["state"]["state"], "failed");
    assert_eq!(answer["state"]["reason"], "interrupted");
    assert!(fb.received().is_empty());
}

#[test]
fn stop_sends_nothing_more() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 5 + 10);
    fb.set_speed(0);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    let stop = Request::Stop {
        run_id: "r1".into(),
    };
    run_req(&conn, stop.clone()).unwrap();
    run_req(&conn, stop).unwrap();
    assert_eq!(fb.state().state, State::Stopped);
    fb.set_speed(u64::MAX);
    // A negative check needs time: give the driver many ticks.
    thread::sleep(Duration::from_millis(100));
    assert!(fb.received().is_empty());
    assert_eq!(fb.state().state, State::Stopped);
    assert_eq!(fb.state().chunk_next, None);
    // A stopped run cannot be resumed or started again.
    assert_eq!(
        code(
            run_req(
                &conn,
                Request::Resume {
                    run_id: "r1".into()
                }
            )
            .unwrap_err()
        ),
        ErrorCode::State
    );
    run_req(&conn, start("r1")).unwrap();
    assert_eq!(fb.state().state, State::Stopped);
}

#[test]
fn press_pauses_a_running_run() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_speed(0);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    fb.press();
    assert_eq!(fb.state().state, State::Paused);
    fb.set_speed(u64::MAX);
    thread::sleep(Duration::from_millis(50));
    assert!(fb.received().is_empty());
    run_req(
        &conn,
        Request::Resume {
            run_id: "r1".into(),
        },
    )
    .unwrap();
    assert!(fb.wait_state(State::Done, T));
    assert_eq!(fb.received(), run);
}

#[test]
fn unknown_type_is_answered() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let err = conn
        .request_json(obj(json!({"type": "dance"})), T)
        .unwrap_err();
    assert_eq!(code(err), ErrorCode::UnknownType);
    conn.request(Request::State, T).unwrap();
}

#[test]
fn fifth_connection_is_busy() {
    let fb = FakeBox::start(config()).unwrap();
    let conns: Vec<_> = (0..4).map(|_| open(&fb)).collect();
    let err = Connection::open(fb.addr(), &Credentials::Key(paired(KEY_ID, KEY)), T).unwrap_err();
    assert_eq!(err, ClientError::Refused(IntroStatus::Busy));
    drop(conns);
    // Once they are gone, a new one fits.
    let deadline = Instant::now() + T;
    loop {
        match Connection::open(fb.addr(), &Credentials::Key(paired(KEY_ID, KEY)), T) {
            Ok(_) => break,
            Err(ClientError::Refused(IntroStatus::Busy)) if Instant::now() < deadline => {
                thread::sleep(Duration::from_millis(5));
            }
            Err(e) => panic!("{e:?}"),
        }
    }
}

#[test]
fn garbage_ends_only_that_connection() {
    use std::io::Write;
    let fb = FakeBox::start(config()).unwrap();
    let good = open(&fb);
    let mut raw = std::net::TcpStream::connect(fb.addr()).unwrap();
    raw.write_all(b"this is not an intro at all").unwrap();
    // A frame that does not decrypt after a good handshake is covered by the
    // client tests; here the box must just keep going.
    let mut buf = Vec::new();
    raw.set_read_timeout(Some(T)).unwrap();
    let _ = std::io::Read::read_to_end(&mut raw, &mut buf);
    good.request(Request::State, T).unwrap();
    let again = open(&fb);
    again.request(Request::State, T).unwrap();
}

#[test]
fn undecryptable_frame_ends_only_that_connection() {
    use maker_uplink_client::conn::NOISE_PARAMS;
    use maker_uplink_client::wire::{AppIntro, read_frame, write_frame};
    use std::io::{Read, Write};

    let fb = FakeBox::start(config()).unwrap();
    let good = open(&fb);
    // A correct intro and handshake by hand, then a frame of garbage.
    let mut raw = std::net::TcpStream::connect(fb.addr()).unwrap();
    raw.set_read_timeout(Some(T)).unwrap();
    let app = AppIntro {
        versions: vec![1],
        key_id: KEY_ID,
    }
    .encode();
    raw.write_all(&app).unwrap();
    let mut box_intro = [0u8; 8];
    raw.read_exact(&mut box_intro).unwrap();
    assert_eq!(box_intro[4], 0, "intro refused");
    let mut prologue = b"maker-uplink/1".to_vec();
    prologue.extend_from_slice(&app);
    prologue.extend_from_slice(&box_intro);
    let mut hs = snow::Builder::new(NOISE_PARAMS.parse().unwrap())
        .psk(0, &KEY)
        .unwrap()
        .prologue(&prologue)
        .unwrap()
        .build_initiator()
        .unwrap();
    let mut buf = vec![0u8; 65535];
    let n = hs.write_message(&[], &mut buf).unwrap();
    write_frame(&mut raw, &buf[..n]).unwrap();
    let msg2 = read_frame(&mut raw).unwrap();
    hs.read_message(&msg2, &mut buf).unwrap();
    let _hello = read_frame(&mut raw).unwrap();
    write_frame(&mut raw, &[0x55; 40]).unwrap();
    // The box closes this connection.
    let mut rest = Vec::new();
    let _ = raw.read_to_end(&mut rest);
    assert!(rest.is_empty(), "the box sent {} bytes", rest.len());
    // The other connection and the box go on.
    good.request(Request::State, T).unwrap();
    open(&fb).request(Request::State, T).unwrap();
}

/// Bytes that do not pack, without ESC and ETX, then ETX.
fn noise_run(len: usize) -> Vec<u8> {
    let mut x = 0x2545_f491_u32;
    let mut run: Vec<u8> = (0..len)
        .map(|_| {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            // No `F` and no `T`, so no command starts with `FB` or `TB72`.
            match (x % 251) as u8 + 4 {
                b'F' | b'T' => b'G',
                b => b,
            }
        })
        .collect();
    // A box takes commands of at most 64 KiB: an ETX after every 1000 bytes.
    for at in (1000..run.len()).step_by(1000).rev() {
        run.insert(at, 0x03);
    }
    run.push(0x03);
    run
}

#[test]
fn drop_after_data_frames_loses_the_chunk() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = noise_run(200_000);
    let p = prepare(&run, 8 * 1024 * 1024);
    assert!(p.chunks[0].packed.len() > 3 * 65518);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    fb.drop_after_data_frames(2);
    assert_eq!(
        conn.send_chunk("r1", &p.chunks[0], T).unwrap_err(),
        ClientError::Disconnected
    );
    assert_eq!(fb.state().chunk_next, Some(0));
    // After a reconnect the same holder goes on from chunk_next.
    let again = open(&fb);
    hold(&again, "h1", "Desk").unwrap();
    assert!(!again.send_chunk("r1", &p.chunks[0], T).unwrap());
    assert_eq!(fb.duplicates(), 0);
    assert_eq!(fb.state().state, State::Loaded);
    run_req(&again, start("r1")).unwrap();
    assert!(fb.wait_state(State::Done, T));
    assert_eq!(fb.received(), run);
}

#[test]
fn unplug_during_a_run_fails_it() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_speed(0);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    fb.plug_machine(false);
    assert_eq!(fb.state().state, State::Failed);
    assert_eq!(fb.state().reason.as_deref(), Some("unplugged"));
    fb.plug_machine(true);
    // The plug alone is not enough: the person confirms the reset.
    assert_eq!(fb.state().state, State::Failed);
    run_req(&conn, reset_done("r1")).unwrap();
    assert_eq!(fb.state().state, State::Idle);
    fb.plug_machine(false);
    assert_eq!(fb.state().state, State::NoMachine);
    let (_, hello) =
        Connection::open(fb.addr(), &Credentials::Key(paired(KEY_ID, KEY)), T).unwrap();
    assert!(!hello.machine.connected);
    assert_eq!(hello.state.state, State::NoMachine);
}

#[test]
fn wiped_keys_are_unknown() {
    let fb = FakeBox::start(config()).unwrap();
    open(&fb).close();
    fb.wipe_keys();
    assert!(fb.keys().is_empty());
    assert_eq!(
        Connection::open(fb.addr(), &Credentials::Key(paired(KEY_ID, KEY)), T).unwrap_err(),
        ClientError::Refused(IntroStatus::UnknownKey)
    );
}

#[test]
fn wipe_closes_keyed_connections() {
    // A wipe takes access away: no session with a removed key goes on.
    let fb = FakeBox::start(config()).unwrap();
    let keyed = open(&fb);
    let other = open_other(&fb);
    fb.open_pairing();
    let (pairing, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    fb.wipe_keys();
    assert_eq!(
        keyed.request(Request::State, T).unwrap_err(),
        ClientError::Disconnected
    );
    assert_eq!(
        other.request(Request::State, T).unwrap_err(),
        ClientError::Disconnected
    );
    // The window closed, so the pairing connection closes too.
    assert!(closed_soon(&pairing));
    // A new window pairs as usual.
    fb.open_pairing();
    pair_with_press(&fb, "Next app").unwrap();
    assert_eq!(fb.keys().len(), 1);
}

/// The box closed this connection (within the test timeout).
fn closed_soon(conn: &Connection) -> bool {
    wait_until(T, || {
        matches!(
            conn.request(Request::State, Duration::from_secs(1)),
            Err(ClientError::Disconnected)
        )
    })
}

/// The next pairing push on this connection.
fn next_pair_push(conn: &Connection) -> Option<BoxMsg> {
    while let Ok(msg) = conn.pushes().recv_timeout(T) {
        if matches!(msg, BoxMsg::Paired(_) | BoxMsg::PairFailed { .. }) {
            return Some(msg);
        }
    }
    None
}

fn send_pair(conn: &Connection, seed: u8) {
    let (ek, _) = kem::keygen([seed; 64]);
    conn.request(
        Request::Pair {
            app_name: "Test app".into(),
            kem: kem::KEM_NAME.into(),
            ek,
        },
        T,
    )
    .unwrap();
}

#[test]
fn pairing_connection_closes_after_paired() {
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    let (conn, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    send_pair(&conn, 5);
    assert!(fb.wait_pair_pending(T));
    fb.press();
    assert!(matches!(next_pair_push(&conn), Some(BoxMsg::Paired(_))));
    assert!(closed_soon(&conn));
    assert_eq!(fb.keys().len(), 1);
}

#[test]
fn pairing_connection_closes_after_pair_failed_full() {
    let keys = (1..=8u8).map(|i| paired([i; 16], [i; 32])).collect();
    let fb = FakeBox::start(FakeBoxConfig {
        keys,
        ..FakeBoxConfig::default()
    })
    .unwrap();
    fb.open_pairing();
    let (conn, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    send_pair(&conn, 5);
    assert!(matches!(
        next_pair_push(&conn),
        Some(BoxMsg::PairFailed {
            reason: PairFailReason::Full
        })
    ));
    assert!(closed_soon(&conn));
}

#[test]
fn window_end_closes_the_pairing_connection() {
    let fb = FakeBox::start(FakeBoxConfig {
        pairing_window: Duration::from_millis(300),
        ..FakeBoxConfig::default()
    })
    .unwrap();
    // Without a pair.
    fb.open_pairing();
    let (idle, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    assert!(closed_soon(&idle));
    // With a pair that waits: pair_failed with timeout, then the close.
    fb.open_pairing();
    let (waiting, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    send_pair(&waiting, 6);
    assert!(matches!(
        next_pair_push(&waiting),
        Some(BoxMsg::PairFailed {
            reason: PairFailReason::Timeout
        })
    ));
    assert!(closed_soon(&waiting));
}

#[test]
fn wipe_drops_waiting_pair_and_closes_window() {
    // A pair sent before the wipe must not get a key after it.
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    let (conn, _) = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap();
    let (ek, _) = kem::keygen([5; 64]);
    conn.request(
        Request::Pair {
            app_name: "Test app".into(),
            kem: kem::KEM_NAME.into(),
            ek,
        },
        T,
    )
    .unwrap();
    assert!(fb.wait_pair_pending(T));
    fb.wipe_keys();
    assert!(!fb.wait_pair_pending(Duration::from_millis(50)));
    let mut failed = None;
    while let Ok(msg) = conn.pushes().recv_timeout(T) {
        if let BoxMsg::PairFailed { reason } = msg {
            failed = Some(reason);
            break;
        }
    }
    assert_eq!(failed, Some(PairFailReason::Closed));
    // The connection closes after the pair_failed.
    assert!(closed_soon(&conn));
    fb.press();
    assert!(fb.keys().is_empty());
    assert_eq!(
        Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap_err(),
        ClientError::Refused(IntroStatus::PairingClosed)
    );
    // A new pairing connection works in the next window.
    fb.open_pairing();
    pair_with_press(&fb, "Next app").unwrap();
    assert_eq!(fb.keys().len(), 1);
}

#[test]
fn unpair_closes_every_connection_with_that_key() {
    let fb = FakeBox::start(config()).unwrap();
    let first = open(&fb);
    let second = open(&fb);
    let other = open_other(&fb);
    first.request(Request::Unpair, T).unwrap();
    assert_eq!(
        second.request(Request::State, T).unwrap_err(),
        ClientError::Disconnected
    );
    other.request(Request::State, T).unwrap();
}

#[test]
fn reconnect_without_hold_gets_want() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 5 + 10);
    assert_eq!(p.chunks.len(), 5);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    assert!(fb.wait_state(State::Stalled, T));
    fb.drop_connections();

    // A new connection with the same key, no hold: state, then chunk_next.
    let again = open(&fb);
    let answer = again.request(Request::State, T).unwrap();
    assert_eq!(answer["state"]["state"], "stalled");
    let mut next = answer["state"]["chunk_next"].as_u64().unwrap() as usize;
    assert_eq!(next, 2);
    while next < p.chunks.len() {
        assert!(!again.send_chunk("r1", &p.chunks[next], T).unwrap());
        next += 1;
        if next == p.chunks.len() {
            break;
        }
        let deadline = Instant::now() + T;
        loop {
            match again
                .pushes()
                .recv_timeout(deadline.saturating_duration_since(Instant::now()))
            {
                Ok(BoxMsg::Want { index, .. }) if index as usize == next => break,
                Ok(_) => {}
                Err(e) => panic!("no want for chunk {next}: {e}"),
            }
        }
    }
    assert!(fb.wait_state(State::Done, T));
    assert_eq!(fb.received(), run);
    assert_eq!(fb.duplicates(), 0);
}

#[test]
fn finite_speed_finishes() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(10);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_speed(400);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    assert!(fb.wait_state(State::Done, T));
    assert_eq!(fb.received(), run);
}

fn reset_done(run_id: &str) -> Request {
    Request::ResetDone {
        run_id: run_id.into(),
    }
}

fn machine_stopped(run_id: &str) -> Request {
    Request::MachineStopped {
        run_id: run_id.into(),
    }
}

#[test]
fn reset_needs_replug_and_confirm() {
    let fb = FakeBox::start(config()).unwrap();
    let a = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_speed(0);
    load(&a, "r1", &p);
    run_req(&a, start("r1")).unwrap();
    run_req(
        &a,
        Request::Stop {
            run_id: "r1".into(),
        },
    )
    .unwrap();
    assert_eq!(fb.state().state, State::Stopped);
    fb.plug_machine(false);
    fb.plug_machine(true);
    assert_eq!(fb.state().state, State::Stopped);
    // Any connection may confirm, no hold needed.
    let b = open_other(&fb);
    run_req(&b, reset_done("r1")).unwrap();
    let state = fb.state();
    assert_eq!(state.state, State::Idle);
    assert_eq!(state.reason, None);
    // A repeat has no second effect.
    run_req(&b, reset_done("r1")).unwrap();
    assert_eq!(fb.state().state, State::Idle);
    // The box takes a new run.
    upload(&a, "r2", &p).unwrap();
}

#[test]
fn reset_without_replug_is_refused() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    // A started run that was stopped. Reset needs a replug first.
    fb.set_speed(0);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    run_req(
        &conn,
        Request::Stop {
            run_id: "r1".into(),
        },
    )
    .unwrap();
    assert_eq!(fb.state().state, State::Stopped);
    match run_req(&conn, reset_done("r1")).unwrap_err() {
        ClientError::Box {
            code: ErrorCode::State,
            message,
            ..
        } => assert_eq!(
            message,
            "Unplug the plotter, reset it with its own button and plug it in again first."
        ),
        other => panic!("{other:?}"),
    }
    // Unplugged but not plugged in again: still refused.
    fb.plug_machine(false);
    assert_eq!(
        code(run_req(&conn, reset_done("r1")).unwrap_err()),
        ErrorCode::State
    );
    fb.plug_machine(true);
    assert_eq!(fb.state().state, State::Stopped);
    // Another run id is not this run.
    assert_eq!(
        code(run_req(&conn, reset_done("r9")).unwrap_err()),
        ErrorCode::UnknownRun
    );
    run_req(&conn, reset_done("r1")).unwrap();
    assert_eq!(fb.state().state, State::Idle);
}

#[test]
fn machine_stopped_finishes_a_sent_run() {
    let fb = FakeBox::start(config()).unwrap();
    let a = open(&fb);
    let b = open_other(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    // The test plotter does not say it is ready, so the run stays in sent.
    fb.set_plotter_ready(false);
    fb.set_speed(0);
    load(&a, "r1", &p);
    run_req(&a, start("r1")).unwrap();
    assert_eq!(
        code(run_req(&b, machine_stopped("r1")).unwrap_err()),
        ErrorCode::State
    );
    fb.set_speed(u64::MAX);
    assert!(fb.wait_state(State::Sent, T));
    assert_eq!(fb.received(), run);
    // Any connection may say it, no hold needed.
    run_req(&b, machine_stopped("r1")).unwrap();
    assert_eq!(fb.state().state, State::Done);
    run_req(&b, machine_stopped("r1")).unwrap();
    assert_eq!(fb.state().state, State::Done);
}

#[test]
fn plotter_ready_finishes_a_sent_run() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_plotter_ready(false);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    assert!(fb.wait_state(State::Sent, T));
    fb.set_plotter_ready(true);
    assert!(fb.wait_state(State::Done, T));
}

/// Wait until the plotter took at least `n` bytes.
fn wait_received(fb: &FakeBox, n: usize) {
    let deadline = Instant::now() + T;
    while fb.received().len() < n {
        assert!(Instant::now() < deadline, "the plotter took no {n} bytes");
        thread::sleep(Duration::from_millis(2));
    }
}

#[test]
fn reconnect_needs_hold_again_for_start_but_not_for_chunks() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 5 + 10);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    conn.send_chunk("r1", &p.chunks[0], T).unwrap();
    fb.drop_connections();

    let again = open(&fb);
    // The hold lasts across the disconnect: another holder is busy.
    assert_eq!(
        code(hold(&open_other(&fb), "h2", "Laptop").unwrap_err()),
        ErrorCode::Busy
    );
    // Chunks and state need no hold.
    again.request(Request::State, T).unwrap();
    assert!(!again.send_chunk("r1", &p.chunks[1], T).unwrap());
    assert_eq!(fb.state().state, State::Loaded);
    // Start, waiting and upload need the hold on this connection.
    assert_eq!(
        code(run_req(&again, start("r1")).unwrap_err()),
        ErrorCode::State
    );
    let wait = Request::Waiting {
        wait_id: Some("w-1".into()),
        job: "Cards".into(),
        step: "Load the mat".into(),
        actions: vec!["continue".into()],
    };
    assert_eq!(
        code(run_req(&again, wait.clone()).unwrap_err()),
        ErrorCode::NotHolder
    );
    assert_eq!(code(upload(&again, "r2", &p).unwrap_err()), ErrorCode::Busy);
    // The same holder_id takes it again.
    hold(&again, "h1", "Desk").unwrap();
    run_req(&again, wait).unwrap();
    fb.set_speed(0);
    run_req(&again, start("r1")).unwrap();
    assert_eq!(fb.state().state, State::Running);
}

#[test]
fn failed_check_while_loading_goes_to_idle() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    let mut bad = p.chunks[0].clone();
    bad.sha256[0] ^= 0x01;
    assert_eq!(
        code(conn.send_chunk("r1", &bad, T).unwrap_err()),
        ErrorCode::ChunkCheck
    );
    let state = fb.state();
    assert_eq!(state.state, State::Idle);
    assert_eq!(state.reason.as_deref(), Some("chunk_check"));
    assert_eq!(state.chunk_next, None);
    // No replug and no reset_done: a new upload works at once.
    upload(&conn, "r2", &p).unwrap();

    // A whole-run hash that does not match, at the last chunk of a loading run.
    let mut wrong = p.clone();
    wrong.sha256[0] ^= 0x01;
    upload(&conn, "r3", &wrong).unwrap();
    conn.send_chunk("r3", &wrong.chunks[0], T).unwrap();
    assert_eq!(
        code(conn.send_chunk("r3", &wrong.chunks[1], T).unwrap_err()),
        ErrorCode::RunCheck
    );
    assert_eq!(fb.state().state, State::Idle);
    assert_eq!(fb.state().reason.as_deref(), Some("run_check"));
    assert!(fb.received().is_empty());
}

#[test]
fn power_cycle_keeps_the_hold() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    hold(&conn, "h1", "Desk").unwrap();
    fb.power_cycle();
    // The hold is in flash: another holder is busy, the holder holds again.
    assert_eq!(
        code(hold(&open_other(&fb), "h2", "Laptop").unwrap_err()),
        ErrorCode::Busy
    );
    hold(&open(&fb), "h1", "Desk").unwrap();
}

#[test]
fn power_cycle_while_loading_is_idle() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    load(&conn, "r1", &p);
    fb.power_cycle();
    let state = fb.state();
    assert_eq!(state.state, State::Idle);
    assert_eq!(state.reason.as_deref(), Some("interrupted"));
}

#[test]
fn reset_done_after_a_timeout_is_refused() {
    let fb = FakeBox::start(FakeBoxConfig {
        load_timeout: Duration::from_millis(100),
        ..config()
    })
    .unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    load(&conn, "r1", &p);
    assert!(fb.wait_state(State::Idle, T));
    assert_eq!(
        code(run_req(&conn, reset_done("r1")).unwrap_err()),
        ErrorCode::State
    );
}

#[test]
fn progress_pushes_are_rate_limited() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(250);
    let p = prepare(&run, run.len() / 2 + 20);
    // About 1.5 s of plotting.
    fb.set_speed(run.len() as u64 * 2 / 3);
    load(&conn, "r1", &p);
    let begin = Instant::now();
    run_req(&conn, start("r1")).unwrap();
    let mut progress = 0;
    let deadline = Instant::now() + T;
    loop {
        match conn.pushes().recv_deadline(deadline) {
            Ok(BoxMsg::State(s)) if s.state == State::Running => progress += 1,
            Ok(BoxMsg::State(s)) if s.state == State::Done => break,
            Ok(_) => {}
            Err(e) => panic!("no done: {e}"),
        }
    }
    let secs = begin.elapsed().as_secs_f64();
    // At most 4 a second (plus the push for the change to running), and some.
    let most = (secs * 4.0).ceil() as usize + 2;
    assert!(
        progress >= 3 && progress <= most,
        "{progress} pushes in {secs:.2} s"
    );
    assert_eq!(fb.received(), run);
}

#[test]
fn failed_check_mid_stream_sends_nothing_more() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 5 + 10);
    let first = p.chunks[0].raw.len() as u64;
    // Slot 0 takes about half a second, then the box wants chunk 2.
    fb.set_speed(first * 2);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    let deadline = Instant::now() + T;
    loop {
        match conn.pushes().recv_deadline(deadline) {
            Ok(BoxMsg::Want { index: 2, .. }) => break,
            Ok(_) => {}
            Err(e) => panic!("no want: {e}"),
        }
    }
    // Chunk 1 is being sent now.
    let mut bad = p.chunks[2].clone();
    bad.sha256[0] ^= 0x01;
    assert_eq!(
        code(conn.send_chunk("r1", &bad, T).unwrap_err()),
        ErrorCode::ChunkCheck
    );
    // The box takes no more chunks of this run, and wants none.
    assert_eq!(fb.state().chunk_next, None);
    assert_eq!(
        code(conn.send_chunk("r1", &p.chunks[2], T).unwrap_err()),
        ErrorCode::State
    );
    // Chunk 1 finishes, then the run fails at the chunk boundary.
    fb.set_speed(u64::MAX);
    assert!(fb.wait_state(State::Failed, T));
    let state = fb.state();
    assert_eq!(state.reason.as_deref(), Some("chunk_check"));
    let end_of_1 = p.chunks[1].raw.end;
    assert_eq!(fb.received(), run[..end_of_1]);
    thread::sleep(Duration::from_millis(100));
    assert_eq!(fb.received(), run[..end_of_1]);
}

#[test]
fn failed_check_while_stalled_fails_at_once() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 5 + 10);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    assert!(fb.wait_state(State::Stalled, T));
    let mut bad = p.chunks[2].clone();
    bad.sha256[0] ^= 0x01;
    assert_eq!(
        code(conn.send_chunk("r1", &bad, T).unwrap_err()),
        ErrorCode::ChunkCheck
    );
    let state = fb.state();
    assert_eq!(state.state, State::Failed);
    assert_eq!(state.reason.as_deref(), Some("chunk_check"));
    assert_eq!(fb.received(), run[..p.chunks[1].raw.end]);
}

#[test]
fn stop_mid_run_sends_nothing_more() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_speed(run.len() as u64);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    wait_received(&fb, 20);
    run_req(
        &conn,
        Request::Stop {
            run_id: "r1".into(),
        },
    )
    .unwrap();
    let at_stop = fb.received();
    fb.set_speed(u64::MAX);
    thread::sleep(Duration::from_millis(100));
    assert_eq!(fb.received(), at_stop);
    assert!(at_stop.len() < run.len());
    assert_eq!(at_stop, run[..at_stop.len()]);
    assert!(!at_stop.ends_with(b"H\x03"));
    assert_eq!(fb.state().state, State::Stopped);
}

#[test]
fn pause_from_stalled() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 5 + 10);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    assert!(fb.wait_state(State::Stalled, T));
    let pause = Request::Pause {
        run_id: "r1".into(),
    };
    run_req(&conn, pause.clone()).unwrap();
    assert_eq!(fb.state().state, State::Paused);
    run_req(&conn, pause).unwrap();
    // A chunk that arrives while paused keeps the run paused.
    conn.send_chunk("r1", &p.chunks[2], T).unwrap();
    thread::sleep(Duration::from_millis(50));
    assert_eq!(fb.state().state, State::Paused);
    assert_eq!(fb.received(), run[..p.chunks[1].raw.end]);
    run_req(
        &conn,
        Request::Resume {
            run_id: "r1".into(),
        },
    )
    .unwrap();
    for c in &p.chunks[3..] {
        let deadline = Instant::now() + T;
        loop {
            match conn.pushes().recv_deadline(deadline) {
                Ok(BoxMsg::Want { index, .. }) if index == c.index => break,
                Ok(_) => {}
                Err(e) => panic!("no want for chunk {}: {e}", c.index),
            }
        }
        conn.send_chunk("r1", c, T).unwrap();
    }
    assert!(fb.wait_state(State::Done, T));
    assert_eq!(fb.received(), run);
}

#[test]
fn stop_on_loaded_goes_to_idle() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    load(&conn, "r1", &p);
    run_req(
        &conn,
        Request::Stop {
            run_id: "r1".into(),
        },
    )
    .unwrap();
    let state = fb.state();
    assert_eq!(state.state, State::Idle);
    assert_eq!(state.reason.as_deref(), Some("stopped"));
    assert_eq!(state.chunk_next, None);
    assert_eq!(
        code(run_req(&conn, start("r1")).unwrap_err()),
        ErrorCode::State
    );
    assert!(fb.received().is_empty());
}

fn take_over_config(after: Duration) -> FakeBoxConfig {
    FakeBoxConfig {
        take_over_after: after,
        ..config()
    }
}

fn wait_until(timeout: Duration, mut f: impl FnMut() -> bool) -> bool {
    let end = std::time::Instant::now() + timeout;
    while std::time::Instant::now() < end {
        if f() {
            return true;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    f()
}

fn take_over(
    conn: &Connection,
    holder_id: &str,
    name: &str,
) -> Result<Map<String, Value>, ClientError> {
    conn.request(
        Request::Hold {
            job_id: format!("job-{holder_id}"),
            job_name: format!("Job of {name}"),
            holder_id: holder_id.into(),
            holder_name: name.into(),
            take_over: true,
        },
        T,
    )
}

/// The `away_s` of a `busy` answer.
fn busy_away(err: ClientError) -> Option<u64> {
    match err {
        ClientError::Box {
            code: ErrorCode::Busy,
            holder: Some(_),
            away_s,
            ..
        } => away_s,
        other => panic!("not busy: {other:?}"),
    }
}

#[test]
fn take_over_after_the_holder_was_away() {
    let fb = FakeBox::start(take_over_config(Duration::from_millis(300))).unwrap();
    let conn = open(&fb);
    hold(&conn, "gone", "Gone app").unwrap();
    let other = open_other(&fb);
    // While the holder is connected, away_s is null.
    assert_eq!(
        busy_away(hold(&other, "next", "Next app").unwrap_err()),
        None
    );
    assert_eq!(
        busy_away(take_over(&other, "next", "Next app").unwrap_err()),
        None
    );
    conn.close();
    // The hold does not end by itself.
    std::thread::sleep(Duration::from_millis(600));
    assert_eq!(fb.state().holder.unwrap().holder_name, "Gone app");
    assert!(busy_away(hold(&other, "next", "Next app").unwrap_err()).is_some());
    // With take_over the other app gets it.
    take_over(&other, "next", "Next app").unwrap();
    assert_eq!(fb.state().holder.unwrap().holder_name, "Next app");
    // The old holder is now the one that is refused.
    let back = open(&fb);
    assert_eq!(
        busy_away(hold(&back, "gone", "Gone app").unwrap_err()),
        None
    );
}

#[test]
fn take_over_refused_too_early() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    hold(&conn, "gone", "Gone app").unwrap();
    conn.close();
    let other = open_other(&fb);
    assert!(wait_until(T, || {
        matches!(busy_away(take_over(&other, "next", "Next app").unwrap_err()), Some(s) if s < 30 * 60)
    }));
    assert_eq!(fb.state().holder.unwrap().holder_name, "Gone app");
    // The holder may come back and hold again.
    let back = open(&fb);
    hold(&back, "gone", "Gone app").unwrap();
}

#[test]
fn take_over_refused_while_a_run_is_active() {
    let fb = FakeBox::start(take_over_config(Duration::from_millis(100))).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    load(&conn, "r1", &p);
    assert_eq!(fb.state().state, State::Loaded);
    conn.close();
    std::thread::sleep(Duration::from_millis(400));
    let other = open_other(&fb);
    assert!(busy_away(take_over(&other, "next", "Next app").unwrap_err()).is_some());
    assert_eq!(fb.state().holder.unwrap().holder_name, "Desk");
    assert_eq!(fb.state().state, State::Loaded);
}

#[test]
fn malformed_intro_is_closed() {
    use std::io::{Read, Write};
    let fb = FakeBox::start(config()).unwrap();
    let key: Vec<u8> = KEY_ID.to_vec();
    let bad: Vec<Vec<u8>> = vec![
        // Bad magic.
        [b"MKUQ".as_slice(), &[1, 1], &key].concat(),
        // No versions.
        [b"MKUP".as_slice(), &[0], &key].concat(),
        // More than 8 versions.
        [b"MKUP".as_slice(), &[9, 1, 2, 3, 4, 5, 6, 7, 8, 9], &key].concat(),
        // Not ascending, and a repeat.
        [b"MKUP".as_slice(), &[2, 2, 1], &key].concat(),
        [b"MKUP".as_slice(), &[2, 1, 1], &key].concat(),
    ];
    for intro in bad {
        let mut raw = std::net::TcpStream::connect(fb.addr()).unwrap();
        raw.set_read_timeout(Some(T)).unwrap();
        let _ = raw.write_all(&intro);
        // The box closes without an answer. A reset is fine too.
        let mut rest = Vec::new();
        let _ = raw.read_to_end(&mut rest);
        assert!(rest.is_empty(), "{intro:?}: the box sent {rest:?}");
    }
    // The box goes on.
    open(&fb).request(Request::State, T).unwrap();
}

#[test]
fn chunk_index_past_the_end_is_a_bad_request() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    let mut past = p.chunks[0].clone();
    past.index = p.chunks.len() as u32;
    assert_eq!(
        code(conn.send_chunk("r1", &past, T).unwrap_err()),
        ErrorCode::BadRequest
    );
    // The run is still loading.
    assert!(!conn.send_chunk("r1", &p.chunks[0], T).unwrap());
}

/// Send `chunk` of run `run_id` with the packed bytes cut into `sizes`.
fn send_frames(
    conn: &Connection,
    run_id: &str,
    chunk: &maker_uplink_client::chunks::Chunk,
    sizes: &[usize],
) -> Result<Map<String, Value>, ClientError> {
    assert_eq!(sizes.iter().sum::<usize>(), chunk.packed.len());
    let mut frames = Vec::new();
    let mut at = 0;
    for &n in sizes {
        frames.push(&chunk.packed[at..at + n]);
        at += n;
    }
    conn.request_with_frames(
        obj(
            json!({"type": "chunk", "run_id": run_id, "index": chunk.index,
                   "size": chunk.raw.len(), "packed_size": chunk.packed.len(),
                   "sha256": hex(&chunk.sha256)}),
        ),
        &frames,
        T,
    )
}

#[test]
fn data_frames_must_be_full_except_the_last() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = noise_run(200_000);
    let p = prepare(&run, 8 * 1024 * 1024);
    let packed = p.chunks[0].packed.len();
    assert!(packed > 3 * 65518 && packed < 4 * 65518);
    hold(&conn, "h1", "Desk").unwrap();
    upload(&conn, "r1", &p).unwrap();
    // Four frames that hold every byte, but the first is one byte short.
    let last = packed - 3 * 65518 + 1;
    assert_eq!(
        code(send_frames(&conn, "r1", &p.chunks[0], &[65517, 65518, 65518, last]).unwrap_err()),
        ErrorCode::ChunkCheck
    );
    // The box read all four frames: the connection still works.
    let state = fb.state();
    assert_eq!(state.state, State::Idle);
    assert_eq!(state.reason.as_deref(), Some("chunk_check"));
    conn.request(Request::State, T).unwrap();
    // The same bytes in the right frames are fine.
    upload(&conn, "r2", &p).unwrap();
    send_frames(&conn, "r2", &p.chunks[0], &[65518, 65518, 65518, last - 1]).unwrap();
    assert_eq!(fb.state().state, State::Loaded);
}

#[test]
fn fb_or_tb72_in_a_chunk_is_refused() {
    let silhouette = || FakeBoxConfig {
        driver: "silhouette-gpgl",
        ..config()
    };
    for bad in [&b"FB0,100\x03"[..], &b"TB72,0,1\x03"[..]] {
        let fb = FakeBox::start(silhouette()).unwrap();
        let conn = open(&fb);
        let mut run = b"\x1b\x04M10,10\x03".to_vec();
        run.extend_from_slice(bad);
        run.extend_from_slice(b"D20,20\x03H\x03");
        let p = prepare(&run, 8 * 1024 * 1024);
        hold(&conn, "h1", "Desk").unwrap();
        upload(&conn, "r1", &p).unwrap();
        assert_eq!(
            code(conn.send_chunk("r1", &p.chunks[0], T).unwrap_err()),
            ErrorCode::ChunkCheck
        );
        let state = fb.state();
        assert_eq!(state.state, State::Idle);
        assert_eq!(state.reason.as_deref(), Some("chunk_check"));
        assert!(fb.received().is_empty());
    }
    // Commands that only look alike are fine.
    let fb = FakeBox::start(silhouette()).unwrap();
    let conn = open(&fb);
    let run = b"\x1b\x04FN0\x03TB50,0\x03FX10,1\x03M10,10\x03H\x03".to_vec();
    let p = prepare(&run, 8 * 1024 * 1024);
    load(&conn, "r1", &p);
    assert_eq!(fb.state().state, State::Loaded);
}

#[test]
fn failed_check_while_paused_fails_after_resume() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(50);
    let p = prepare(&run, run.len() / 5 + 10);
    fb.set_speed(p.chunks[0].raw.len() as u64 * 2);
    load(&conn, "r1", &p);
    run_req(&conn, start("r1")).unwrap();
    let deadline = Instant::now() + T;
    loop {
        match conn.pushes().recv_deadline(deadline) {
            Ok(BoxMsg::Want { index: 2, .. }) => break,
            Ok(_) => {}
            Err(e) => panic!("no want: {e}"),
        }
    }
    // Hold the plotter in chunk 1, so the pause lands before it ends.
    fb.set_speed(0);
    let pause = Request::Pause {
        run_id: "r1".into(),
    };
    run_req(&conn, pause).unwrap();
    let mut bad = p.chunks[2].clone();
    bad.sha256[0] ^= 0x01;
    assert_eq!(
        code(conn.send_chunk("r1", &bad, T).unwrap_err()),
        ErrorCode::ChunkCheck
    );
    // Still paused: the person decides.
    assert_eq!(fb.state().state, State::Paused);
    fb.set_speed(u64::MAX);
    let resume = Request::Resume {
        run_id: "r1".into(),
    };
    run_req(&conn, resume).unwrap();
    assert!(fb.wait_state(State::Failed, T));
    assert_eq!(fb.state().reason.as_deref(), Some("chunk_check"));
    assert_eq!(fb.received(), run[..p.chunks[1].raw.end]);
}

#[test]
fn pair_with_tells_when_to_press() {
    let fb = FakeBox::start(config()).unwrap();
    fb.open_pairing();
    let addr = fb.addr();
    let mut waits = 0;
    // The callback is the person: it presses when told to.
    let key = pair_with(addr, "Callback app", T, &mut || {
        waits += 1;
        fb.press();
    })
    .unwrap();
    assert_eq!(waits, 1);
    assert!(fb.keys().iter().any(|k| k.key_id == key.key_id));
}

#[test]
fn empty_holder_id_gets_bad_request() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    assert_eq!(
        code(hold(&conn, "", "Desk").unwrap_err()),
        ErrorCode::BadRequest
    );
    hold(&conn, "h1", "Desk").unwrap();
    let err = conn
        .request(
            Request::Release {
                job_id: "job-h1".into(),
                holder_id: String::new(),
            },
            T,
        )
        .unwrap_err();
    assert_eq!(code(err), ErrorCode::BadRequest);
}

#[test]
fn handshake_must_start_soon_after_the_intro() {
    // A connection that sends a known key id and then nothing holds one of
    // the 4 places only until the handshake time runs out (5 s on a real
    // box), not for the 30 s idle time.
    use std::io::{Read, Write};
    let fb = FakeBox::start(FakeBoxConfig {
        handshake_start: Duration::from_millis(300),
        ..config()
    })
    .unwrap();
    let intro = [b"MKUP".as_slice(), &[1, 1], &KEY_ID].concat();
    let mut stalled = Vec::new();
    for _ in 0..4 {
        let mut raw = std::net::TcpStream::connect(fb.addr()).unwrap();
        raw.write_all(&intro).unwrap();
        let mut answer = [0u8; 8];
        raw.read_exact(&mut answer).unwrap();
        assert_eq!(answer[4], 0, "status ok");
        stalled.push(raw);
    }
    // All 4 places are taken now.
    assert_eq!(
        Connection::open(fb.addr(), &Credentials::Key(paired(KEY_ID, KEY)), T).unwrap_err(),
        ClientError::Refused(IntroStatus::Busy)
    );
    // The box closes them when the time ran out, long before the idle time.
    let started = Instant::now();
    for raw in &mut stalled {
        raw.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
        let mut rest = Vec::new();
        let closed = match raw.read_to_end(&mut rest) {
            Ok(_) => true,
            Err(e) => !matches!(
                e.kind(),
                std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
            ),
        };
        assert!(closed, "the box kept the connection open");
        assert!(rest.is_empty());
    }
    assert!(started.elapsed() < Duration::from_secs(5));
    // The places are free again.
    assert!(wait_until(T, || {
        Connection::open(fb.addr(), &Credentials::Key(paired(KEY_ID, KEY)), T).is_ok()
    }));
}

/// A run of one chunk that is this one command, packed by hand: the client
/// cutter refuses a command over 64 KiB.
fn one_command_chunk(command: &[u8]) -> maker_uplink_client::chunks::Chunk {
    use sha2::Digest as _;
    use std::io::Write;
    let mut enc = flate2::write::DeflateEncoder::new(Vec::new(), flate2::Compression::default());
    enc.write_all(command).unwrap();
    maker_uplink_client::chunks::Chunk {
        index: 0,
        raw: 0..command.len(),
        sha256: sha2::Sha256::digest(command).into(),
        packed: enc.finish().unwrap(),
    }
}

#[test]
fn command_over_64_kib_fails_the_chunk_check() {
    use sha2::Digest as _;
    for (len, passes) in [(65536usize, true), (65537, false)] {
        let fb = FakeBox::start(config()).unwrap();
        let conn = open(&fb);
        hold(&conn, "h1", "Desk").unwrap();
        let mut command = vec![b'A'; len - 1];
        command.push(0x03);
        let chunk = one_command_chunk(&command);
        conn.request_json(
            obj(
                json!({"type": "upload", "run_id": "r1", "name": "Long", "kind": "stream",
                       "size": command.len(), "sha256": hex(&sha2::Sha256::digest(&command)),
                       "chunks": 1}),
            ),
            T,
        )
        .unwrap();
        let answer = conn.send_chunk("r1", &chunk, T);
        if passes {
            assert!(answer.is_ok(), "{len}: {answer:?}");
            assert_eq!(fb.state().state, State::Loaded);
        } else {
            assert_eq!(code(answer.unwrap_err()), ErrorCode::ChunkCheck, "{len}");
            let st = fb.state();
            assert_eq!(st.state, State::Idle);
            assert_eq!(st.reason.as_deref(), Some("chunk_check"));
        }
    }
}

#[test]
fn a_repeat_reset_done_after_a_restart_gets_state() {
    let fb = FakeBox::start(config()).unwrap();
    let a = open(&fb);
    let run = gpgl_run(20);
    let p = prepare(&run, run.len() / 2 + 20);
    fb.set_speed(0);
    load(&a, "r1", &p);
    run_req(&a, start("r1")).unwrap();
    run_req(
        &a,
        Request::Stop {
            run_id: "r1".into(),
        },
    )
    .unwrap();
    fb.plug_machine(false);
    fb.plug_machine(true);
    run_req(&a, reset_done("r1")).unwrap();
    run_req(&a, reset_done("r1")).unwrap();
    // The repeat works until the next upload or restart.
    fb.power_cycle();
    let b = open(&fb);
    assert_eq!(
        code(run_req(&b, reset_done("r1")).unwrap_err()),
        ErrorCode::State
    );
}

#[test]
fn upload_without_a_plotter_names_the_plotter() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let p = prepare(&gpgl_run(5), 1 << 20);
    hold(&conn, "h1", "Desk").unwrap();
    fb.plug_machine(false);
    match upload(&conn, "r1", &p).unwrap_err() {
        ClientError::Box { code, message, .. } => {
            assert_eq!(code, ErrorCode::State);
            assert!(message.contains("plotter"), "{message}");
        }
        other => panic!("{other:?}"),
    }
}

#[test]
fn started_run_ids_before_a_restart_are_forgotten_except_the_one_in_flash() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let run = gpgl_run(5);
    let p = prepare(&run, 1 << 20);
    for id in ["r1", "r2"] {
        load(&conn, id, &p);
        run_req(&conn, start(id)).unwrap();
        assert!(fb.wait_state(State::Done, T));
    }
    fb.power_cycle();
    let conn = open(&fb);
    hold(&conn, "h1", "Desk").unwrap();
    // r2 is the run in flash: still known. r1 was only in memory.
    assert_eq!(code(upload(&conn, "r2", &p).unwrap_err()), ErrorCode::State);
    upload(&conn, "r1", &p).unwrap();
}

#[test]
fn release_without_job_id_is_a_bad_request() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    hold(&conn, "h1", "Desk").unwrap();
    let no_job = obj(json!({"type": "release", "holder_id": "h1"}));
    assert_eq!(
        code(conn.request_json(no_job, T).unwrap_err()),
        ErrorCode::BadRequest
    );
    // The hold is still there.
    assert!(fb.state().holder.is_some());
    let full = obj(json!({"type": "release", "job_id": "j1", "holder_id": "h1"}));
    conn.request_json(full, T).unwrap();
    assert!(fb.state().holder.is_none());
}

#[test]
fn take_over_that_is_not_a_bool_is_a_bad_request() {
    let fb = FakeBox::start(config()).unwrap();
    let conn = open(&fb);
    let with = |v: Value| {
        obj(json!({"type": "hold", "job_id": "j1", "job_name": "Cards",
                   "holder_id": "h1", "holder_name": "Desk", "take_over": v}))
    };
    for bad in [json!("yes"), json!(1), json!([true])] {
        assert_eq!(
            code(conn.request_json(with(bad.clone()), T).unwrap_err()),
            ErrorCode::BadRequest,
            "{bad}"
        );
    }
    assert!(fb.state().holder.is_none());
    // null is the same as a missing take_over.
    conn.request_json(with(Value::Null), T).unwrap();
    assert!(fb.state().holder.is_some());
}

#[test]
fn holder_is_away_after_a_power_cycle() {
    let fb = FakeBox::start(take_over_config(Duration::from_secs(3600))).unwrap();
    let conn = open(&fb);
    hold(&conn, "h1", "Desk").unwrap();
    fb.power_cycle();
    // No connection holds the box after the restart: away_s counts.
    let other = open_other(&fb);
    assert!(wait_until(T, || {
        busy_away(hold(&other, "h2", "Laptop").unwrap_err()).is_some()
    }));
}
