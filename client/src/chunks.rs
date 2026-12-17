//! Cut a run into chunks of whole commands, each packed as raw deflate.
//!
//! The rules are in the Chunks section of `docs/protocol.md`.

use std::io::{self, Read, Write};
use std::ops::Range;
use std::str::FromStr;

use flate2::Compression;
use flate2::read::DeflateDecoder;
use flate2::write::DeflateEncoder;
use sha2::{Digest, Sha256};

const ESC: u8 = 0x1b;
const ETX: u8 = 0x03;

/// The longest command the box takes, ETX included, for every driver. A
/// chunk with a longer command fails the chunk check.
pub const MAX_COMMAND_BYTES: usize = 65536;

/// How a run is split into commands.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Framing {
    /// `ESC` plus one byte is a command. Otherwise a command ends with ETX.
    Gpgl,
}

impl FromStr for Framing {
    type Err = ChunkError;

    fn from_str(s: &str) -> Result<Self, Self::Err> {
        match s {
            "gpgl" => Ok(Framing::Gpgl),
            other => Err(ChunkError::UnknownFraming(other.to_string())),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum ChunkError {
    #[error("the run is empty, so there is nothing to send")]
    Empty,
    #[error(
        "the command at byte {offset} is {len} bytes long and does not fit in a chunk or in a slot of the box"
    )]
    CommandTooLarge { offset: usize, len: usize },
    #[error("the run ends inside the command that starts at byte {offset}, so it cannot be sent")]
    UnterminatedCommand { offset: usize },
    #[error("unknown framing rule \"{0}\"")]
    UnknownFraming(String),
}

/// One chunk: whole commands, hashed raw, packed as raw deflate.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Chunk {
    pub index: u32,
    pub raw: Range<usize>,
    pub sha256: [u8; 32],
    pub packed: Vec<u8>,
}

/// A run cut into chunks, with the size and hash of the whole raw run.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PreparedRun {
    pub size: u64,
    pub sha256: [u8; 32],
    pub chunks: Vec<Chunk>,
}

/// Split a run into commands. Ranges are byte offsets, end exclusive.
///
/// A run that ends inside a command (no ETX, or a lone trailing ESC) is an error.
pub fn split_commands(framing: Framing, run: &[u8]) -> Result<Vec<Range<usize>>, ChunkError> {
    match framing {
        Framing::Gpgl => {
            let mut out = Vec::new();
            let mut start = 0;
            while start < run.len() {
                let end = if run[start] == ESC {
                    start + 2
                } else {
                    run[start..]
                        .iter()
                        .position(|&b| b == ETX)
                        .map_or(run.len() + 1, |p| start + p + 1)
                };
                if end > run.len() {
                    return Err(ChunkError::UnterminatedCommand { offset: start });
                }
                out.push(start..end);
                start = end;
            }
            Ok(out)
        }
    }
}

fn pack(raw: &[u8]) -> Vec<u8> {
    let mut enc = DeflateEncoder::new(Vec::new(), Compression::default());
    enc.write_all(raw).expect("writing to a Vec cannot fail");
    enc.finish().expect("writing to a Vec cannot fail")
}

/// Unpack raw deflate (RFC 1951, no zlib header).
pub fn unpack(packed: &[u8]) -> io::Result<Vec<u8>> {
    let mut out = Vec::new();
    DeflateDecoder::new(packed).read_to_end(&mut out)?;
    Ok(out)
}

/// The index of the command that starts the second half: the command boundary
/// nearest the middle of the commands' span. On a tie the earlier boundary wins.
/// `cmds` must hold at least two commands.
fn middle_boundary(cmds: &[Range<usize>]) -> usize {
    let span = cmds[0].start + cmds[cmds.len() - 1].end;
    let mut best = 1;
    let mut best_dist = usize::MAX;
    for (i, c) in cmds.iter().enumerate().skip(1) {
        let dist = (2 * c.start).abs_diff(span);
        if dist < best_dist {
            best = i;
            best_dist = dist;
        }
    }
    best
}

fn fit(
    run: &[u8],
    cmds: &[Range<usize>],
    slot_bytes: usize,
    out: &mut Vec<(Range<usize>, Vec<u8>)>,
) -> Result<(), ChunkError> {
    let raw = cmds[0].start..cmds[cmds.len() - 1].end;
    let packed = pack(&run[raw.clone()]);
    if packed.len() <= slot_bytes {
        out.push((raw, packed));
        return Ok(());
    }
    if cmds.len() == 1 {
        return Err(ChunkError::CommandTooLarge {
            offset: raw.start,
            len: raw.len(),
        });
    }
    let mid = middle_boundary(cmds);
    fit(run, &cmds[..mid], slot_bytes, out)?;
    fit(run, &cmds[mid..], slot_bytes, out)
}

/// Cut a run into chunks of at most `chunk_max_bytes` raw bytes, each packed to
/// at most `slot_bytes`. A command over [`MAX_COMMAND_BYTES`] is an error.
pub fn prepare_run(
    run: &[u8],
    framing: Framing,
    chunk_max_bytes: usize,
    slot_bytes: usize,
) -> Result<PreparedRun, ChunkError> {
    if run.is_empty() {
        return Err(ChunkError::Empty);
    }
    let cmds = split_commands(framing, run)?;
    let longest = chunk_max_bytes.min(MAX_COMMAND_BYTES);
    if let Some(c) = cmds.iter().find(|c| c.len() > longest) {
        return Err(ChunkError::CommandTooLarge {
            offset: c.start,
            len: c.len(),
        });
    }
    let mut parts = Vec::new();
    let mut first = 0;
    while first < cmds.len() {
        let mut last = first + 1;
        while last < cmds.len() && cmds[last].end - cmds[first].start <= chunk_max_bytes {
            last += 1;
        }
        fit(run, &cmds[first..last], slot_bytes, &mut parts)?;
        first = last;
    }
    let chunks = parts
        .into_iter()
        .enumerate()
        .map(|(i, (raw, packed))| Chunk {
            index: i as u32,
            sha256: Sha256::digest(&run[raw.clone()]).into(),
            raw,
            packed,
        })
        .collect();
    Ok(PreparedRun {
        size: run.len() as u64,
        sha256: Sha256::digest(run).into(),
        chunks,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn split_tie_goes_to_the_earlier_boundary() {
        // Span 0..6, middle 3. Boundaries 2 and 4 are both 1 away.
        let cmds = [0..2, 2..4, 4..6];
        assert_eq!(middle_boundary(&cmds), 1);
        // Span 0..8, middle 4. Boundaries 3 and 5 tie again, 3 wins.
        let cmds = [0..3, 3..5, 5..8];
        assert_eq!(middle_boundary(&cmds), 1);
        // A strictly nearer later boundary still wins.
        let cmds = [0..1, 1..4, 4..6];
        assert_eq!(middle_boundary(&cmds), 2);
    }
}
