//! ML-KEM-1024 (FIPS 203) for pairing, and the derivation of the paired key.
//!
//! The app makes a fresh key pair for each pairing ([`keygen`]), the box
//! encapsulates to it ([`encapsulate`]), the app decapsulates ([`decapsulate`]).
//! Both sides then derive the key with [`derive_key`]:
//!
//! ```text
//! key = HKDF-SHA256(salt = h, ikm = ss || box_random,
//!                   info = "maker-uplink pair v1" 0x00 "ML-KEM-1024" 0x00 SHA-256(ek) SHA-256(ct),
//!                   L = 32)
//! ```

use hkdf::Hkdf;
use libcrux_ml_kem::mlkem1024::{
    self, MlKem1024Ciphertext, MlKem1024PrivateKey, MlKem1024PublicKey,
};
use sha2::{Digest, Sha256};
use zeroize::Zeroizing;

use crate::error::ClientError;

/// The name of the KEM in `pair` and in `hello.kems`.
pub const KEM_NAME: &str = "ML-KEM-1024";
/// Length of an ML-KEM-1024 encapsulation key.
pub const EK_LEN: usize = 1568;
/// Length of an ML-KEM-1024 ciphertext.
pub const CT_LEN: usize = 1568;

const INFO_LABEL: &[u8] = b"maker-uplink pair v1";

/// The secret half of a pairing key pair.
///
/// It is wiped when dropped: the libcrux private key zeroizes itself on drop.
pub struct DecapKey(MlKem1024PrivateKey);

impl std::fmt::Debug for DecapKey {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("DecapKey(<secret>)")
    }
}

/// Make a key pair from a 64-byte seed (`d || z` of FIPS 203). Outside tests
/// the seed comes from the system's random source.
pub fn keygen(seed: [u8; 64]) -> (Vec<u8>, DecapKey) {
    // libcrux wipes its copy of the seed. The caller wipes its own.
    let (sk, pk) = mlkem1024::generate_key_pair(seed).into_parts();
    (pk.as_slice().to_vec(), DecapKey(sk))
}

/// Encapsulate to `ek` with a 32-byte seed. Gives the ciphertext and the
/// shared secret. `ek` must pass the FIPS 203 encapsulation key check (length
/// and modulus), or this fails with [`ClientError::Kem`].
pub fn encapsulate(ek: &[u8], seed: [u8; 32]) -> Result<(Vec<u8>, [u8; 32]), ClientError> {
    let pk = MlKem1024PublicKey::try_from(ek).map_err(|_| {
        ClientError::Kem(format!(
            "The encapsulation key has {} bytes, not {EK_LEN}.",
            ek.len()
        ))
    })?;
    if !mlkem1024::validate_public_key(&pk) {
        return Err(ClientError::Kem(
            "The encapsulation key is not a valid ML-KEM-1024 key.".into(),
        ));
    }
    // libcrux wipes its copy of the seed.
    let (ct, ss) = mlkem1024::encapsulate(&pk, seed);
    Ok((ct.as_slice().to_vec(), ss))
}

/// Decapsulate `ct`. A changed `ct` gives another secret, not an error
/// (implicit rejection); only a wrong length fails.
pub fn decapsulate(dk: &DecapKey, ct: &[u8]) -> Result<[u8; 32], ClientError> {
    let ct = MlKem1024Ciphertext::try_from(ct).map_err(|_| {
        ClientError::Kem(format!(
            "The ciphertext has {} bytes, not {CT_LEN}.",
            ct.len()
        ))
    })?;
    Ok(mlkem1024::decapsulate(&dk.0, &ct))
}

/// The HKDF `info` of the key derivation.
#[doc(hidden)]
pub fn pair_info(ek: &[u8], ct: &[u8]) -> Vec<u8> {
    let mut info = Vec::with_capacity(INFO_LABEL.len() + 1 + KEM_NAME.len() + 1 + 64);
    info.extend_from_slice(INFO_LABEL);
    info.push(0);
    info.extend_from_slice(KEM_NAME.as_bytes());
    info.push(0);
    info.extend_from_slice(&Sha256::digest(ek));
    info.extend_from_slice(&Sha256::digest(ct));
    info
}

/// Derive the paired key from the handshake hash `h` of the pairing
/// connection, the ML-KEM shared secret and the box's random bytes.
pub fn derive_key(
    h: &[u8; 32],
    ss: &[u8; 32],
    box_random: &[u8; 32],
    ek: &[u8],
    ct: &[u8],
) -> [u8; 32] {
    let mut ikm = Zeroizing::new([0u8; 64]);
    ikm[..32].copy_from_slice(ss);
    ikm[32..].copy_from_slice(box_random);
    // The HKDF state holds the PRK. hkdf 0.13 does not wipe it on drop; it
    // lives only until the end of this function.
    let hk = Hkdf::<Sha256>::new(Some(h), ikm.as_slice());
    let mut key = [0u8; 32];
    hk.expand(&pair_info(ek, ct), &mut key)
        .expect("32 bytes is a valid HKDF-SHA256 output length");
    key
}
