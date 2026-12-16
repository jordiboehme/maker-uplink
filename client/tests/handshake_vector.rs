//! Makes `docs/vectors/handshake.json` with snow and fixed ephemeral keys.
//!
//! Run with `UPDATE_VECTORS=1` to write the file. Without it, the test checks
//! that the file equals what snow makes.

use std::path::PathBuf;

use maker_uplink_client::conn::NOISE_PARAMS;
use maker_uplink_client::wire::PAIRING_PSK;
use serde_json::{Value, json};

const PROLOGUE: &[u8] = b"maker-uplink/1";
const KEYED_PSK: [u8; 32] = [0x42; 32];

fn vectors_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../docs/vectors")
}

fn vector(name: &str) -> Value {
    let path = vectors_dir().join(name);
    let text = std::fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
    serde_json::from_str(&text).unwrap()
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn unhex(s: &str) -> Vec<u8> {
    assert!(s.len().is_multiple_of(2));
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
        .collect()
}

fn seq(start: u8) -> [u8; 32] {
    std::array::from_fn(|i| start + i as u8)
}

fn json_plain(message: &Value) -> Vec<u8> {
    let mut out = vec![0x01];
    out.extend_from_slice(&serde_json::to_vec(message).unwrap());
    out
}

fn handshake_case(
    name: &str,
    psk: &[u8; 32],
    app_intro: &[u8],
    box_intro: &[u8],
    hello: &Value,
) -> Value {
    let init_e = seq(0x00);
    let resp_e = seq(0x20);
    let mut prologue = PROLOGUE.to_vec();
    prologue.extend_from_slice(app_intro);
    prologue.extend_from_slice(box_intro);

    let mut app = snow::Builder::new(NOISE_PARAMS.parse().unwrap())
        .psk(0, psk)
        .unwrap()
        .prologue(&prologue)
        .unwrap()
        .fixed_ephemeral_key_for_testing_only(&init_e)
        .build_initiator()
        .unwrap();
    let mut boxx = snow::Builder::new(NOISE_PARAMS.parse().unwrap())
        .psk(0, psk)
        .unwrap()
        .prologue(&prologue)
        .unwrap()
        .fixed_ephemeral_key_for_testing_only(&resp_e)
        .build_responder()
        .unwrap();

    let mut buf = vec![0u8; 65535];
    let mut scratch = vec![0u8; 65535];
    let n = app.write_message(&[], &mut buf).unwrap();
    let msg1 = buf[..n].to_vec();
    assert_eq!(boxx.read_message(&msg1, &mut scratch).unwrap(), 0);
    let n = boxx.write_message(&[], &mut buf).unwrap();
    let msg2 = buf[..n].to_vec();
    assert_eq!(app.read_message(&msg2, &mut scratch).unwrap(), 0);
    let hash = app.get_handshake_hash().to_vec();
    assert_eq!(hash, boxx.get_handshake_hash());

    let mut app = app.into_transport_mode().unwrap();
    let mut boxx = boxx.into_transport_mode().unwrap();

    let mut transport = Vec::new();
    let mut app_plain = vec![0x01];
    app_plain.extend_from_slice(br#"{"type":"state","req":1}"#);
    let n = app.write_message(&app_plain, &mut buf).unwrap();
    let app_cipher = buf[..n].to_vec();
    let m = boxx.read_message(&app_cipher, &mut scratch).unwrap();
    assert_eq!(scratch[..m], app_plain[..]);
    transport.push(json!({
        "from": "app",
        "plaintext_hex": hex(&app_plain),
        "ciphertext_hex": hex(&app_cipher),
    }));

    let box_plain = json_plain(hello);
    let n = boxx.write_message(&box_plain, &mut buf).unwrap();
    let box_cipher = buf[..n].to_vec();
    let m = app.read_message(&box_cipher, &mut scratch).unwrap();
    assert_eq!(scratch[..m], box_plain[..]);
    transport.push(json!({
        "from": "box",
        "plaintext_hex": hex(&box_plain),
        "ciphertext_hex": hex(&box_cipher),
    }));

    json!({
        "name": name,
        "psk_hex": hex(psk),
        "app_intro_hex": hex(app_intro),
        "box_intro_hex": hex(box_intro),
        "prologue_hex": hex(&prologue),
        "init_ephemeral_hex": hex(&init_e),
        "resp_ephemeral_hex": hex(&resp_e),
        "msg1_hex": hex(&msg1),
        "msg2_hex": hex(&msg2),
        "handshake_hash_hex": hex(&hash),
        "transport": transport,
    })
}

fn make_vector() -> Value {
    let intro = vector("intro.json");
    let intro = intro.as_array().unwrap();
    let first = &intro[0];
    assert_eq!(
        first["box_status"].as_u64(),
        Some(0),
        "the first intro case must be ok"
    );
    let app_intro = unhex(first["app_bytes_hex"].as_str().unwrap());
    let box_intro = unhex(first["box_bytes_hex"].as_str().unwrap());

    let messages = vector("messages.json");
    let hello = messages
        .as_array()
        .unwrap()
        .iter()
        .find(|m| m["direction"] == "box" && m["message"]["type"] == "hello")
        .map(|m| m["message"].clone())
        .unwrap();

    json!({
        "cases": [
            handshake_case("pairing psk", &PAIRING_PSK, &app_intro, &box_intro, &hello),
            handshake_case("keyed psk", &KEYED_PSK, &app_intro, &box_intro, &hello),
        ]
    })
}

#[test]
fn handshake_vector_matches_snow() {
    let made = make_vector();
    let path = vectors_dir().join("handshake.json");
    if std::env::var_os("UPDATE_VECTORS").is_some_and(|v| v == "1") {
        let mut text = serde_json::to_string_pretty(&made).unwrap();
        text.push('\n');
        std::fs::write(&path, text).unwrap();
    }
    assert_eq!(vector("handshake.json"), made);
}
