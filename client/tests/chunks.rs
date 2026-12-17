use std::path::PathBuf;

use maker_uplink_client::chunks::{ChunkError, Framing, prepare_run, split_commands, unpack};
use serde_json::Value;
use sha2::{Digest, Sha256};

const BIG: usize = 1 << 20;

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
        .collect()
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

fn sha(b: &[u8]) -> [u8; 32] {
    Sha256::digest(b).into()
}

fn vectors() -> Vec<Value> {
    let path = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../docs/vectors/chunks.json");
    serde_json::from_str(&std::fs::read_to_string(path).unwrap()).unwrap()
}

fn vector_run(name_part: &str) -> (Vec<u8>, usize) {
    let v = vectors()
        .into_iter()
        .find(|v| v["name"].as_str().unwrap().contains(name_part))
        .unwrap();
    (
        unhex(v["run_hex"].as_str().unwrap()),
        v["chunk_max_bytes"].as_u64().unwrap() as usize,
    )
}

/// Deterministic incompressible bytes (xorshift64*), no 0x03 or 0x1b inside.
fn noise(n: usize) -> Vec<u8> {
    let mut x: u64 = 0x9e37_79b9_7f4a_7c15;
    let mut out = Vec::with_capacity(n);
    while out.len() < n {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        let b = (x.wrapping_mul(0x2545_f491_4f6c_dd1d) >> 56) as u8;
        if b != 0x03 && b != 0x1b {
            out.push(b);
        }
    }
    out
}

#[test]
fn chunk_vectors_match() {
    for v in vectors() {
        let name = v["name"].as_str().unwrap();
        let run = unhex(v["run_hex"].as_str().unwrap());
        let max = v["chunk_max_bytes"].as_u64().unwrap() as usize;
        let p = prepare_run(&run, Framing::Gpgl, max, BIG).unwrap();
        let want_b: Vec<(usize, usize)> = v["boundaries"]
            .as_array()
            .unwrap()
            .iter()
            .map(|b| {
                (
                    b[0].as_u64().unwrap() as usize,
                    b[1].as_u64().unwrap() as usize,
                )
            })
            .collect();
        let got_b: Vec<(usize, usize)> =
            p.chunks.iter().map(|c| (c.raw.start, c.raw.end)).collect();
        assert_eq!(got_b, want_b, "{name}");
        let want_h: Vec<&str> = v["sha256s"]
            .as_array()
            .unwrap()
            .iter()
            .map(|h| h.as_str().unwrap())
            .collect();
        let got_h: Vec<String> = p.chunks.iter().map(|c| hex(&c.sha256)).collect();
        assert_eq!(got_h, want_h, "{name}");
        for (i, c) in p.chunks.iter().enumerate() {
            assert_eq!(c.index as usize, i, "{name}");
        }
        assert_eq!(p.size, run.len() as u64, "{name}");
        assert_eq!(p.sha256, sha(&run), "{name}");
    }
}

#[test]
fn exact_multiple_has_no_empty_chunk() {
    let (run, max) = vector_run("exact multiple");
    assert_eq!(run.len(), 30);
    let p = prepare_run(&run, Framing::Gpgl, max, BIG).unwrap();
    assert_eq!(p.chunks.len(), 3);
    assert!(p.chunks.iter().all(|c| !c.raw.is_empty()));
}

#[test]
fn single_command_run() {
    let p = prepare_run(b"H\x03", Framing::Gpgl, 100, BIG).unwrap();
    assert_eq!(p.chunks.len(), 1);
    assert_eq!(p.chunks[0].raw, 0..2);
}

#[test]
fn esc_command_is_two_bytes() {
    assert_eq!(
        split_commands(Framing::Gpgl, &[0x1b, 0x04, b'H', 0x03]).unwrap(),
        vec![0..2, 2..4]
    );
    // ESC followed by ETX: the ETX is the second byte, not the end of a command.
    assert_eq!(
        split_commands(Framing::Gpgl, &[0x1b, 0x03, b'H', 0x03]).unwrap(),
        vec![0..2, 2..4]
    );
}

#[test]
fn unterminated_tail_is_an_error() {
    let err = split_commands(Framing::Gpgl, b"H\x03M1,1").unwrap_err();
    assert_eq!(err, ChunkError::UnterminatedCommand { offset: 2 });
    assert!(!err.to_string().contains('\u{2014}'));
    let err = prepare_run(b"H\x03M1,1", Framing::Gpgl, 100, BIG).unwrap_err();
    assert_eq!(err, ChunkError::UnterminatedCommand { offset: 2 });
}

#[test]
fn lone_trailing_esc_is_an_error() {
    let err = split_commands(Framing::Gpgl, &[b'H', 0x03, 0x1b]).unwrap_err();
    assert_eq!(err, ChunkError::UnterminatedCommand { offset: 2 });
    assert_eq!(
        prepare_run(&[0x1b], Framing::Gpgl, 100, BIG).unwrap_err(),
        ChunkError::UnterminatedCommand { offset: 0 }
    );
}

#[test]
fn framing_parses_from_text() {
    assert_eq!("gpgl".parse::<Framing>().unwrap(), Framing::Gpgl);
    assert!("other".parse::<Framing>().is_err());
}

#[test]
fn unpack_round_trips() {
    let mut run = Vec::new();
    for i in 0..200 {
        run.extend_from_slice(format!("M{i},{}\x03", i * 2).as_bytes());
    }
    let p = prepare_run(&run, Framing::Gpgl, 300, BIG).unwrap();
    assert!(p.chunks.len() > 1);
    for c in &p.chunks {
        assert_eq!(unpack(&c.packed).unwrap(), &run[c.raw.clone()]);
        assert_eq!(c.sha256, sha(&run[c.raw.clone()]));
    }
}

#[test]
fn too_big_to_pack_is_split() {
    let mut run = Vec::new();
    for block in noise(1600).chunks(200) {
        run.extend_from_slice(block);
        run.push(0x03);
    }
    let whole = prepare_run(&run, Framing::Gpgl, 4000, BIG).unwrap();
    assert_eq!(whole.chunks.len(), 1);
    assert!(
        whole.chunks[0].packed.len() > 600,
        "{}",
        whole.chunks[0].packed.len()
    );
    let slot = 600;
    let p = prepare_run(&run, Framing::Gpgl, 4000, slot).unwrap();
    assert!(p.chunks.len() > 1);
    let mut next = 0;
    for (i, c) in p.chunks.iter().enumerate() {
        assert_eq!(c.index as usize, i);
        assert_eq!(c.raw.start, next);
        next = c.raw.end;
        assert!(
            c.packed.len() <= slot,
            "chunk {i} packs to {}",
            c.packed.len()
        );
        assert_eq!(unpack(&c.packed).unwrap(), &run[c.raw.clone()]);
    }
    assert_eq!(next, run.len());
}

#[test]
fn command_larger_than_limit_is_an_error() {
    let run = b"M1,1\x03M100,100,100\x03";
    let err = prepare_run(run, Framing::Gpgl, 10, BIG).unwrap_err();
    assert_eq!(err, ChunkError::CommandTooLarge { offset: 5, len: 13 });
    assert!(!err.to_string().contains('\u{2014}'));
}

#[test]
fn command_over_64_kib_is_an_error_for_every_driver() {
    // The box refuses a command over 65536 bytes (ETX included), whatever
    // chunk_max_bytes and slot_bytes are.
    let mut exact = vec![b'A'; 65535];
    exact.push(0x03);
    let p = prepare_run(&exact, Framing::Gpgl, 8 << 20, 2 << 20).unwrap();
    assert_eq!(p.chunks.len(), 1);
    let mut over = b"M1,1\x03".to_vec();
    over.extend(vec![b'A'; 65536]);
    over.push(0x03);
    let err = prepare_run(&over, Framing::Gpgl, 8 << 20, 2 << 20).unwrap_err();
    assert_eq!(
        err,
        ChunkError::CommandTooLarge {
            offset: 5,
            len: 65537
        }
    );
}

#[test]
fn command_that_cannot_fit_a_slot_is_an_error() {
    let mut run = noise(500);
    run.push(0x03);
    let err = prepare_run(&run, Framing::Gpgl, 1000, 100).unwrap_err();
    assert!(matches!(err, ChunkError::CommandTooLarge { offset: 0, .. }));
}

#[test]
fn empty_run_is_an_error() {
    assert_eq!(
        prepare_run(&[], Framing::Gpgl, 100, BIG).unwrap_err(),
        ChunkError::Empty
    );
}
