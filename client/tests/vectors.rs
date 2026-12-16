use std::io::{Cursor, ErrorKind};
use std::path::PathBuf;

use maker_uplink_client::messages::{BoxMsg, ErrorCode, Hello, PairFailReason, Request, State};
use maker_uplink_client::wire::{
    AppIntro, BoxIntro, IntroStatus, MAX_DATA, PAIRING_PSK, PORT, Plain, VERSIONS, WireError,
    read_frame, write_frame,
};
use serde_json::Value;

fn vector(name: &str) -> Value {
    let path = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("../docs/vectors")
        .join(name);
    let text = std::fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
    serde_json::from_str(&text).unwrap()
}

fn unhex(s: &str) -> Vec<u8> {
    assert!(s.len().is_multiple_of(2));
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
        .collect()
}

fn status(n: u64) -> IntroStatus {
    match n {
        0 => IntroStatus::Ok,
        1 => IntroStatus::NoCommonVersion,
        2 => IntroStatus::UnknownKey,
        3 => IntroStatus::PairingClosed,
        4 => IntroStatus::Busy,
        _ => panic!("status {n}"),
    }
}

#[test]
fn constants_match_the_protocol() {
    assert_eq!(PORT, 6060);
    assert_eq!(VERSIONS, &[1]);
    assert_eq!(MAX_DATA, 65518);
}

#[test]
fn intro_vectors_round_trip() {
    let v = vector("intro.json");
    let entries = v.as_array().unwrap();
    assert!(!entries.is_empty());
    for e in entries {
        let name = e["name"].as_str().unwrap();
        let app = AppIntro {
            versions: e["app_versions"]
                .as_array()
                .unwrap()
                .iter()
                .map(|x| x.as_u64().unwrap() as u8)
                .collect(),
            key_id: unhex(e["key_id_hex"].as_str().unwrap()).try_into().unwrap(),
        };
        let app_bytes = unhex(e["app_bytes_hex"].as_str().unwrap());
        assert_eq!(app.encode(), app_bytes, "{name}: app encode");
        assert_eq!(
            AppIntro::decode(&app_bytes).unwrap(),
            app,
            "{name}: app decode"
        );

        let b = BoxIntro {
            status: status(e["box_status"].as_u64().unwrap()),
            version: e["box_version"].as_u64().unwrap() as u8,
            versions: e["box_versions"]
                .as_array()
                .unwrap()
                .iter()
                .map(|x| x.as_u64().unwrap() as u8)
                .collect(),
        };
        let box_bytes = unhex(e["box_bytes_hex"].as_str().unwrap());
        assert_eq!(b.encode(), box_bytes, "{name}: box encode");
        assert_eq!(
            BoxIntro::decode(&box_bytes).unwrap(),
            b,
            "{name}: box decode"
        );
    }
}

#[test]
fn truncated_intro_is_an_error() {
    let app = unhex("4d4b55500101101112131415161718191a1b1c1d1e1f");
    for len in 0..app.len() {
        assert!(AppIntro::decode(&app[..len]).is_err(), "app len {len}");
    }
    let boxed = unhex("4d4b555000010101");
    for len in 0..boxed.len() {
        assert!(BoxIntro::decode(&boxed[..len]).is_err(), "box len {len}");
    }
    assert_eq!(AppIntro::decode(&app[..3]), Err(WireError::Truncated));
}

#[test]
fn bad_intros_are_errors() {
    assert_eq!(
        AppIntro::decode(&unhex("4e4b55500101101112131415161718191a1b1c1d1e1f")),
        Err(WireError::BadMagic)
    );
    // zero versions
    assert!(AppIntro::decode(&unhex("4d4b555000101112131415161718191a1b1c1d1e1f2021")).is_err());
    // trailing byte
    assert!(AppIntro::decode(&unhex("4d4b55500101101112131415161718191a1b1c1d1e1f00")).is_err());
    // unknown status
    assert!(BoxIntro::decode(&unhex("4d4b555009010101")).is_err());
    // versions not strictly ascending
    for versions in ["0201", "0101"] {
        let bytes = unhex(&format!(
            "4d4b555002{versions}101112131415161718191a1b1c1d1e1f"
        ));
        assert_eq!(
            AppIntro::decode(&bytes),
            Err(WireError::BadVersions),
            "{versions}"
        );
    }
}

#[test]
fn pairing_psk_matches_vector() {
    let v = vector("frames.json");
    assert_eq!(
        PAIRING_PSK.to_vec(),
        unhex(v["pairing_psk_hex"].as_str().unwrap())
    );
}

#[test]
fn frame_vectors_round_trip() {
    let v = vector("frames.json");
    let frames = v["frames"].as_array().unwrap();
    assert!(!frames.is_empty());
    for f in frames {
        let name = f["name"].as_str().unwrap();
        let payload = unhex(f["payload_hex"].as_str().unwrap());
        let plaintext = unhex(f["plaintext_hex"].as_str().unwrap());
        let plain = Plain::decode(&plaintext).unwrap_or_else(|e| panic!("{name}: {e}"));
        match (f["kind"].as_u64().unwrap(), &plain) {
            (1, Plain::Json(value)) => {
                assert_eq!(
                    *value,
                    serde_json::from_slice::<Value>(&payload).unwrap(),
                    "{name}"
                );
            }
            (2, Plain::Data(data)) => assert_eq!(*data, payload, "{name}"),
            other => panic!("{name}: wrong kind {other:?}"),
        }
        let encoded = plain.encode();
        assert_eq!(Plain::decode(&encoded).unwrap(), plain, "{name}: re-decode");
        if f["kind"] == 2 {
            assert_eq!(encoded, plaintext, "{name}: data bytes are exact");
        }

        let mut wire = Vec::new();
        write_frame(&mut wire, &plaintext).unwrap();
        assert_eq!(wire.len(), plaintext.len() + 2, "{name}");
        assert_eq!(
            &wire[..2],
            &(plaintext.len() as u16).to_be_bytes(),
            "{name}"
        );
        assert_eq!(
            read_frame(&mut Cursor::new(wire)).unwrap(),
            plaintext,
            "{name}"
        );
    }
}

#[test]
fn bad_plain_is_an_error() {
    assert!(Plain::decode(&[]).is_err());
    assert!(Plain::decode(&[3, 1, 2]).is_err());
    assert!(Plain::decode(b"\x01not json").is_err());
}

#[test]
fn oversized_frame_is_refused() {
    let mut out = Vec::new();
    let err = write_frame(&mut out, &vec![0u8; 65536]).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::InvalidInput);
    assert!(out.is_empty());
    write_frame(&mut out, &vec![0u8; 65535]).unwrap();
}

#[test]
fn truncated_frame_is_an_error() {
    let err = read_frame(&mut Cursor::new(vec![0, 5, 1, 2])).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::UnexpectedEof);
}

#[test]
fn every_example_message_parses() {
    let v = vector("messages.json");
    let mut boxed = 0;
    let mut app = 0;
    for m in v.as_array().unwrap() {
        let name = m["name"].as_str().unwrap();
        let message = m["message"].clone();
        match m["direction"].as_str().unwrap() {
            "box" => {
                let parsed =
                    BoxMsg::from_json(message.clone()).unwrap_or_else(|e| panic!("{name}: {e}"));
                assert_eq!(parsed.to_json(), message, "{name}: box round trip");
                boxed += 1;
            }
            "app" => {
                let req = message["req"].as_u64().unwrap() as u32;
                let request: Request = serde_json::from_value(message.clone())
                    .unwrap_or_else(|e| panic!("{name}: {e}"));
                assert_eq!(request.to_json(req), message, "{name}");
                app += 1;
            }
            other => panic!("direction {other}"),
        }
    }
    assert!(boxed > 20 && app > 10);
}

#[test]
fn hello_without_kems_defaults_to_empty_and_unknown_fields_are_ignored() {
    let mut v = vector("messages.json").as_array().unwrap()[0]["message"].clone();
    v.as_object_mut().unwrap().remove("kems");
    v["something_new"] = Value::from(7);
    v["box"]["extra"] = Value::from("x");
    match BoxMsg::from_json(v).unwrap() {
        BoxMsg::Hello(Hello { kems, .. }) => assert!(kems.is_empty()),
        other => panic!("{other:?}"),
    }
}

#[test]
fn unknown_box_type_is_an_error() {
    assert!(BoxMsg::from_json(serde_json::json!({"type": "nope"})).is_err());
    assert!(BoxMsg::from_json(serde_json::json!({"req": 1})).is_err());
}

#[test]
fn unknown_error_code_still_answers_the_request() {
    let m = BoxMsg::from_json(
        serde_json::json!({"type":"error","req":42,"code":"brand_new","message":"x"}),
    )
    .unwrap();
    match m {
        BoxMsg::Error { req, code, .. } => {
            assert_eq!(req, 42);
            assert_eq!(code, ErrorCode::Unknown);
        }
        other => panic!("{other:?}"),
    }
}

#[test]
fn unknown_state_parses() {
    let mut v = vector("messages.json").as_array().unwrap()[2]["message"].clone();
    v["state"] = Value::from("warp_speed");
    match BoxMsg::from_json(v).unwrap() {
        BoxMsg::State(s) => assert_eq!(s.state, State::Unknown),
        other => panic!("{other:?}"),
    }
}

#[test]
fn unknown_pair_fail_reason_parses() {
    match BoxMsg::from_json(serde_json::json!({"type":"pair_failed","reason":"gremlins"})).unwrap()
    {
        BoxMsg::PairFailed { reason } => assert_eq!(reason, PairFailReason::Unknown),
        other => panic!("{other:?}"),
    }
}

#[test]
fn known_values_never_serialize_as_unknown() {
    assert_eq!(
        serde_json::to_value(State::NoMachine).unwrap(),
        "no_machine"
    );
    assert_eq!(serde_json::to_value(ErrorCode::Kem).unwrap(), "kem");
    assert_eq!(serde_json::to_value(PairFailReason::Full).unwrap(), "full");
}

#[test]
fn state_answer_is_an_ok_with_state() {
    let v = vector("messages.json");
    let m = v
        .as_array()
        .unwrap()
        .iter()
        .find(|m| m["name"] == "answer ok with state")
        .unwrap();
    let parsed = BoxMsg::from_json(m["message"].clone()).unwrap();
    assert!(matches!(parsed, BoxMsg::Ok { req: 2, .. }));
    let state = parsed.answer_state().unwrap().unwrap();
    assert_eq!(state.state, State::Idle);
    assert!(
        BoxMsg::Ok {
            req: 1,
            extra: Default::default()
        }
        .answer_state()
        .is_none()
    );
}
