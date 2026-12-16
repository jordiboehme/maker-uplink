//! A minimal box side for the connection tests. Test-only: Task 5 replaces it
//! with the fake box.

#![allow(dead_code)]

use std::collections::HashMap;
use std::io::Read;
use std::net::{Shutdown, SocketAddr, TcpListener, TcpStream};
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

use base64::Engine as _;
use base64::engine::general_purpose::STANDARD;
use maker_uplink_client::kem;
use maker_uplink_client::wire::{
    AppIntro, BoxIntro, IntroStatus, MAX_DATA, PAIRING_PSK, Plain, read_frame, write_frame,
};
use serde_json::{Value, json};

pub const BOX_ID: &str = "a1b2c3d4e5f6";
pub const PAIRED_KEY_ID: [u8; 16] = [0x42; 16];

#[derive(Default, Clone)]
pub struct Config {
    pub pairing_closed: bool,
    pub keys: Vec<([u8; 16], [u8; 32])>,
    /// Change one byte of `ct` in `paired`.
    pub corrupt_ct: bool,
    /// Close a connection after this long without a frame from the app
    /// (the box does this after 30 s).
    pub idle_close: Option<std::time::Duration>,
}

#[derive(Default)]
pub struct Seen {
    keys: HashMap<[u8; 16], [u8; 32]>,
    /// The last `pair` request.
    pub pair: Option<Value>,
    /// The key the box stored in the last pairing.
    pub box_key: Option<[u8; 32]>,
    /// An `echo` with `hold: true` arrived and waits.
    pub echo_held: bool,
    /// The handshake hash of the last connection.
    pub handshake_hash: Option<[u8; 32]>,
    /// Data frame sizes and the joined data of the last chunk.
    pub chunk_frames: Vec<usize>,
    pub chunk_data: Vec<u8>,
}

pub struct Responder {
    pub addr: SocketAddr,
    pub seen: Arc<Mutex<Seen>>,
}

impl Responder {
    pub fn start(config: Config) -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let seen = Arc::new(Mutex::new(Seen::default()));
        seen.lock().unwrap().keys = config.keys.iter().copied().collect();
        let shared = seen.clone();
        thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(stream) = stream else { return };
                let seen = shared.clone();
                let config = config.clone();
                thread::spawn(move || serve(stream, &config, &seen));
            }
        });
        Self { addr, seen }
    }

    pub fn box_key(&self) -> Option<[u8; 32]> {
        self.seen.lock().unwrap().box_key
    }
}

pub fn hello() -> Value {
    let path = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../docs/vectors/messages.json");
    let all: Vec<Value> = serde_json::from_str(&std::fs::read_to_string(path).unwrap()).unwrap();
    let mut hello = all.into_iter().find(|m| m["name"] == "hello").unwrap()["message"].clone();
    hello["box"]["id"] = BOX_ID.into();
    hello
}

struct Tx {
    stream: TcpStream,
    ts: snow::TransportState,
}

impl Tx {
    fn send(&mut self, plain: &Plain) {
        let mut buf = vec![0u8; 65535];
        let n = self.ts.write_message(&plain.encode(), &mut buf).unwrap();
        let _ = write_frame(&mut self.stream, &buf[..n]);
    }
}

fn send(tx: &Mutex<Tx>, v: Value) {
    tx.lock().unwrap().send(&Plain::Json(v));
}

fn recv(r: &mut TcpStream, tx: &Mutex<Tx>) -> Option<Plain> {
    let frame = read_frame(r).ok()?;
    let mut buf = vec![0u8; 65535];
    let n = tx.lock().unwrap().ts.read_message(&frame, &mut buf).ok()?;
    Plain::decode(&buf[..n]).ok()
}

fn serve(mut stream: TcpStream, config: &Config, seen: &Mutex<Seen>) {
    // Intro.
    let mut head = [0u8; 5];
    if stream.read_exact(&mut head).is_err() {
        return;
    }
    let mut rest = vec![0u8; usize::from(head[4]) + 16];
    if stream.read_exact(&mut rest).is_err() {
        return;
    }
    let mut app_bytes = head.to_vec();
    app_bytes.extend_from_slice(&rest);
    let app = AppIntro::decode(&app_bytes).unwrap();
    let psk = if app.key_id == [0; 16] {
        (!config.pairing_closed).then_some(PAIRING_PSK)
    } else {
        seen.lock().unwrap().keys.get(&app.key_id).copied()
    };
    let status = match psk {
        Some(_) => IntroStatus::Ok,
        None if app.key_id == [0; 16] => IntroStatus::PairingClosed,
        None => IntroStatus::UnknownKey,
    };
    let box_intro = BoxIntro {
        status,
        version: if status == IntroStatus::Ok { 1 } else { 0 },
        versions: vec![1],
    };
    let box_bytes = box_intro.encode();
    if write_frame_raw(&mut stream, &box_bytes).is_err() {
        return;
    }
    let Some(psk) = psk else { return };

    // Noise.
    let mut prologue = b"maker-uplink/1".to_vec();
    prologue.extend_from_slice(&app_bytes);
    prologue.extend_from_slice(&box_bytes);
    let mut hs = snow::Builder::new("Noise_NNpsk0_25519_ChaChaPoly_SHA256".parse().unwrap())
        .psk(0, &psk)
        .unwrap()
        .prologue(&prologue)
        .unwrap()
        .build_responder()
        .unwrap();
    let mut buf = vec![0u8; 65535];
    let Ok(msg1) = read_frame(&mut stream) else {
        return;
    };
    if hs.read_message(&msg1, &mut buf).is_err() {
        // A wrong PSK: close.
        let _ = stream.shutdown(Shutdown::Both);
        return;
    }
    let n = hs.write_message(&[], &mut buf).unwrap();
    if write_frame(&mut stream, &buf[..n]).is_err() {
        return;
    }
    let hh: [u8; 32] = hs.get_handshake_hash().try_into().unwrap();
    seen.lock().unwrap().handshake_hash = Some(hh);
    let ts = hs.into_transport_mode().unwrap();
    let mut reader = stream.try_clone().unwrap();
    if config.idle_close.is_some() {
        reader.set_read_timeout(config.idle_close).unwrap();
    }
    let tx = Arc::new(Mutex::new(Tx { stream, ts }));
    send(&tx, hello());

    let mut held: Option<Value> = None;
    while let Some(plain) = recv(&mut reader, &tx) {
        let Plain::Json(msg) = plain else {
            continue;
        };
        let req = msg["req"].clone();
        match msg["type"].as_str().unwrap_or("") {
            "state" => send(
                &tx,
                json!({"type": "ok", "req": req, "state": hello()["state"]}),
            ),
            // `hold: true` keeps the answer back until the next echo was answered.
            "echo" => {
                let answer = json!({"type": "ok", "req": req, "value": msg["value"]});
                if msg["hold"] == true {
                    held = Some(answer);
                    seen.lock().unwrap().echo_held = true;
                } else {
                    send(&tx, answer);
                    if let Some(h) = held.take() {
                        send(&tx, h);
                    }
                }
            }
            "hold" => send(
                &tx,
                json!({"type": "error", "req": req, "code": "busy",
                       "message": "Another app holds the box.",
                       "holder": {"job_id": "j9", "job_name": "Stickers", "holder_name": "Laptop"}}),
            ),
            "start" => send(
                &tx,
                json!({"type": "error", "req": req, "code": "state", "message": "No run is loaded."}),
            ),
            // Never answered.
            "park" => {}
            "hang" => {
                thread::sleep(Duration::from_millis(200));
                let _ = reader.shutdown(Shutdown::Both);
                return;
            }
            "chunk" => {
                let packed = msg["packed_size"].as_u64().unwrap() as usize;
                let frames = packed.div_ceil(MAX_DATA);
                let mut sizes = Vec::new();
                let mut data = Vec::new();
                for _ in 0..frames {
                    match recv(&mut reader, &tx) {
                        Some(Plain::Data(d)) => {
                            sizes.push(d.len());
                            data.extend_from_slice(&d);
                        }
                        _ => return,
                    }
                }
                {
                    let mut s = seen.lock().unwrap();
                    s.chunk_frames = sizes;
                    s.chunk_data = data;
                }
                send(&tx, json!({"type": "ok", "req": req, "duplicate": false}));
            }
            "pair" => {
                seen.lock().unwrap().pair = Some(msg.clone());
                let ek = msg["ek"].as_str().and_then(|s| STANDARD.decode(s).ok());
                let (Some(ek), true) = (ek, msg["kem"] == kem::KEM_NAME) else {
                    send(
                        &tx,
                        json!({"type": "error", "req": req, "code": "kem", "message": "No ML-KEM-1024 key."}),
                    );
                    continue;
                };
                let seed: [u8; 32] = std::array::from_fn(|i| 0x40 + i as u8);
                let Ok((mut ct, ss)) = kem::encapsulate(&ek, seed) else {
                    send(
                        &tx,
                        json!({"type": "error", "req": req, "code": "kem", "message": "The key is not valid."}),
                    );
                    continue;
                };
                send(&tx, json!({"type": "ok", "req": req}));
                send(&tx, json!({"type": "pair_wait"}));
                thread::sleep(Duration::from_millis(100));
                let box_random: [u8; 32] = std::array::from_fn(|i| 0x60 + i as u8);
                let key = kem::derive_key(&hh, &ss, &box_random, &ek, &ct);
                {
                    let mut s = seen.lock().unwrap();
                    s.keys.insert(PAIRED_KEY_ID, key);
                    s.box_key = Some(key);
                }
                if config.corrupt_ct {
                    ct[0] ^= 0x01;
                }
                let key_id: String = PAIRED_KEY_ID.iter().map(|b| format!("{b:02x}")).collect();
                send(
                    &tx,
                    json!({"type": "paired", "key_id": key_id,
                           "box_random": STANDARD.encode(box_random), "ct": STANDARD.encode(&ct)}),
                );
            }
            _ => send(
                &tx,
                json!({"type": "error", "req": req, "code": "unknown_type", "message": "Unknown type."}),
            ),
        }
    }
}

fn write_frame_raw(stream: &mut TcpStream, bytes: &[u8]) -> std::io::Result<()> {
    use std::io::Write;
    stream.write_all(bytes)
}
