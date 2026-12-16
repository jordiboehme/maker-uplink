//! Client for the Maker Uplink protocol.
//!
//! The protocol is described in `docs/protocol.md`. This crate holds the wire
//! format ([`wire`]), the message types ([`messages`]) and the chunker ([`chunks`]).

pub mod chunks;
pub mod messages;
pub mod wire;
