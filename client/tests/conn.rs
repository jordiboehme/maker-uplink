mod support;

use std::path::PathBuf;
use std::thread;
use std::time::{Duration, Instant};

use base64::Engine as _;
use base64::engine::general_purpose::STANDARD;
use maker_uplink_client::chunks::Chunk;
use maker_uplink_client::conn::Timing;
use maker_uplink_client::kem;
use maker_uplink_client::messages::{ErrorCode, Holder, Request};
use maker_uplink_client::wire::{IntroStatus, MAX_DATA};
use maker_uplink_client::{ClientError, Connection, Credentials, PairedKey, pair};
use serde_json::{Map, Value, json};
use support::{BOX_ID, Config, PAIRED_KEY_ID, Responder};

const T: Duration = Duration::from_secs(20);
const KEY_ID: [u8; 16] = [1; 16];
const KEY: [u8; 32] = [9; 32];

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
        .collect()
}

fn keyed(key_id: [u8; 16], key: [u8; 32]) -> Credentials {
    Credentials::Key(PairedKey {
        box_id: BOX_ID.into(),
        key_id,
        key,
    })
}

fn with_key() -> Responder {
    Responder::start(Config {
        keys: vec![(KEY_ID, KEY)],
        ..Config::default()
    })
}

fn obj(v: Value) -> Map<String, Value> {
    v.as_object().unwrap().clone()
}

#[test]
fn handshake_and_hello() {
    let r = with_key();
    let (conn, hello) = Connection::open(r.addr, &keyed(KEY_ID, KEY), T).unwrap();
    assert_eq!(hello.box_info.id, BOX_ID);
    assert_eq!(hello.kems, vec![kem::KEM_NAME.to_string()]);
    assert_eq!(
        Some(conn.handshake_hash()),
        r.seen.lock().unwrap().handshake_hash
    );
    let answer = conn.request(Request::State, T).unwrap();
    assert_eq!(answer["state"]["state"], "idle");
    conn.close();
}

#[test]
fn wrong_psk_fails_the_handshake() {
    let r = with_key();
    let err = Connection::open(r.addr, &keyed(KEY_ID, [8; 32]), T).unwrap_err();
    assert_eq!(err, ClientError::Handshake);
}

#[test]
fn unknown_key_is_refused() {
    let r = with_key();
    let err = Connection::open(r.addr, &keyed([2; 16], KEY), T).unwrap_err();
    assert_eq!(err, ClientError::Refused(IntroStatus::UnknownKey));
}

#[test]
fn pairing_closed_is_refused() {
    let r = Responder::start(Config {
        pairing_closed: true,
        ..Config::default()
    });
    let err = Connection::open(r.addr, &Credentials::Pairing, T).unwrap_err();
    assert_eq!(err, ClientError::Refused(IntroStatus::PairingClosed));
}

#[test]
fn request_gets_its_answer() {
    let r = with_key();
    let (conn, _) = Connection::open(r.addr, &keyed(KEY_ID, KEY), T).unwrap();
    // The responder holds the first answer back until it answered the second,
    // so the answers come in the opposite order of the requests.
    thread::scope(|s| {
        let first = s.spawn(|| {
            conn.request_json(
                obj(json!({"type": "echo", "value": "first", "hold": true})),
                T,
            )
        });
        // Send the second only once the responder holds the first.
        let deadline = Instant::now() + T;
        while !r.seen.lock().unwrap().echo_held {
            assert!(Instant::now() < deadline, "the first request never arrived");
            thread::sleep(Duration::from_millis(5));
        }
        let second = conn
            .request_json(obj(json!({"type": "echo", "value": "second"})), T)
            .unwrap();
        assert_eq!(second["value"], "second");
        let first = first.join().unwrap().unwrap();
        assert_eq!(first["value"], "first");
    });
}

#[test]
fn box_error_is_returned() {
    let r = with_key();
    let (conn, _) = Connection::open(r.addr, &keyed(KEY_ID, KEY), T).unwrap();
    let err = conn
        .request(
            Request::Start {
                run_id: "r1".into(),
            },
            T,
        )
        .unwrap_err();
    assert!(
        matches!(&err, ClientError::Box { code: ErrorCode::State, message, holder: None } if message == "No run is loaded."),
        "{err:?}"
    );
    // The connection still works.
    conn.request(Request::State, T).unwrap();
}

#[test]
fn busy_error_names_the_holder() {
    let r = with_key();
    let (conn, _) = Connection::open(r.addr, &keyed(KEY_ID, KEY), T).unwrap();
    let err = conn
        .request(
            Request::Hold {
                job_id: "j1".into(),
                job_name: "Cards".into(),
                holder_id: "h1".into(),
                holder_name: "Desktop".into(),
            },
            T,
        )
        .unwrap_err();
    assert_eq!(
        err,
        ClientError::Box {
            code: ErrorCode::Busy,
            message: "Another app holds the box.".into(),
            holder: Some(Holder {
                job_id: "j9".into(),
                job_name: "Stickers".into(),
                holder_name: "Laptop".into(),
            }),
        }
    );
}

/// Short timings: the box closes after 1 s without a frame, the client gives
/// up after 1 s without a frame from the box.
fn idle_responder() -> Responder {
    Responder::start(Config {
        keys: vec![(KEY_ID, KEY)],
        idle_close: Some(Duration::from_secs(1)),
        ..Config::default()
    })
}

#[test]
fn idle_connection_stays_open() {
    let r = idle_responder();
    let timing = Timing {
        keepalive: Duration::from_millis(100),
        read_timeout: Duration::from_secs(1),
    };
    let (conn, _) = Connection::open_with(r.addr, &keyed(KEY_ID, KEY), T, timing).unwrap();
    // Three times the idle limit with no request from the test.
    thread::sleep(Duration::from_millis(3500));
    let answer = conn.request(Request::State, T).unwrap();
    assert_eq!(answer["state"]["state"], "idle");
}

#[test]
fn idle_connection_without_keepalive_dies() {
    // The check above is not empty: without pings the box closes.
    let r = idle_responder();
    let timing = Timing {
        keepalive: Duration::from_secs(600),
        read_timeout: Duration::from_secs(600),
    };
    let (conn, _) = Connection::open_with(r.addr, &keyed(KEY_ID, KEY), T, timing).unwrap();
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
    let r = with_key();
    let (conn, _) = Connection::open(r.addr, &keyed(KEY_ID, KEY), T).unwrap();
    let begin = Instant::now();
    thread::scope(|s| {
        let parked = s.spawn(|| conn.request_json(obj(json!({"type": "park"})), T));
        thread::sleep(Duration::from_millis(100));
        let hang = conn.request_json(obj(json!({"type": "hang"})), T);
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
fn send_chunk_sends_its_frames() {
    let r = with_key();
    let (conn, _) = Connection::open(r.addr, &keyed(KEY_ID, KEY), T).unwrap();
    let packed: Vec<u8> = (0..70_000u32).map(|i| (i % 251) as u8).collect();
    let chunk = Chunk {
        index: 0,
        raw: 0..100_000,
        sha256: [7; 32],
        packed: packed.clone(),
    };
    let duplicate = conn.send_chunk("r1", &chunk, T).unwrap();
    assert!(!duplicate);
    let seen = r.seen.lock().unwrap();
    assert_eq!(seen.chunk_frames, vec![MAX_DATA, 70_000 - MAX_DATA]);
    assert_eq!(seen.chunk_data, packed);
}

#[test]
fn too_large_message_is_refused() {
    let r = with_key();
    let (conn, _) = Connection::open(r.addr, &keyed(KEY_ID, KEY), T).unwrap();
    let big = "x".repeat(70_000);
    let err = conn
        .request_json(obj(json!({"type": "echo", "value": big})), T)
        .unwrap_err();
    assert!(matches!(err, ClientError::Protocol(_)), "{err:?}");
    // Nothing was sent, so the connection still works.
    conn.request(Request::State, T).unwrap();
}

#[test]
fn pair_returns_the_key() {
    let r = Responder::start(Config::default());
    let key = pair(r.addr, "Test app", T).unwrap();
    assert_eq!(Some(key.key), r.box_key());
    assert_eq!(key.key_id, PAIRED_KEY_ID);
    assert_eq!(key.box_id, BOX_ID);
    let (conn, hello) = Connection::open(r.addr, &Credentials::Key(key), T).unwrap();
    assert_eq!(hello.box_info.id, BOX_ID);
    conn.close();
}

#[test]
fn pair_sends_kem_and_ek() {
    let r = Responder::start(Config::default());
    pair(r.addr, "Test app", T).unwrap();
    let msg = r.seen.lock().unwrap().pair.clone().unwrap();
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
    let r = Responder::start(Config {
        corrupt_ct: true,
        ..Config::default()
    });
    assert_eq!(
        pair(r.addr, "Test app", T).unwrap_err(),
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
