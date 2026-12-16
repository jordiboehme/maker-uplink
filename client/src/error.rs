//! The errors of the client.

use crate::chunks::ChunkError;
use crate::messages::{ErrorCode, Holder, PairFailReason};
use crate::wire::IntroStatus;

/// Everything that can go wrong when the client talks to a box.
#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum ClientError {
    #[error("The network failed: {0}")]
    Io(String),
    #[error("{}", refused_text(*.0))]
    Refused(IntroStatus),
    #[error(
        "The encrypted connection could not be set up. The key may be wrong or old. Pair again."
    )]
    Handshake,
    #[error("The connection to the box was lost.")]
    Disconnected,
    #[error("The box did not answer in time.")]
    Timeout,
    #[error("The box said no: {message}")]
    Box {
        code: ErrorCode,
        message: String,
        /// Who holds the box, with `busy`.
        holder: Option<Holder>,
        /// With `busy`: how many seconds the holder has had no connection
        /// that holds the box. None while it has one. Material may still be
        /// on the mat, so warn the person before a take-over.
        away_s: Option<u64>,
    },
    #[error("{}", pair_failed_text(*.0))]
    PairFailed(PairFailReason),
    #[error("The box sent something this app does not understand: {0}")]
    Protocol(String),
    #[error("The run cannot be sent: {0}")]
    Chunk(ChunkError),
    #[error("The pairing key exchange failed: {0}")]
    Kem(String),
}

fn refused_text(status: IntroStatus) -> &'static str {
    match status {
        IntroStatus::Ok => "The box refused the connection.",
        IntroStatus::NoCommonVersion => {
            "The box speaks another protocol version. Update the app or the box."
        }
        IntroStatus::UnknownKey => "The box does not know this app. Pair again.",
        IntroStatus::PairingClosed => {
            "The box is not ready to pair. Hold its button for 5 seconds, then try again."
        }
        IntroStatus::Busy => "The box is busy. Try again in a moment.",
    }
}

fn pair_failed_text(reason: PairFailReason) -> &'static str {
    match reason {
        PairFailReason::Timeout => {
            "Nobody pressed the button on the box in time. Open the pairing window and try again."
        }
        PairFailReason::Full => {
            "The box already knows 8 apps. Remove one on the box, then pair again."
        }
        PairFailReason::Closed => "The pairing window on the box closed. Open it and try again.",
        PairFailReason::Unknown => "The box stopped the pairing.",
    }
}

impl From<std::io::Error> for ClientError {
    fn from(e: std::io::Error) -> Self {
        Self::Io(e.to_string())
    }
}

impl From<ChunkError> for ClientError {
    fn from(e: ChunkError) -> Self {
        Self::Chunk(e)
    }
}
