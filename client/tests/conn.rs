use std::path::PathBuf;
use std::thread;
use std::time::{Duration, Instant};

use base64::Engine as _;
use base64::engine::general_purpose::STANDARD;
use maker_uplink_client::chunks::{Framing, prepare_run};
use maker_uplink_client::conn::Timing;
use maker_uplink_client::fake_box::{BOX_ID, FakeBox, FakeBoxConfig};
use maker_uplink_client::kem;
use maker_uplink_client::messages::{ErrorCode, Holder, Request};
use maker_uplink_client::wire::{IntroStatus, MAX_DATA};
use maker_uplink_client::{ClientError, Connection, Credentials, PairedKey, pair};
use serde_json::{Map, Value, json};

const T: Duration = Duration::from_secs(20);
const KEY_ID: [u8; 16] = [1; 16];
const KEY: [u8; 32] = [9; 32];
const OTHER_KEY_ID: [u8; 16] = [2; 16];
const OTHER_KEY: [u8; 32] = [8; 32];

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
        .collect()
}

fn paired(key_id: [u8; 16], key: [u8; 32]) -> PairedKey {
    PairedKey {
        box_id: BOX_ID.into(),
        key_id,
        key,
    }
}

fn keyed(key_id: [u8; 16], key: [u8; 32]) -> Credentials {
    Credentials::Key(paired(key_id, key))
}

fn with_key() -> FakeBox {
    FakeBox::start(FakeBoxConfig {
        keys: vec![paired(KEY_ID, KEY), paired(OTHER_KEY_ID, OTHER_KEY)],
        ..FakeBoxConfig::default()
    })
    .unwrap()
}

fn obj(v: Value) -> Map<String, Value> {
    v.as_object().unwrap().clone()
}

fn eventually(what: &str, f: impl Fn() -> bool) {
    let deadline = Instant::now() + T;
    while !f() {
        assert!(Instant::now() < deadline, "{what}");
        thread::sleep(Duration::from_millis(2));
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
fn handshake_and_hello() {
    let fb = with_key();
    let (conn, hello) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    assert_eq!(hello.box_info.id, BOX_ID);
    assert_eq!(hello.kems, vec![kem::KEM_NAME.to_string()]);
    assert_eq!(Some(conn.handshake_hash()), fb.last_handshake_hash());
    let answer = conn.request(Request::State, T).unwrap();
    assert_eq!(answer["state"]["state"], "idle");
    conn.close();
}

#[test]
fn wrong_psk_fails_the_handshake() {
    let fb = with_key();
    let err = Connection::open(fb.addr(), &keyed(KEY_ID, [8; 32]), T).unwrap_err();
    assert_eq!(err, ClientError::Handshake);
}

#[test]
fn unknown_key_is_refused() {
    let fb = with_key();
    let err = Connection::open(fb.addr(), &keyed([3; 16], KEY), T).unwrap_err();
    assert_eq!(err, ClientError::Refused(IntroStatus::UnknownKey));
}

#[test]
fn pairing_closed_is_refused() {
    // The pairing window is closed until the long press.
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    let err = Connection::open(fb.addr(), &Credentials::Pairing, T).unwrap_err();
    assert_eq!(err, ClientError::Refused(IntroStatus::PairingClosed));
}

#[test]
fn request_gets_its_answer() {
    let fb = with_key();
    let (conn, _) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    // The box holds the first answer back until it answered the second, so
    // the answers come in the opposite order of the requests.
    fb.hold_next_answer();
    thread::scope(|s| {
        let first = s.spawn(|| conn.request(Request::State, T));
        // Send the second only once the box holds the first.
        assert!(fb.wait_answer_held(T), "the first request never arrived");
        let second = conn
            .request(
                Request::Update {
                    action: maker_uplink_client::messages::UpdateAction::Check,
                },
                T,
            )
            .unwrap();
        assert!(second.contains_key("available"), "{second:?}");
        let first = first.join().unwrap().unwrap();
        assert_eq!(first["state"]["state"], "idle");
    });
}

#[test]
fn box_error_is_returned() {
    let fb = with_key();
    let (conn, _) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    let err = conn
        .request(
            Request::Start {
                run_id: "r1".into(),
            },
            T,
        )
        .unwrap_err();
    assert!(
        matches!(&err, ClientError::Box { code: ErrorCode::State, message, holder: None, away_s: None } if message == "No run is loaded."),
        "{err:?}"
    );
    // The connection still works.
    conn.request(Request::State, T).unwrap();
}

#[test]
fn busy_error_names_the_holder() {
    let fb = with_key();
    let (other, _) = Connection::open(fb.addr(), &keyed(OTHER_KEY_ID, OTHER_KEY), T).unwrap();
    other
        .request(
            Request::Hold {
                job_id: "j9".into(),
                job_name: "Stickers".into(),
                holder_id: "h9".into(),
                holder_name: "Laptop".into(),
                take_over: false,
            },
            T,
        )
        .unwrap();
    let (conn, _) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    let err = conn
        .request(
            Request::Hold {
                job_id: "j1".into(),
                job_name: "Cards".into(),
                holder_id: "h1".into(),
                holder_name: "Desktop".into(),
                take_over: false,
            },
            T,
        )
        .unwrap_err();
    match err {
        ClientError::Box {
            code: ErrorCode::Busy,
            message,
            holder,
            away_s,
        } => {
            assert!(!message.is_empty());
            // The holder's connection is open.
            assert_eq!(away_s, None);
            assert_eq!(
                holder,
                Some(Holder {
                    job_id: "j9".into(),
                    job_name: "Stickers".into(),
                    holder_name: "Laptop".into(),
                })
            );
        }
        other => panic!("{other:?}"),
    }
}

/// Short timings: the box closes after 1 s without a frame from the app.
fn idle_box() -> FakeBox {
    FakeBox::start(FakeBoxConfig {
        keys: vec![paired(KEY_ID, KEY)],
        idle_close: Duration::from_secs(1),
        ..FakeBoxConfig::default()
    })
    .unwrap()
}

#[test]
fn idle_connection_stays_open() {
    let fb = idle_box();
    let timing = Timing {
        keepalive: Duration::from_millis(100),
        read_timeout: Duration::from_secs(1),
    };
    let (conn, _) = Connection::open_with(fb.addr(), &keyed(KEY_ID, KEY), T, timing).unwrap();
    // Three times the idle limit with no request from the test.
    thread::sleep(Duration::from_millis(3500));
    let answer = conn.request(Request::State, T).unwrap();
    assert_eq!(answer["state"]["state"], "idle");
}

#[test]
fn idle_connection_without_keepalive_dies() {
    // The check above is not empty: without pings the box closes.
    let fb = idle_box();
    let timing = Timing {
        keepalive: Duration::from_secs(600),
        read_timeout: Duration::from_secs(600),
    };
    let (conn, _) = Connection::open_with(fb.addr(), &keyed(KEY_ID, KEY), T, timing).unwrap();
    thread::sleep(Duration::from_millis(2500));
    assert_eq!(
        conn.request(Request::State, T).unwrap_err(),
        ClientError::Disconnected
    );
}

#[test]
fn default_timing_is_10_s_and_30_s() {
    let t = Timing::default();
    assert_eq!(t.keepalive, Duration::from_secs(10));
    assert_eq!(t.read_timeout, Duration::from_secs(30));
}

#[test]
fn disconnect_wakes_waiters() {
    let fb = with_key();
    let (conn, _) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    let begin = Instant::now();
    thread::scope(|s| {
        // A chunk header without its data: the box waits for the data and
        // does not answer.
        let parked = s.spawn(|| {
            conn.request_json(
                obj(
                    json!({"type": "chunk", "run_id": "r1", "index": 0, "size": 10,
                           "packed_size": 10, "sha256": "00".repeat(32)}),
                ),
                T,
            )
        });
        eventually("the chunk header never arrived", || {
            fb.requests().iter().any(|r| r["type"] == "chunk")
        });
        // A JSON frame where the box waits for chunk data breaks the stream,
        // so the box closes the connection.
        let hang = conn.request(Request::State, T);
        assert_eq!(hang.unwrap_err(), ClientError::Disconnected);
        assert_eq!(
            parked.join().unwrap().unwrap_err(),
            ClientError::Disconnected
        );
    });
    assert!(begin.elapsed() < Duration::from_secs(10));
    // Later requests fail at once, and the pushes end.
    assert_eq!(
        conn.request(Request::State, T).unwrap_err(),
        ClientError::Disconnected
    );
    assert!(conn.pushes().recv_timeout(T).is_err());
}

#[test]
fn box_drop_wakes_waiters() {
    let fb = with_key();
    let (conn, _) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    fb.drop_connections();
    assert_eq!(
        conn.request(Request::State, T).unwrap_err(),
        ClientError::Disconnected
    );
    // The box is still there.
    let (again, _) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    again.request(Request::State, T).unwrap();
}

#[test]
fn send_chunk_sends_its_frames() {
    let fb = with_key();
    let (conn, _) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    // Bytes that do not pack, in commands of 1000 bytes.
    let run = noise_run(100_000);
    let p = prepare_run(&run, Framing::Gpgl, 8 * 1024 * 1024, 2 * 1024 * 1024).unwrap();
    assert_eq!(p.chunks.len(), 1);
    let packed = p.chunks[0].packed.len();
    assert!(packed > MAX_DATA, "{packed}");
    conn.request(
        Request::Hold {
            job_id: "j1".into(),
            job_name: "Cards".into(),
            holder_id: "h1".into(),
            holder_name: "Desktop".into(),
            take_over: false,
        },
        T,
    )
    .unwrap();
    conn.request(
        Request::Upload {
            run_id: "r1".into(),
            name: "Noise".into(),
            kind: "stream".into(),
            size: p.size,
            sha256: p.sha256.iter().map(|b| format!("{b:02x}")).collect(),
            chunks: 1,
        },
        T,
    )
    .unwrap();
    let duplicate = conn.send_chunk("r1", &p.chunks[0], T).unwrap();
    assert!(!duplicate);
    assert_eq!(fb.last_chunk_frames(), vec![MAX_DATA, packed - MAX_DATA]);
    // The box checked the hash of the unpacked bytes, so they arrived whole.
    assert_eq!(
        fb.state().state,
        maker_uplink_client::messages::State::Loaded
    );
}

#[test]
fn too_large_message_is_refused() {
    let fb = with_key();
    let (conn, _) = Connection::open(fb.addr(), &keyed(KEY_ID, KEY), T).unwrap();
    let big = "x".repeat(70_000);
    let err = conn
        .request_json(obj(json!({"type": "echo", "value": big})), T)
        .unwrap_err();
    assert!(matches!(err, ClientError::Protocol(_)), "{err:?}");
    // Nothing was sent, so the connection still works.
    conn.request(Request::State, T).unwrap();
    assert!(fb.requests().iter().all(|r| r["type"] != "echo"));
}

#[test]
fn pair_returns_the_key() {
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    let key = pair_with_press(&fb, "Test app").unwrap();
    let keys = fb.keys();
    assert_eq!(keys.len(), 1);
    assert_eq!(key.key, keys[0].key);
    assert_eq!(key.key_id, keys[0].key_id);
    assert_ne!(key.key_id, [0; 16]);
    assert_eq!(key.box_id, BOX_ID);
    let (conn, hello) = Connection::open(fb.addr(), &Credentials::Key(key), T).unwrap();
    assert_eq!(hello.box_info.id, BOX_ID);
    conn.close();
}

#[test]
fn pair_sends_kem_and_ek() {
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    pair_with_press(&fb, "Test app").unwrap();
    let msg = fb
        .requests()
        .into_iter()
        .find(|r| r["type"] == "pair")
        .unwrap();
    assert_eq!(msg["kem"], "ML-KEM-1024");
    assert_eq!(msg["app_name"], "Test app");
    let ek = STANDARD.decode(msg["ek"].as_str().unwrap()).unwrap();
    assert_eq!(ek.len(), 1568);
}

#[test]
fn pairing_vector_matches() {
    let path = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../docs/vectors/pairing.json");
    let v: Value = serde_json::from_str(&std::fs::read_to_string(path).unwrap()).unwrap();
    let hex = |name: &str| unhex(v[name].as_str().unwrap());
    assert_eq!(v["kem"], kem::KEM_NAME);

    let (ek, dk) = kem::keygen(hex("keygen_seed_hex").try_into().unwrap());
    assert_eq!(ek, hex("ek_hex"));
    let (ct, ss) = kem::encapsulate(&ek, hex("encaps_seed_hex").try_into().unwrap()).unwrap();
    assert_eq!(ct, hex("ct_hex"));
    assert_eq!(ss.to_vec(), hex("ss_hex"));
    assert_eq!(kem::decapsulate(&dk, &ct).unwrap(), ss);
    assert_eq!(kem::pair_info(&ek, &ct), hex("info_hex"));
    let h: [u8; 32] = hex("handshake_hash_hex").try_into().unwrap();
    let box_random: [u8; 32] = hex("box_random_hex").try_into().unwrap();
    let key = kem::derive_key(&h, &ss, &box_random, &ek, &ct);
    assert_eq!(key.to_vec(), hex("key_hex"));
}

#[test]
fn wrong_ct_gives_another_key() {
    // ML-KEM implicit rejection: a changed ciphertext gives another secret, no error.
    let (ek, dk) = kem::keygen([3; 64]);
    let (mut ct, ss) = kem::encapsulate(&ek, [4; 32]).unwrap();
    ct[0] ^= 0x01;
    let other = kem::decapsulate(&dk, &ct).unwrap();
    assert_ne!(other, ss);

    // So the keys of app and box differ and the keyed connect fails.
    let fb = FakeBox::start(FakeBoxConfig::default()).unwrap();
    fb.open_pairing();
    fb.corrupt_next_ct();
    assert_eq!(
        pair_with_press(&fb, "Test app").unwrap_err(),
        ClientError::Handshake
    );
}

#[test]
fn encapsulate_checks_the_key() {
    let (ek, _) = kem::keygen([5; 64]);
    // Wrong length.
    assert!(matches!(
        kem::encapsulate(&ek[..100], [0; 32]),
        Err(ClientError::Kem(_))
    ));
    // A coefficient of 4095 is not below q = 3329 (FIPS 203 modulus check).
    let mut bad = ek.clone();
    bad[0] = 0xff;
    bad[1] |= 0x0f;
    assert!(matches!(
        kem::encapsulate(&bad, [0; 32]),
        Err(ClientError::Kem(_))
    ));
    // Decapsulation refuses a ciphertext of the wrong length.
    let (_, dk) = kem::keygen([5; 64]);
    assert!(matches!(
        kem::decapsulate(&dk, &[0; 10]),
        Err(ClientError::Kem(_))
    ));
}

#[test]
fn paired_key_keeps_its_key_out_of_debug() {
    let key = PairedKey {
        box_id: BOX_ID.into(),
        key_id: KEY_ID,
        key: KEY,
    };
    let text = format!("{key:?} {:?}", Credentials::Key(key.clone()));
    assert!(!text.contains("9, 9"), "{text}");
    let json = serde_json::to_value(&key).unwrap();
    assert_eq!(json["key_id"], "01".repeat(16));
    assert_eq!(json["key"], STANDARD.encode(KEY));
    let back: PairedKey = serde_json::from_value(json).unwrap();
    assert!(back == key);
}

/// Bytes that do not pack, in commands of 1000 bytes and ETX (a box takes a
/// command of at most 64 KiB).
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

/// A box with big slots, a slow link and short timings on the app side.
fn slow_link(delay: Duration, read_timeout: Duration) -> (FakeBox, Connection) {
    let fb = FakeBox::start(FakeBoxConfig {
        keys: vec![paired(KEY_ID, KEY)],
        slot_bytes: 16 << 20,
        chunk_max_bytes: 16 << 20,
        ..FakeBoxConfig::default()
    })
    .unwrap();
    fb.set_data_frame_delay(delay);
    let timing = Timing {
        keepalive: Duration::from_millis(100),
        read_timeout,
    };
    let (conn, _) = Connection::open_with(fb.addr(), &keyed(KEY_ID, KEY), T, timing).unwrap();
    conn.request(
        Request::Hold {
            job_id: "j1".into(),
            job_name: "Slow".into(),
            holder_id: "h1".into(),
            holder_name: "Desk".into(),
            take_over: false,
        },
        T,
    )
    .unwrap();
    (fb, conn)
}

fn upload_one_chunk(conn: &Connection, p: &maker_uplink_client::chunks::PreparedRun) {
    conn.request(
        Request::Upload {
            run_id: "r1".into(),
            name: "Slow".into(),
            kind: "stream".into(),
            size: p.size,
            sha256: p.sha256.iter().map(|b| format!("{b:02x}")).collect(),
            chunks: p.chunks.len() as u32,
        },
        T,
    )
    .unwrap();
}

#[test]
fn long_chunk_on_a_slow_link_is_not_a_dead_link() {
    // About 20 frames at 200 ms each: the box is silent for about 4 s while
    // the app still writes. That is more than twice the read timeout. The
    // chunk is small, so the box needs little time to unpack and hash it,
    // even on a slow CI runner in a debug build.
    let (fb, conn) = slow_link(Duration::from_millis(200), Duration::from_millis(1500));
    let run = noise_run(1_300_000);
    let p = prepare_run(&run, Framing::Gpgl, 16 << 20, 16 << 20).unwrap();
    assert_eq!(p.chunks.len(), 1);
    assert!(p.chunks[0].packed.len() > 18 * 65518);
    upload_one_chunk(&conn, &p);
    let started = std::time::Instant::now();
    assert!(!conn.send_chunk("r1", &p.chunks[0], T).unwrap());
    assert!(started.elapsed() > Duration::from_millis(3500));
    drop(fb);
}

#[test]
fn silent_box_after_a_chunk_is_a_dead_link() {
    // The box takes 5 s to read the one frame. The app's writes are done at
    // once, and its keepalive pings do not count as life from the box.
    let (fb, conn) = slow_link(Duration::from_secs(5), Duration::from_millis(400));
    let run = noise_run(1000);
    let p = prepare_run(&run, Framing::Gpgl, 16 << 20, 16 << 20).unwrap();
    upload_one_chunk(&conn, &p);
    let started = std::time::Instant::now();
    assert_eq!(
        conn.send_chunk("r1", &p.chunks[0], T).unwrap_err(),
        ClientError::Disconnected
    );
    assert!(
        started.elapsed() < Duration::from_secs(3),
        "{:?}",
        started.elapsed()
    );
    drop(fb);
}
