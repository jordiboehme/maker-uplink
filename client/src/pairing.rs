//! Pairing: get a key from a box.
//!
//! The app opens a pairing connection, makes a fresh ML-KEM-1024 key pair and
//! sends `pair` with the encapsulation key. After the short press the box sends
//! `paired` with the ciphertext. The app decapsulates it and derives the key
//! (see [`crate::kem`]). The key itself never travels.

use std::net::SocketAddr;
use std::time::{Duration, Instant};

use crossbeam_channel::RecvTimeoutError;
use zeroize::Zeroizing;

use crate::conn::{Connection, Credentials, PairedKey};
use crate::error::ClientError;
use crate::kem::{self, KEM_NAME};
use crate::messages::{BoxMsg, Paired, Request};

/// Pair with the box at `addr`. The same as [`pair_with`] with no callback.
pub fn pair(addr: SocketAddr, app_name: &str, timeout: Duration) -> Result<PairedKey, ClientError> {
    pair_with(addr, app_name, timeout, &mut || {})
}

/// Pair with the box at `addr`.
///
/// Waits up to `timeout` for the person to press the button on the box.
/// `on_wait` is called when the box sends `pair_wait`: now is the time to
/// tell the person to press the button.
///
/// The key is returned only after a connection with it worked. When that
/// check connection fails, the box may have stored the key anyway. The app
/// cannot send `unpair` for it, because no connection with that key works.
/// The key then stays on the box and uses one of its 8 places until the
/// person wipes the keys on the box (a 15 s press).
pub fn pair_with(
    addr: SocketAddr,
    app_name: &str,
    timeout: Duration,
    on_wait: &mut dyn FnMut(),
) -> Result<PairedKey, ClientError> {
    let deadline = Instant::now() + timeout;
    let (conn, hello) = Connection::open(addr, &Credentials::Pairing, timeout)?;
    if !hello.kems.iter().any(|k| k == KEM_NAME) {
        return Err(ClientError::Kem(
            "The box does not offer ML-KEM-1024. Update the box.".into(),
        ));
    }

    let mut seed = Zeroizing::new([0u8; 64]);
    getrandom::fill(seed.as_mut_slice())
        .map_err(|e| ClientError::Kem(format!("The system gave no random numbers: {e}")))?;
    let (ek, dk) = kem::keygen(*seed);
    drop(seed);

    conn.request(
        Request::Pair {
            app_name: app_name.to_string(),
            kem: KEM_NAME.to_string(),
            ek: ek.clone(),
        },
        remaining(deadline)?,
    )?;
    let paired = wait_for_paired(&conn, deadline, on_wait)?;
    if paired.key_id == [0; 16] {
        return Err(ClientError::Protocol(
            "The box sent an empty key id.".into(),
        ));
    }

    let ss = Zeroizing::new(kem::decapsulate(&dk, &paired.ct)?);
    drop(dk);
    let key = PairedKey {
        box_id: hello.box_info.id.clone(),
        key_id: paired.key_id,
        key: kem::derive_key(
            &conn.handshake_hash(),
            &ss,
            &paired.box_random,
            &ek,
            &paired.ct,
        ),
    };
    drop(ss);
    conn.close();

    // Prove that the box and the app have the same key.
    let creds = Credentials::Key(key);
    let (check, _) = Connection::open(addr, &creds, timeout)?;
    check.close();
    match creds {
        Credentials::Key(key) => Ok(key),
        Credentials::Pairing => unreachable!("the credentials hold the key"),
    }
}

fn wait_for_paired(
    conn: &Connection,
    deadline: Instant,
    on_wait: &mut dyn FnMut(),
) -> Result<Paired, ClientError> {
    // The connection sends its own keepalive while the person walks to the box.
    loop {
        match conn.pushes().recv_timeout(remaining(deadline)?) {
            Ok(BoxMsg::Paired(p)) => return Ok(p),
            Ok(BoxMsg::PairFailed { reason }) => return Err(ClientError::PairFailed(reason)),
            Ok(BoxMsg::PairWait) => on_wait(),
            // state and anything else: keep waiting.
            Ok(_) => {}
            Err(RecvTimeoutError::Timeout) => return Err(ClientError::Timeout),
            Err(RecvTimeoutError::Disconnected) => return Err(ClientError::Disconnected),
        }
    }
}

fn remaining(deadline: Instant) -> Result<Duration, ClientError> {
    let left = deadline.saturating_duration_since(Instant::now());
    if left.is_zero() {
        Err(ClientError::Timeout)
    } else {
        Ok(left)
    }
}
