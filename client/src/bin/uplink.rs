//! `uplink`: a small command line tool for a Maker Uplink box.
//!
//! Run `uplink help` for the commands.

use std::io::{BufRead, Write};
use std::net::{SocketAddr, ToSocketAddrs};
use std::process::ExitCode;
use std::time::Duration;

use maker_uplink_client::discover::browse;
use maker_uplink_client::fake_box::{FakeBox, FakeBoxConfig};
use maker_uplink_client::messages::{Request, State, StateMsg};
use maker_uplink_client::{
    ClientError, Connection, Credentials, PairedKey, Progress, RunSender, RunSpec, pair_with,
};

const PORT: u16 = 6060;
const T: Duration = Duration::from_secs(15);
const APP_NAME: &str = "uplink";

const HELP: &str = "uplink - talk to a Maker Uplink box

Commands:
  uplink list                           Look for boxes on the network.
  uplink pair <addr>                    Pair with a box. Prints the key as JSON.
                                        Save it with: umask 077; uplink pair <addr> > key.json
  uplink state <addr> --key <file>      Show what the box is doing.
  uplink send <addr> --key <file> <run> Send a run file and follow it.
  uplink stop <addr> --key <file>       Stop the run on the box.
  uplink fake [addr]                    Run a fake box (default 127.0.0.1:6060).

An address is host:port. Without a port, 6060 is used.
The key file holds a secret. Keep it for yourself.
";

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match run(&args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("{message}");
            ExitCode::FAILURE
        }
    }
}

fn run(args: &[String]) -> Result<(), String> {
    let (cmd, rest) = match args.split_first() {
        Some((c, r)) => (c.as_str(), r),
        None => {
            print!("{HELP}");
            return Ok(());
        }
    };
    match cmd {
        "help" | "--help" | "-h" => {
            print!("{HELP}");
            Ok(())
        }
        "list" => list(),
        "pair" => {
            let a = Args::parse(rest, 1, false)?;
            pair_cmd(&a.addr()?)
        }
        "state" => {
            let a = Args::parse(rest, 1, true)?;
            state_cmd(&a.addr()?, &a.key()?)
        }
        "send" => {
            let a = Args::parse(rest, 2, true)?;
            send_cmd(&a, &a.key()?, &a.positional[1])
        }
        "stop" => {
            let a = Args::parse(rest, 1, true)?;
            stop_cmd(&a.addr()?, &a.key()?)
        }
        "fake" => fake_cmd(rest),
        other => Err(format!(
            "I do not know the command \"{other}\". Run \"uplink help\"."
        )),
    }
}

struct Args {
    positional: Vec<String>,
    key_file: Option<String>,
}

impl Args {
    fn parse(rest: &[String], positional: usize, key: bool) -> Result<Self, String> {
        let mut out = Args {
            positional: Vec::new(),
            key_file: None,
        };
        let mut it = rest.iter();
        while let Some(a) = it.next() {
            if a == "--key" && key {
                out.key_file = Some(it.next().ok_or("--key needs a file name.")?.clone());
            } else if a.starts_with("--") {
                return Err(format!("I do not know the option \"{a}\"."));
            } else {
                out.positional.push(a.clone());
            }
        }
        if out.positional.len() != positional {
            return Err(format!(
                "This command needs {positional} argument{}. Run \"uplink help\".",
                if positional == 1 { "" } else { "s" }
            ));
        }
        if key && out.key_file.is_none() {
            return Err("This command needs --key <file>. Get one with \"uplink pair\".".into());
        }
        Ok(out)
    }

    fn addr(&self) -> Result<SocketAddr, String> {
        parse_addr(&self.positional[0])
    }

    fn key(&self) -> Result<PairedKey, String> {
        read_key(self.key_file.as_deref().unwrap_or_default())
    }
}

fn parse_addr(text: &str) -> Result<SocketAddr, String> {
    if let Ok(a) = text.parse::<SocketAddr>() {
        return Ok(a);
    }
    let found = if text.contains(':') && !text.starts_with('[') && text.matches(':').count() == 1 {
        text.to_socket_addrs()
    } else {
        (text.trim_matches(['[', ']']), PORT).to_socket_addrs()
    };
    found
        .ok()
        .and_then(|mut i| i.next())
        .ok_or_else(|| format!("I cannot find the address \"{text}\"."))
}

fn read_key(path: &str) -> Result<PairedKey, String> {
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        if let Ok(meta) = std::fs::metadata(path)
            && meta.permissions().mode() & 0o077 != 0
        {
            eprintln!(
                "Warning: the key file {path} can be read by other users. Run: chmod 600 {path}"
            );
        }
    }
    let text = std::fs::read_to_string(path)
        .map_err(|e| format!("I cannot read the key file {path}: {e}"))?;
    serde_json::from_str(&text)
        .map_err(|_| format!("The file {path} is not a key from \"uplink pair\"."))
}

fn fail(e: ClientError) -> String {
    e.to_string()
}

fn open(
    addr: SocketAddr,
    key: PairedKey,
) -> Result<(Connection, maker_uplink_client::messages::Hello), String> {
    Connection::open(addr, &Credentials::Key(key), T).map_err(fail)
}

fn list() -> Result<(), String> {
    eprintln!("Looking for boxes for 4 seconds.");
    let boxes = browse(Duration::from_secs(4)).map_err(fail)?;
    if boxes.is_empty() {
        println!("I found no box.");
    }
    for b in boxes {
        println!(
            "{} \"{}\" at {}, state {}, pairing {}, protocol {}.",
            b.id,
            b.name,
            b.addr,
            b.state,
            if b.pairing { "open" } else { "closed" },
            b.versions
                .iter()
                .map(u8::to_string)
                .collect::<Vec<_>>()
                .join(",")
        );
    }
    Ok(())
}

fn pair_cmd(addr: &SocketAddr) -> Result<(), String> {
    eprintln!("Open pairing first: hold the button on the box for 5 seconds.");
    eprintln!(
        "The key goes to stdout and is a secret. Save it with: umask 077; uplink pair <addr> > key.json"
    );
    let key = pair_with(*addr, APP_NAME, Duration::from_secs(120), &mut || {
        eprintln!("Press the button on the box now.");
    })
    .map_err(fail)?;
    let json = serde_json::to_string_pretty(&key).map_err(|e| e.to_string())?;
    println!("{json}");
    eprintln!(
        "Paired with box {}. Save the key in a file and keep it secret.",
        key.box_id
    );
    Ok(())
}

fn describe(s: &StateMsg) -> String {
    let mut text = format!("The box is {}", state_name(s.state));
    if let Some(name) = &s.run_name {
        text.push_str(&format!(" with the run \"{name}\""));
    }
    if s.bytes_total > 0 {
        text.push_str(&format!(
            ", {} of {} bytes sent",
            s.bytes_sent, s.bytes_total
        ));
    }
    if let Some(reason) = &s.reason {
        text.push_str(&format!(", reason: {reason}"));
    }
    if let Some(h) = &s.holder {
        text.push_str(&format!(", held by {}", h.holder_name));
    }
    text.push('.');
    text
}

fn state_name(s: State) -> String {
    serde_json::to_value(s)
        .ok()
        .and_then(|v| v.as_str().map(str::to_string))
        .unwrap_or_else(|| "unknown".into())
}

fn state_cmd(addr: &SocketAddr, key: &PairedKey) -> Result<(), String> {
    let (conn, hello) = open(*addr, key.clone())?;
    println!("Box {} \"{}\".", hello.box_info.id, hello.box_info.name);
    let answer = conn.request(Request::State, T).map_err(fail)?;
    let state: StateMsg = answer
        .get("state")
        .cloned()
        .and_then(|v| serde_json::from_value(v).ok())
        .ok_or("The box did not send its state.")?;
    println!("{}", describe(&state));
    conn.close();
    Ok(())
}

fn stop_cmd(addr: &SocketAddr, key: &PairedKey) -> Result<(), String> {
    let (conn, hello) = open(*addr, key.clone())?;
    let state = hello.state;
    let Some(run_id) = state.run_id else {
        println!("The box has no run. Nothing to stop.");
        return Ok(());
    };
    conn.request(Request::Stop { run_id }, T).map_err(fail)?;
    println!("I told the box to stop.");
    conn.close();
    Ok(())
}

fn random_hex(bytes: usize) -> Result<String, String> {
    let mut buf = vec![0u8; bytes];
    getrandom::fill(&mut buf).map_err(|e| format!("The system gave no random numbers: {e}"))?;
    Ok(buf.iter().map(|b| format!("{b:02x}")).collect())
}

fn send_cmd(args: &Args, key: &PairedKey, file: &str) -> Result<(), String> {
    let addr = &args.addr()?;
    let bytes = std::fs::read(file).map_err(|e| format!("I cannot read {file}: {e}"))?;
    let name = std::path::Path::new(file)
        .file_name()
        .map_or_else(|| file.to_string(), |n| n.to_string_lossy().into_owned());
    let run_id = format!("uplink-{}", random_hex(8)?);
    let holder_id = random_hex(16)?;

    let (conn, hello) = open(*addr, key.clone())?;
    println!(
        "Connected to box {} \"{}\".",
        hello.box_info.id, hello.box_info.name
    );
    let spec = RunSpec {
        run_id: run_id.clone(),
        name,
        bytes: &bytes,
    };
    let mut sender = RunSender::prepare(&spec, &hello).map_err(fail)?;
    println!(
        "The run has {} bytes in {} chunk{}.",
        bytes.len(),
        sender.chunks_total(),
        if sender.chunks_total() == 1 { "" } else { "s" }
    );

    conn.request(
        Request::Hold {
            job_id: run_id.clone(),
            job_name: spec.name.clone(),
            holder_id: holder_id.clone(),
            holder_name: APP_NAME.into(),
            take_over: false,
        },
        T,
    )
    .map_err(fail)?;
    let result = send_held(&conn, &mut sender);
    let release = Request::Release {
        job_id: run_id.clone(),
        holder_id: holder_id.clone(),
    };
    let end = match result {
        Ok(end) => {
            // The run is over; a failed release only keeps the box held
            // until another app takes it over.
            let _ = conn.request(release, T);
            conn.close();
            end
        }
        Err(ClientError::Disconnected) => {
            conn.close();
            let stop_hint = format!(
                "uplink stop {} --key {}",
                args.positional[0],
                args.key_file.as_deref().unwrap_or_default()
            );
            return Err(lost_connection(
                addr, key, &run_id, &spec.name, &holder_id, release, &stop_hint,
            ));
        }
        Err(e) => {
            let _ = conn.request(release, T);
            conn.close();
            return Err(e.to_string());
        }
    };
    match end.state {
        State::Done => {
            println!("The run is done.");
            Ok(())
        }
        State::Sent => {
            println!("All data is on the plotter.");
            Ok(())
        }
        _ => Err(format!("The run did not finish. {}", describe(&end))),
    }
}

fn send_held(conn: &Connection, sender: &mut RunSender) -> Result<StateMsg, ClientError> {
    sender.load(conn)?;
    println!("The run is loaded.");
    sender.start(conn)?;
    println!("The run is started.");
    let mut last: Option<(State, u64)> = None;
    let mut last_chunk = 0;
    let mut on = |p: Progress| match p {
        Progress::Uploading {
            chunks_sent,
            chunks_total,
        } => {
            if chunks_sent != last_chunk {
                last_chunk = chunks_sent;
                println!("Sent chunk {chunks_sent} of {chunks_total}.");
            }
        }
        Progress::State(s) => {
            let percent = (s.bytes_sent * 100).checked_div(s.bytes_total).unwrap_or(0) / 10 * 10;
            if last != Some((s.state, percent)) {
                last = Some((s.state, percent));
                println!("{}", describe(&s));
            }
        }
        Progress::Event(e) => match e.source.as_str() {
            "button" => println!("The button on the box was pressed."),
            "home_assistant" => println!("Home Assistant sent an action to the box."),
            _ => println!("The box sent an event."),
        },
    };
    let end = sender.pump(conn, &mut on)?;
    Ok(end)
}

/// The connection dropped. Open one new connection, hold again with the same
/// holder id and release, so the box is free for the next app. Say whether the
/// run is still on the box and how to stop it.
fn lost_connection(
    addr: &SocketAddr,
    key: &PairedKey,
    run_id: &str,
    name: &str,
    holder_id: &str,
    release: Request,
    stop_hint: &str,
) -> String {
    eprintln!("The connection to the box was lost. Trying once to release the box.");
    let mut state: Option<StateMsg> = None;
    let released = Connection::open(*addr, &Credentials::Key(key.clone()), T)
        .map_err(|e| e.to_string())
        .and_then(|(c, hello)| {
            state = Some(hello.state);
            let r = c
                .request(
                    Request::Hold {
                        job_id: run_id.into(),
                        job_name: name.into(),
                        holder_id: holder_id.into(),
                        holder_name: APP_NAME.into(),
                        take_over: false,
                    },
                    T,
                )
                .and_then(|_| c.request(release, T))
                .map_err(|e| e.to_string());
            c.close();
            r
        });
    let ours = state
        .as_ref()
        .filter(|s| s.run_id.as_deref() == Some(run_id));
    let run = match ours.map(|s| s.state) {
        Some(State::Running | State::Stalled | State::Paused | State::Sent) => format!(
            "The run is still on the box. A streamed run waits for its next chunk. To stop it, run: {stop_hint}"
        ),
        Some(State::Loaded) => format!(
            "The run is loaded but not started. The box drops it after a minute. To drop it now, run: {stop_hint}"
        ),
        Some(_) => "The run is no longer going on the box.".into(),
        None => format!(
            "The run may still be on the box. Check with \"uplink state\". To stop it, run: {stop_hint}"
        ),
    };
    match released {
        Ok(_) => format!("The connection to the box was lost. I released the box. {run}"),
        Err(why) => format!(
            "The connection to the box was lost and I could not release the box: {why} The box stays held by this app. Another app can take it over when no run is active and this app was away for 30 minutes. The holder id was {holder_id}. {run}"
        ),
    }
}

fn fake_cmd(rest: &[String]) -> Result<(), String> {
    let addr = match rest {
        [] => SocketAddr::from(([127, 0, 0, 1], PORT)),
        [a] => parse_addr(a)?,
        _ => return Err("This command takes at most one address.".into()),
    };
    let fb = FakeBox::start(FakeBoxConfig {
        driver: "silhouette-gpgl",
        addr,
        ..FakeBoxConfig::default()
    })
    .map_err(|e| format!("I cannot start the fake box on {addr}: {e}"))?;
    println!("The fake box listens on {}.", fb.addr());
    println!(
        "Type p and Enter for a short press. Type l and Enter for a long press (opens pairing). Type q and Enter to quit."
    );
    let stdin = std::io::stdin();
    for line in stdin.lock().lines() {
        let Ok(line) = line else { break };
        match line.trim() {
            "p" => {
                fb.press();
                println!("Short press.");
            }
            "l" => {
                fb.open_pairing();
                println!("Long press. The pairing window is open.");
            }
            "q" => break,
            "" => {}
            other => println!("I do not know \"{other}\". Use p, l or q."),
        }
        let _ = std::io::stdout().flush();
    }
    fb.stop();
    Ok(())
}
