//! The client against the real core, in the host box (`core/host/uplink_box.cpp`).
//!
//! Set `UPLINK_BOX_BIN` to the `uplink-box` binary. Without it each test prints
//! a skip line and passes, so a plain `cargo test` needs no C++ build.

use std::io::{BufRead, BufReader, Write};
use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::mpsc::{self, Receiver};
use std::thread;
use std::time::{Duration, Instant};

use maker_uplink_client::chunks::{Framing, prepare_run};
use maker_uplink_client::messages::{BoxMsg, ErrorCode, Request, State, StateMsg};
use maker_uplink_client::wire::IntroStatus;
use maker_uplink_client::{
    ClientError, Connection, Credentials, PairedKey, RunSender, RunSpec, pair_with,
};
use sha2::{Digest, Sha256};

const T: Duration = Duration::from_secs(60);

/// The box binary, or None (the test is skipped).
fn box_bin() -> Option<PathBuf> {
    std::env::var_os("UPLINK_BOX_BIN").map(PathBuf::from)
}

macro_rules! need_box {
    () => {
        match box_bin() {
            Some(bin) => bin,
            None => {
                eprintln!("skipped: UPLINK_BOX_BIN is not set");
                return;
            }
        }
    };
}

/// A state folder that is removed again, also when a test fails.
struct StateDir(PathBuf);

impl StateDir {
    fn new() -> Self {
        static N: AtomicU32 = AtomicU32::new(0);
        let dir = std::env::temp_dir().join(format!(
            "uplink-against-core-{}-{}",
            std::process::id(),
            N.fetch_add(1, Ordering::Relaxed)
        ));
        std::fs::create_dir_all(&dir).unwrap();
        Self(dir)
    }

    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for StateDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

/// A running host box. It is killed when the value is dropped.
struct BoxProc {
    child: Child,
    stdin: ChildStdin,
    lines: Receiver<String>,
    addr: SocketAddr,
}

impl BoxProc {
    fn start(bin: &Path, dir: &StateDir, speed: u64) -> Self {
        let mut child = Command::new(bin)
            .args(["--port", "0", "--speed", &speed.to_string(), "--state-dir"])
            .arg(dir.path())
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .spawn()
            .expect("the box starts");
        let stdin = child.stdin.take().unwrap();
        let stdout = child.stdout.take().unwrap();
        let (tx, lines) = mpsc::channel();
        thread::spawn(move || {
            for line in BufReader::new(stdout).lines() {
                let Ok(line) = line else { break };
                if tx.send(line).is_err() {
                    break;
                }
            }
        });
        let mut me = Self {
            child,
            stdin,
            lines,
            addr: ([127, 0, 0, 1], 0).into(),
        };
        let first = me.line();
        let port = first
            .strip_prefix("listening ")
            .unwrap_or_else(|| panic!("the first line is {first:?}"));
        me.addr.set_port(port.parse().unwrap());
        me
    }

    fn line(&self) -> String {
        self.lines
            .recv_timeout(Duration::from_secs(20))
            .expect("the box printed a line")
    }

    /// A command that has no answer.
    fn send(&mut self, cmd: &str) {
        writeln!(self.stdin, "{cmd}").unwrap();
        self.stdin.flush().unwrap();
    }

    /// A command with a one-line answer. The box reads stdin in order, so the
    /// answer also tells that every earlier command was done.
    fn ask(&mut self, cmd: &str) -> String {
        self.send(cmd);
        self.line()
    }

    fn state(&mut self) -> String {
        self.ask("s")
    }

    /// Wait until the box is in `state`.
    fn wait_state(&mut self, state: &str) {
        let end = Instant::now() + Duration::from_secs(30);
        loop {
            let now = self.state();
            if now == state {
                return;
            }
            assert!(Instant::now() < end, "the box is {now}, not {state}");
            thread::sleep(Duration::from_millis(20));
        }
    }

    /// Bytes the machine accepted and their SHA-256.
    fn accepted(&mut self) -> (u64, String) {
        let line = self.ask("h");
        let mut parts = line.split(' ');
        assert_eq!(parts.next(), Some("accepted"), "{line}");
        let total = parts.next().unwrap().parse().unwrap();
        (total, parts.next().unwrap().to_string())
    }

    /// The power goes out.
    fn kill(mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}

impl Drop for BoxProc {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}

fn pair_app(bx: &mut BoxProc, name: &str) -> PairedKey {
    bx.send("l");
    let addr = bx.addr;
    let key = pair_with(addr, name, T, &mut || bx.send("p")).expect("pairing works");
    // The window closed with the pairing, and the box is quiet.
    bx.state();
    key
}

fn open(bx: &BoxProc, key: &PairedKey) -> (Connection, maker_uplink_client::messages::Hello) {
    Connection::open(bx.addr, &Credentials::Key(key.clone()), T).expect("the connection opens")
}

fn hold(conn: &Connection, holder: &str, take_over: bool) -> Result<(), ClientError> {
    conn.request(
        Request::Hold {
            job_id: format!("job-{holder}"),
            job_name: format!("Job of {holder}"),
            holder_id: format!("holder-{holder}"),
            holder_name: holder.into(),
            take_over,
        },
        T,
    )
    .map(|_| ())
}

fn sha_hex(bytes: &[u8]) -> String {
    Sha256::digest(bytes)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect()
}

/// A small, fast pseudo-random generator (xorshift64).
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
}

/// `len` bytes of noise in GPGL commands (each ends with ETX), then `H` and
/// ETX. The noise has no ESC, no ETX inside a command, and no `F` or `T`, so
/// it never holds an `FB` or `TB72`. It barely packs.
fn noise_run(len: usize, seed: u64) -> Vec<u8> {
    let mut rng = Rng(seed);
    let mut run = Vec::with_capacity(len + 8);
    while run.len() < len {
        let command_len = 100 + (rng.next() % 3000) as usize;
        let mut made = 0;
        while made < command_len {
            for b in rng.next().to_le_bytes() {
                if !matches!(b, 0x03 | 0x1b | b'F' | b'T') {
                    run.push(b);
                    made += 1;
                }
            }
        }
        run.push(0x03);
    }
    run.extend_from_slice(b"H\x03");
    run
}

/// A job that packs well: moves and draws along a path.
fn path_run(len: usize) -> Vec<u8> {
    let mut run = b"\x1b\x04FN0\x03FX10,0\x03!5,0\x03FC18\x03".to_vec();
    let mut i = 0u64;
    while run.len() + 2 < len {
        let (y, x) = (1000 + i % 500, 1000 + (i * 7) % 500);
        run.extend_from_slice(format!("D{y},{x}\x03").as_bytes());
        i += 1;
    }
    run.extend_from_slice(b"H\x03");
    run
}

fn sender(hello: &maker_uplink_client::messages::Hello, id: &str, bytes: &[u8]) -> RunSender {
    let spec = RunSpec {
        run_id: id.into(),
        name: format!("Run {id}"),
        bytes,
    };
    RunSender::prepare(&spec, hello).unwrap()
}

/// A sender with a chosen raw chunk size.
fn sender_with(
    hello: &maker_uplink_client::messages::Hello,
    id: &str,
    bytes: &[u8],
    chunk_max: usize,
) -> RunSender {
    let framing: Framing = hello.driver.framing.parse().unwrap();
    let prepared =
        prepare_run(bytes, framing, chunk_max, hello.limits.slot_bytes as usize).unwrap();
    RunSender::new(prepared, id.into(), format!("Run {id}"))
}

fn state_of(conn: &Connection) -> StateMsg {
    let answer = conn.request(Request::State, T).unwrap();
    serde_json::from_value(answer["state"].clone()).unwrap()
}

#[test]
fn pair_then_keyed_state() {
    let bin = need_box!();
    let dir = StateDir::new();
    let mut bx = BoxProc::start(&bin, &dir, 200_000);
    // No window yet: a pairing connection is refused.
    assert!(matches!(
        Connection::open(bx.addr, &Credentials::Pairing, T),
        Err(ClientError::Refused(_))
    ));
    let key = pair_app(&mut bx, "Test app");
    let (conn, hello) = open(&bx, &key);
    assert_eq!(hello.box_info.id, key.box_id);
    assert_eq!(hello.driver.name, "test");
    let state = state_of(&conn);
    assert_eq!(state.state, State::Idle);
    assert_eq!(bx.state(), "idle");
}

#[test]
fn small_run_ends_done_with_exact_bytes() {
    let bin = need_box!();
    let dir = StateDir::new();
    let mut bx = BoxProc::start(&bin, &dir, 20_000_000);
    let key = pair_app(&mut bx, "Test app");
    let (conn, hello) = open(&bx, &key);
    let run = path_run(3_000_000);
    let mut s = sender(&hello, "run-small", &run);
    hold(&conn, "a", false).unwrap();
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    let end = s.pump(&conn, &mut |_| {}).unwrap();
    assert_eq!(end.state, State::Done);
    let (total, sha) = bx.accepted();
    assert_eq!(total, run.len() as u64);
    assert_eq!(sha, sha_hex(&run));
}

#[test]
fn streamed_50_mb_run_with_a_reconnect() {
    let bin = need_box!();
    let dir = StateDir::new();
    let mut bx = BoxProc::start(&bin, &dir, 20_000_000);
    let key = pair_app(&mut bx, "Test app");
    let (conn, hello) = open(&bx, &key);
    let run = noise_run(50 * 1024 * 1024, 7);
    let mut s = sender(&hello, "run-50", &run);
    assert!(s.is_streamed());
    assert!(s.chunks_total() >= 6, "{} chunks", s.chunks_total());
    hold(&conn, "a", false).unwrap();
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    // Send chunk 2 (the third one) when the box asks for it, and no more.
    loop {
        match conn
            .pushes()
            .recv_timeout(T)
            .expect("the box wants chunk 2")
        {
            BoxMsg::Want { index, .. } if index >= 2 => break,
            _ => {}
        }
    }
    s.resume_on(&conn).unwrap();
    assert_eq!(s.chunks_sent(), 3);
    // The connection drops. The box plays the chunks it has, then stalls.
    conn.close();
    bx.wait_state("stalled");

    let (conn2, _) = open(&bx, &key);
    s.resume_on(&conn2).unwrap();
    let end = s.pump(&conn2, &mut |_| {}).unwrap();
    assert_eq!(end.state, State::Done);
    // Every byte once, in order: no chunk went to the machine twice.
    let (total, sha) = bx.accepted();
    assert_eq!(total, run.len() as u64);
    assert_eq!(sha, sha_hex(&run));
}

#[test]
fn second_app_busy_then_take_over_refused() {
    let bin = need_box!();
    let dir = StateDir::new();
    let mut bx = BoxProc::start(&bin, &dir, 200_000);
    let key_a = pair_app(&mut bx, "App A");
    let key_b = pair_app(&mut bx, "App B");
    let (a, _) = open(&bx, &key_a);
    let (b, _) = open(&bx, &key_b);
    hold(&a, "a", false).unwrap();
    for take_over in [false, true] {
        match hold(&b, "b", take_over).unwrap_err() {
            ClientError::Box {
                code: ErrorCode::Busy,
                holder: Some(holder),
                away_s,
                ..
            } => {
                assert_eq!(holder.holder_name, "a");
                // The holder is connected, so it was not away.
                assert_eq!(away_s, None);
            }
            other => panic!("take_over {take_over}: {other:?}"),
        }
    }
    // The holder is still the holder.
    assert_eq!(state_of(&b).holder.unwrap().holder_name, "a");
    // The same holder may hold again on a new connection.
    let (a2, _) = open(&bx, &key_a);
    hold(&a2, "a", false).unwrap();
}

#[test]
fn power_loss_mid_run_comes_back_failed_interrupted() {
    let bin = need_box!();
    let dir = StateDir::new();
    let mut bx = BoxProc::start(&bin, &dir, 200_000);
    let key = pair_app(&mut bx, "Test app");
    let (conn, hello) = open(&bx, &key);
    let run = path_run(60_000);
    let mut s = sender_with(&hello, "run-pl", &run, 20_000);
    assert!(s.is_streamed());
    hold(&conn, "a", false).unwrap();
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    // Nobody sends the third chunk, so the run stalls with the plotter started.
    bx.wait_state("stalled");
    drop(conn);
    bx.kill();

    let bx = BoxProc::start(&bin, &dir, 200_000);
    // The key came back with the box.
    let (conn, _) = open(&bx, &key);
    let state = state_of(&conn);
    assert_eq!(state.state, State::Failed);
    assert_eq!(state.reason.as_deref(), Some("interrupted"));
    assert_eq!(state.run_id.as_deref(), Some("run-pl"));
}

#[test]
fn unplug_and_reset_done() {
    let bin = need_box!();
    let dir = StateDir::new();
    // A slow machine, so the run is still on when it is stopped.
    let mut bx = BoxProc::start(&bin, &dir, 1_000);
    let key = pair_app(&mut bx, "Test app");
    let (conn, hello) = open(&bx, &key);
    let run = path_run(20_000);
    let mut s = sender(&hello, "run-reset", &run);
    hold(&conn, "a", false).unwrap();
    s.load(&conn).unwrap();
    s.start(&conn).unwrap();
    conn.request(
        Request::Stop {
            run_id: "run-reset".into(),
        },
        T,
    )
    .unwrap();
    assert_eq!(bx.state(), "stopped");
    let reset = || Request::ResetDone {
        run_id: "run-reset".into(),
    };
    // Not before the plotter was unplugged and plugged in again.
    assert!(matches!(
        conn.request(reset(), T),
        Err(ClientError::Box {
            code: ErrorCode::State,
            ..
        })
    ));
    bx.send("u");
    bx.send("c");
    bx.state();
    conn.request(reset(), T).unwrap();
    assert_eq!(bx.state(), "idle");
    assert_eq!(state_of(&conn).state, State::Idle);
}

#[test]
fn a_damaged_state_file_comes_back_empty_and_unpaired() {
    let bin = need_box!();
    let dir = StateDir::new();
    let mut bx = BoxProc::start(&bin, &dir, 200_000);
    let key = pair_app(&mut bx, "Test app");
    open(&bx, &key).0.close();
    bx.send("q");
    let _ = bx.child.wait();
    let file = dir.path().join("state.bin");
    assert!(file.exists());
    // A half file, as if the write had been cut.
    std::fs::OpenOptions::new()
        .write(true)
        .open(&file)
        .unwrap()
        .set_len(10)
        .unwrap();

    let bx = BoxProc::start(&bin, &dir, 200_000);
    assert_eq!(
        Connection::open(bx.addr, &Credentials::Key(key), T).unwrap_err(),
        ClientError::Refused(IntroStatus::UnknownKey)
    );
}

/// An app that opens a keyed connection by hand and then never reads.
fn deaf_connection(addr: SocketAddr, key: &PairedKey) -> std::net::TcpStream {
    use maker_uplink_client::conn::NOISE_PARAMS;
    use maker_uplink_client::wire::{AppIntro, BoxIntro, VERSIONS, read_frame, write_frame};
    use std::io::Read;

    let socket = socket2::Socket::new(socket2::Domain::IPV4, socket2::Type::STREAM, None).unwrap();
    // A small window, so the box cannot park its answers in our kernel.
    socket.set_recv_buffer_size(4096).unwrap();
    socket.connect(&addr.into()).unwrap();
    let mut stream: std::net::TcpStream = socket.into();
    stream.set_read_timeout(Some(T)).unwrap();
    stream.set_write_timeout(Some(T)).unwrap();
    let app_intro = AppIntro {
        versions: VERSIONS.to_vec(),
        key_id: key.key_id,
    }
    .encode();
    stream.write_all(&app_intro).unwrap();
    let mut head = [0u8; 7];
    stream.read_exact(&mut head).unwrap();
    let mut box_intro = head.to_vec();
    box_intro.resize(7 + usize::from(head[6]), 0);
    stream.read_exact(&mut box_intro[7..]).unwrap();
    assert_eq!(
        BoxIntro::decode(&box_intro).unwrap().status,
        maker_uplink_client::wire::IntroStatus::Ok
    );
    let mut prologue = b"maker-uplink/1".to_vec();
    prologue.extend_from_slice(&app_intro);
    prologue.extend_from_slice(&box_intro);
    let mut hs = snow::Builder::new(NOISE_PARAMS.parse().unwrap())
        .psk(0, &key.key)
        .unwrap()
        .prologue(&prologue)
        .unwrap()
        .build_initiator()
        .unwrap();
    let mut buf = vec![0u8; 65535];
    let n = hs.write_message(&[], &mut buf).unwrap();
    write_frame(&mut stream, &buf[..n]).unwrap();
    let msg2 = read_frame(&mut stream).unwrap();
    hs.read_message(&msg2, &mut buf).unwrap();
    assert!(hs.is_handshake_finished());
    let noise = hs.into_stateless_transport_mode().unwrap();
    // The hello is the one frame we read. After it, nothing.
    let hello = read_frame(&mut stream).unwrap();
    noise.read_message(0, &hello, &mut buf).unwrap();

    // Pipeline state requests as fast as the box reads them.
    let mut frames = Vec::new();
    for (nonce, req) in (0u64..).zip(1..=100_000u32) {
        let json = serde_json::json!({"type": "state", "req": req});
        let mut plain = vec![0x01];
        plain.extend_from_slice(json.to_string().as_bytes());
        let n = noise.write_message(nonce, &plain, &mut buf).unwrap();
        frames.extend_from_slice(&(n as u16).to_be_bytes());
        frames.extend_from_slice(&buf[..n]);
        if frames.len() >= 32 * 1024 {
            if stream.write_all(&frames).is_err() {
                return stream;
            }
            frames.clear();
        }
    }
    stream
}

#[test]
fn an_app_that_never_reads_is_closed_and_others_go_on() {
    let bin = need_box!();
    let dir = StateDir::new();
    let mut bx = BoxProc::start(&bin, &dir, 200_000);
    let key_a = pair_app(&mut bx, "App A");
    let key_b = pair_app(&mut bx, "App B");
    let (other, _) = open(&bx, &key_b);
    assert_eq!(state_of(&other).state, State::Idle);
    let mut deaf = deaf_connection(bx.addr, &key_a);
    // Now read what the box kept for us. It ends with the close, and it is
    // far less than 100000 answers: the core stopped at its cap.
    deaf.set_read_timeout(Some(Duration::from_secs(20)))
        .unwrap();
    let mut total = 0usize;
    let mut buf = vec![0u8; 65536];
    loop {
        match std::io::Read::read(&mut deaf, &mut buf) {
            Ok(0) => break,
            Ok(n) => total += n,
            // A reset also means the box closed the connection.
            Err(e) if e.kind() == std::io::ErrorKind::ConnectionReset => break,
            Err(e) => panic!("the box did not close the connection: {e} (read {total} bytes)"),
        }
    }
    eprintln!("the box kept {total} bytes for an app that never read");
    assert!(total < 512 * 1024, "{total} bytes");
    // The other app was never in the way, and the box still takes apps.
    assert_eq!(state_of(&other).state, State::Idle);
    let (again, _) = open(&bx, &key_a);
    assert_eq!(state_of(&again).state, State::Idle);
    assert_eq!(bx.state(), "idle");
}
