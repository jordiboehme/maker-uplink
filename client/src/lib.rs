//! Client for the Maker Uplink protocol.
//!
//! The protocol is described in `docs/protocol.md`. This crate holds the wire
//! format ([`wire`]), the message types ([`messages`]), the chunker ([`chunks`]),
//! the encrypted connection ([`conn`]), pairing ([`pairing`], [`kem`]), sending a run ([`run`]) and
//! finding boxes on the network ([`discover`]).

pub mod chunks;
pub mod conn;
pub mod discover;
pub mod error;
#[cfg(feature = "fake-box")]
pub mod fake_box;
pub mod kem;
pub mod messages;
pub mod pairing;
pub mod run;
pub mod wire;

pub use conn::{Connection, Credentials, PairedKey};
pub use error::ClientError;
pub use pairing::{pair, pair_with};
pub use run::{Progress, RunSender, RunSpec};
