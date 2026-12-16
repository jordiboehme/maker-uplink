//! The plaintext intro, the frame format and the plaintext kinds.

use std::io::{self, Read, Write};

use serde_json::Value;

/// TCP port of a box.
pub const PORT: u16 = 6060;
/// The protocol versions this client speaks.
pub const VERSIONS: &[u8] = &[1];
/// Most data bytes in one data frame.
pub const MAX_DATA: usize = 65518;
/// The PSK of a pairing connection: SHA-256 of `maker-uplink pairing v1`.
pub const PAIRING_PSK: [u8; 32] = [
    0x1b, 0x35, 0xf1, 0x46, 0x13, 0x5d, 0x6d, 0xe6, 0xb7, 0xc7, 0xb6, 0xd5, 0xa4, 0x6a, 0x6e, 0x90,
    0xc5, 0x62, 0xd3, 0x1d, 0x31, 0x90, 0x70, 0xeb, 0x11, 0x38, 0xa3, 0x52, 0x7c, 0xf3, 0x4e, 0x58,
];

const MAGIC: &[u8; 4] = b"MKUP";
const KIND_JSON: u8 = 0x01;
const KIND_DATA: u8 = 0x02;

/// A wire format error.
#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum WireError {
    #[error("The message is too short.")]
    Truncated,
    #[error("This is not a Maker Uplink message.")]
    BadMagic,
    #[error("The list of versions is not valid.")]
    BadVersions,
    #[error("The message has extra bytes at the end.")]
    Trailing,
    #[error("The intro status {0} is not known.")]
    BadStatus(u8),
    #[error("The frame kind {0} is not known.")]
    BadKind(u8),
    #[error("The JSON is not valid: {0}")]
    Json(String),
    #[error("The message is not valid: {0}")]
    Message(String),
}

/// The first bytes the app sends: versions it speaks and its key id.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AppIntro {
    pub versions: Vec<u8>,
    /// All zero means a pairing connection.
    pub key_id: [u8; 16],
}

impl AppIntro {
    pub fn encode(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(5 + self.versions.len() + 16);
        out.extend_from_slice(MAGIC);
        out.push(self.versions.len() as u8);
        out.extend_from_slice(&self.versions);
        out.extend_from_slice(&self.key_id);
        out
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, WireError> {
        let rest = strip_magic(bytes)?;
        let (&n, rest) = rest.split_first().ok_or(WireError::Truncated)?;
        let n = usize::from(n);
        if !(1..=8).contains(&n) {
            return Err(WireError::BadVersions);
        }
        if rest.len() < n + 16 {
            return Err(WireError::Truncated);
        }
        if rest.len() > n + 16 {
            return Err(WireError::Trailing);
        }
        // Strictly ascending: no repeats.
        if rest[..n].windows(2).any(|w| w[0] >= w[1]) {
            return Err(WireError::BadVersions);
        }
        let mut key_id = [0u8; 16];
        key_id.copy_from_slice(&rest[n..]);
        Ok(Self {
            versions: rest[..n].to_vec(),
            key_id,
        })
    }
}

/// The box's answer to the app intro.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum IntroStatus {
    Ok,
    NoCommonVersion,
    UnknownKey,
    PairingClosed,
    Busy,
}

impl IntroStatus {
    fn to_byte(self) -> u8 {
        match self {
            Self::Ok => 0,
            Self::NoCommonVersion => 1,
            Self::UnknownKey => 2,
            Self::PairingClosed => 3,
            Self::Busy => 4,
        }
    }

    fn from_byte(b: u8) -> Result<Self, WireError> {
        Ok(match b {
            0 => Self::Ok,
            1 => Self::NoCommonVersion,
            2 => Self::UnknownKey,
            3 => Self::PairingClosed,
            4 => Self::Busy,
            other => return Err(WireError::BadStatus(other)),
        })
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BoxIntro {
    pub status: IntroStatus,
    /// The chosen version, 0 when there is none.
    pub version: u8,
    pub versions: Vec<u8>,
}

impl BoxIntro {
    pub fn encode(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(7 + self.versions.len());
        out.extend_from_slice(MAGIC);
        out.push(self.status.to_byte());
        out.push(self.version);
        out.push(self.versions.len() as u8);
        out.extend_from_slice(&self.versions);
        out
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, WireError> {
        let rest = strip_magic(bytes)?;
        let [status, version, n, rest @ ..] = rest else {
            return Err(WireError::Truncated);
        };
        let n = usize::from(*n);
        if n > 8 {
            return Err(WireError::BadVersions);
        }
        if rest.len() < n {
            return Err(WireError::Truncated);
        }
        if rest.len() > n {
            return Err(WireError::Trailing);
        }
        Ok(Self {
            status: IntroStatus::from_byte(*status)?,
            version: *version,
            versions: rest.to_vec(),
        })
    }
}

fn strip_magic(bytes: &[u8]) -> Result<&[u8], WireError> {
    if bytes.len() < MAGIC.len() {
        return Err(WireError::Truncated);
    }
    let (magic, rest) = bytes.split_at(MAGIC.len());
    if magic != MAGIC {
        return Err(WireError::BadMagic);
    }
    Ok(rest)
}

/// Write one frame: a u16 big-endian length, then the bytes.
pub fn write_frame(w: &mut impl Write, bytes: &[u8]) -> io::Result<()> {
    let len = u16::try_from(bytes.len()).map_err(|_| {
        io::Error::new(
            io::ErrorKind::InvalidInput,
            "The frame is longer than 65535 bytes.",
        )
    })?;
    let mut out = Vec::with_capacity(2 + bytes.len());
    out.extend_from_slice(&len.to_be_bytes());
    out.extend_from_slice(bytes);
    w.write_all(&out)
}

/// Read one frame.
pub fn read_frame(r: &mut impl Read) -> io::Result<Vec<u8>> {
    let mut len = [0u8; 2];
    r.read_exact(&mut len)?;
    let mut buf = vec![0u8; usize::from(u16::from_be_bytes(len))];
    r.read_exact(&mut buf)?;
    Ok(buf)
}

/// The plaintext of a transport frame: a kind byte, then the payload.
#[derive(Debug, Clone, PartialEq)]
pub enum Plain {
    Json(Value),
    Data(Vec<u8>),
}

impl Plain {
    pub fn encode(&self) -> Vec<u8> {
        match self {
            Self::Json(v) => {
                let mut out = vec![KIND_JSON];
                // A Value always serializes.
                out.extend(serde_json::to_vec(v).expect("a JSON value serializes"));
                out
            }
            Self::Data(d) => {
                let mut out = Vec::with_capacity(1 + d.len());
                out.push(KIND_DATA);
                out.extend_from_slice(d);
                out
            }
        }
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, WireError> {
        let (&kind, payload) = bytes.split_first().ok_or(WireError::Truncated)?;
        match kind {
            KIND_JSON => serde_json::from_slice(payload)
                .map(Self::Json)
                .map_err(|e| WireError::Json(e.to_string())),
            KIND_DATA => Ok(Self::Data(payload.to_vec())),
            other => Err(WireError::BadKind(other)),
        }
    }
}
