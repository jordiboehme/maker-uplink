//! The `uplink` command against the fake box.

use std::process::Command;
use std::time::Duration;

use maker_uplink_client::fake_box::{FakeBox, FakeBoxConfig};
use maker_uplink_client::messages::State;

const T: Duration = Duration::from_secs(20);

fn uplink(args: &[&str]) -> std::process::Output {
    Command::new(env!("CARGO_BIN_EXE_uplink"))
        .args(args)
        .output()
        .unwrap()
}

/// A run of `n` GPGL commands, big enough for 3 chunks with a small chunk size.
fn run_file(n: usize) -> Vec<u8> {
    let mut run = Vec::new();
    for i in 0..n {
        run.extend_from_slice(format!("M{},{}\x03D{},{}\x03", i, i * 2, i + 7, i * 3).as_bytes());
    }
    run.extend_from_slice(b"H\x03");
    run
}

#[test]
fn cli_pair_and_send_against_fake_box() {
    let fb = FakeBox::start(FakeBoxConfig {
        driver: "silhouette-gpgl",
        chunk_max_bytes: 4096,
        ..FakeBoxConfig::default()
    })
    .unwrap();
    let addr = fb.addr().to_string();
    let dir = std::env::temp_dir().join(format!("uplink-cli-test-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();

    // pair: open the window, press the button when the pair waits.
    fb.open_pairing();
    let out = std::thread::scope(|s| {
        let h = s.spawn(|| uplink(&["pair", &addr]));
        assert!(fb.wait_pair_pending(T));
        fb.press();
        h.join().unwrap()
    });
    assert!(
        out.status.success(),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
    assert!(
        String::from_utf8_lossy(&out.stderr).contains("Press the button on the box now."),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
    let key_file = dir.join("key.json");
    std::fs::write(&key_file, &out.stdout).unwrap();
    let key = key_file.to_str().unwrap();

    let out = uplink(&["state", &addr, "--key", key]);
    assert!(
        out.status.success(),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
    assert!(String::from_utf8_lossy(&out.stdout).contains("idle"));

    let run = run_file(520);
    assert!(
        run.len() > 2 * 4096 && run.len() <= 3 * 4096,
        "{}",
        run.len()
    );
    let file = dir.join("run.gpgl");
    std::fs::write(&file, &run).unwrap();
    let out = uplink(&["send", &addr, "--key", key, file.to_str().unwrap()]);
    assert!(
        out.status.success(),
        "{}{}",
        String::from_utf8_lossy(&out.stdout),
        String::from_utf8_lossy(&out.stderr)
    );
    let said = String::from_utf8_lossy(&out.stdout);
    assert!(said.contains("3 chunks"), "{said}");
    assert_eq!(fb.received(), run);
    assert!(fb.wait_state(State::Done, T) || fb.state().state == State::Done);

    let out = uplink(&["stop", &addr, "--key", key]);
    assert!(
        out.status.success(),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn cli_send_releases_the_box_after_a_lost_connection() {
    let fb = FakeBox::start(FakeBoxConfig {
        driver: "silhouette-gpgl",
        chunk_max_bytes: 4096,
        ..FakeBoxConfig::default()
    })
    .unwrap();
    let addr = fb.addr().to_string();
    let dir = std::env::temp_dir().join(format!("uplink-cli-lost-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    fb.open_pairing();
    let out = std::thread::scope(|s| {
        let h = s.spawn(|| uplink(&["pair", &addr]));
        assert!(fb.wait_pair_pending(T));
        fb.press();
        h.join().unwrap()
    });
    let key_file = dir.join("key.json");
    std::fs::write(&key_file, &out.stdout).unwrap();
    let file = dir.join("run.gpgl");
    std::fs::write(&file, run_file(520)).unwrap();
    fb.drop_after_data_frames(0);
    let out = uplink(&[
        "send",
        &addr,
        "--key",
        key_file.to_str().unwrap(),
        file.to_str().unwrap(),
    ]);
    assert!(!out.status.success());
    let said = String::from_utf8_lossy(&out.stderr);
    assert!(said.contains("lost"), "{said}");
    assert!(fb.state().holder.is_none(), "{said}");
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn cli_send_lost_mid_run_says_how_to_stop() {
    let fb = FakeBox::start(FakeBoxConfig {
        driver: "silhouette-gpgl",
        chunk_max_bytes: 4096,
        ..FakeBoxConfig::default()
    })
    .unwrap();
    let addr = fb.addr().to_string();
    let dir = std::env::temp_dir().join(format!("uplink-cli-mid-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    fb.open_pairing();
    let out = std::thread::scope(|s| {
        let h = s.spawn(|| uplink(&["pair", &addr]));
        assert!(fb.wait_pair_pending(T));
        fb.press();
        h.join().unwrap()
    });
    let key_file = dir.join("key.json");
    std::fs::write(&key_file, &out.stdout).unwrap();
    let file = dir.join("run.gpgl");
    std::fs::write(&file, run_file(520)).unwrap();
    // The plotter is slow, so the run is still going when the link drops.
    fb.set_speed(1000);
    let key = key_file.to_str().unwrap();
    let out = std::thread::scope(|s| {
        let h = s.spawn(|| uplink(&["send", &addr, "--key", key, file.to_str().unwrap()]));
        assert!(fb.wait_state(State::Running, T));
        fb.drop_connections();
        h.join().unwrap()
    });
    assert!(!out.status.success());
    let said = String::from_utf8_lossy(&out.stderr);
    assert!(said.contains("still on the box"), "{said}");
    assert!(
        said.contains(&format!("uplink stop {addr} --key {key}")),
        "{said}"
    );
    assert!(fb.state().holder.is_none(), "{said}");
    assert!(matches!(
        fb.state().state,
        State::Running | State::Stalled
    ));
    let _ = std::fs::remove_dir_all(&dir);
}
