// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

//! Frames of the protocol: a 4-byte little-endian length, then one `Envelope`

use std::fmt;
use std::io::{self, Read, Write};

use prost::Message;

use crate::v1::Envelope;

/// Largest frame the app may send; announced in `Hello`
pub const MAX_FRAME_TO_HELPER: u32 = 64 * 1024;
/// Largest frame the helper may send; announced in `Hello`
pub const MAX_FRAME_FROM_HELPER: u32 = 16 * 1024 * 1024;

const PREFIX_LEN: usize = 4;

/// What a builder may put in one frame: the cap minus 64 KiB for the envelope, the header and the arithmetic of the budget
pub const FRAME_BUDGET: usize = (MAX_FRAME_FROM_HELPER - 64 * 1024) as usize;

/// The bytes a packed array reserves for its key and its length prefix
pub const PACKED_PREFIX: usize = 5;

/// The bytes a builder may still add to a frame; every record is counted with prost's exact length before it is added, and one that does not fit waits for the next frame; `Copy` on purpose, so that a builder tries a record against a copy and keeps the copy only when the record fits
#[derive(Clone, Copy, Debug)]
pub struct Budget {
    left: usize,
}

impl Budget {
    pub fn new(total: usize) -> Self {
        Self { left: total }
    }

    pub fn left(&self) -> usize {
        self.left
    }

    pub fn fits(&self, bytes: usize) -> bool {
        bytes <= self.left
    }

    /// Takes `bytes` when they fit; otherwise nothing is taken
    pub fn try_spend(&mut self, bytes: usize) -> bool {
        match self.left.checked_sub(bytes) {
            Some(left) => {
                self.left = left;
                true
            }
            None => false,
        }
    }

    /// Takes `bytes` whether they fit or not, for what must go out (the values of the rows the app holds), which fits by construction
    pub fn spend(&mut self, bytes: usize) {
        self.left = self.left.saturating_sub(bytes);
    }
}

impl Default for Budget {
    fn default() -> Self {
        Self::new(FRAME_BUDGET)
    }
}

/// The bytes of one record of a repeated message field: its key, its length prefix and the message
pub fn record_len<M: Message>(tag: u32, message: &M) -> usize {
    prost::encoding::message::encoded_len(tag, message)
}

/// The bytes of one varint
pub fn varint_len(value: u64) -> usize {
    prost::encoding::encoded_len_varint(value)
}

#[derive(Debug)]
pub enum FrameError {
    TooLarge { len: u64, cap: u32 },
    Truncated,
    Decode(prost::DecodeError),
    Io(io::Error),
}

impl fmt::Display for FrameError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::TooLarge { len, cap } => {
                write!(f, "frame of {len} bytes exceeds the cap of {cap}")
            }
            Self::Truncated => f.write_str("the stream ended inside a frame"),
            Self::Decode(error) => write!(f, "malformed envelope: {error}"),
            Self::Io(error) => write!(f, "read or write failed: {error}"),
        }
    }
}

impl std::error::Error for FrameError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Decode(error) => Some(error),
            Self::Io(error) => Some(error),
            Self::TooLarge { .. } | Self::Truncated => None,
        }
    }
}

impl From<io::Error> for FrameError {
    fn from(error: io::Error) -> Self {
        Self::Io(error)
    }
}

/// The bytes of one frame, the length prefix included; fails when the envelope is larger than `cap`
pub fn encode_frame(envelope: &Envelope, cap: u32) -> Result<Vec<u8>, FrameError> {
    let len = envelope.encoded_len();
    let prefix = match u32::try_from(len) {
        Ok(prefix) if prefix <= cap => prefix,
        _ => {
            return Err(FrameError::TooLarge {
                len: len as u64,
                cap,
            });
        }
    };
    let mut frame = Vec::with_capacity(PREFIX_LEN + len);
    frame.extend_from_slice(&prefix.to_le_bytes());
    envelope.encode_raw(&mut frame);
    Ok(frame)
}

pub fn write_frame(out: &mut impl Write, envelope: &Envelope, cap: u32) -> Result<(), FrameError> {
    out.write_all(&encode_frame(envelope, cap)?)?;
    Ok(())
}

/// The next envelope, or `None` when the stream ends between two frames; a length above `cap` fails before anything is allocated
pub fn read_frame(input: &mut impl Read, cap: u32) -> Result<Option<Envelope>, FrameError> {
    let mut prefix = [0_u8; PREFIX_LEN];
    match read_up_to(input, &mut prefix)? {
        0 => return Ok(None),
        PREFIX_LEN => {}
        _ => return Err(FrameError::Truncated),
    }
    let len = u32::from_le_bytes(prefix);
    if len > cap {
        return Err(FrameError::TooLarge {
            len: u64::from(len),
            cap,
        });
    }
    let mut body = Vec::new();
    input.by_ref().take(u64::from(len)).read_to_end(&mut body)?;
    if body.len() as u64 != u64::from(len) {
        return Err(FrameError::Truncated);
    }
    Envelope::decode(body.as_slice())
        .map(Some)
        .map_err(FrameError::Decode)
}

fn read_up_to(input: &mut impl Read, buf: &mut [u8]) -> io::Result<usize> {
    let mut filled = 0;
    while let Some(rest) = buf.get_mut(filled..).filter(|rest| !rest.is_empty()) {
        match input.read(rest) {
            Ok(0) => break,
            Ok(n) => filled += n,
            Err(error) if error.kind() == io::ErrorKind::Interrupted => {}
            Err(error) => return Err(error),
        }
    }
    Ok(filled)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::v1::{Ack, envelope::Body};

    fn ack(seq: u64) -> Envelope {
        Envelope {
            body: Some(Body::Ack(Ack { seq })),
        }
    }

    #[test]
    fn frames_round_trip_back_to_back() {
        let mut stream = Vec::new();
        for seq in [1, 300, u64::MAX] {
            write_frame(&mut stream, &ack(seq), MAX_FRAME_TO_HELPER).unwrap();
        }
        let mut input = stream.as_slice();
        for seq in [1, 300, u64::MAX] {
            let envelope = read_frame(&mut input, MAX_FRAME_TO_HELPER).unwrap();
            assert_eq!(envelope, Some(ack(seq)));
        }
        assert!(
            read_frame(&mut input, MAX_FRAME_TO_HELPER)
                .unwrap()
                .is_none()
        );
    }

    #[test]
    fn the_prefix_is_little_endian_and_counts_the_body_only() {
        let frame = encode_frame(&ack(1), MAX_FRAME_TO_HELPER).unwrap();
        assert_eq!(frame, [4, 0, 0, 0, 0x22, 0x02, 0x08, 0x01]);
    }

    #[test]
    fn an_oversized_prefix_fails_before_reading_the_body() {
        let mut input: &[u8] = &(MAX_FRAME_FROM_HELPER + 1).to_le_bytes();
        let error = read_frame(&mut input, MAX_FRAME_FROM_HELPER).unwrap_err();
        assert!(matches!(error, FrameError::TooLarge { .. }), "{error}");
        let mut input: &[u8] = &u32::MAX.to_le_bytes();
        assert!(read_frame(&mut input, MAX_FRAME_TO_HELPER).is_err());
    }

    #[test]
    fn a_frame_at_the_cap_passes_and_one_byte_more_does_not() {
        let envelope = ack(u64::MAX);
        let len = envelope.encoded_len() as u32;
        assert!(encode_frame(&envelope, len).is_ok());
        assert!(matches!(
            encode_frame(&envelope, len - 1),
            Err(FrameError::TooLarge { .. })
        ));
    }

    #[test]
    fn truncation_is_an_error_but_a_clean_end_is_not() {
        let frame = encode_frame(&ack(7), MAX_FRAME_TO_HELPER).unwrap();
        for cut in 1..frame.len() {
            let mut input = frame.get(..cut).unwrap_or_default();
            let error = read_frame(&mut input, MAX_FRAME_TO_HELPER).unwrap_err();
            assert!(matches!(error, FrameError::Truncated), "{cut}: {error}");
        }
        assert!(
            read_frame(&mut &[][..], MAX_FRAME_TO_HELPER)
                .unwrap()
                .is_none()
        );
    }

    #[test]
    fn a_zero_length_frame_is_an_envelope_without_a_body() {
        let envelope = read_frame(&mut &[0_u8, 0, 0, 0][..], MAX_FRAME_TO_HELPER);
        assert_eq!(envelope.unwrap(), Some(Envelope { body: None }));
    }

    fn frame_of(body: &[u8]) -> Vec<u8> {
        let mut frame = (body.len() as u32).to_le_bytes().to_vec();
        frame.extend_from_slice(body);
        frame
    }

    #[test]
    fn an_inner_length_that_overruns_the_frame_is_a_decode_error() {
        // field 3 (sample) claims 127 bytes and the frame has two
        let frame = frame_of(&[0x1a, 0x7f, 0x08, 0x01]);
        let error = read_frame(&mut frame.as_slice(), MAX_FRAME_FROM_HELPER).unwrap_err();
        assert!(matches!(error, FrameError::Decode(_)), "{error}");
    }

    #[test]
    fn a_frame_of_empty_repeated_entries_decodes_within_the_frame() {
        use crate::v1::envelope::Body;
        let entries = 20_000;
        let sample: Vec<u8> = std::iter::repeat_n([0x3a, 0x00], entries)
            .flatten()
            .collect();
        let mut body = vec![0x1a];
        let mut len = sample.len();
        while len >= 0x80 {
            body.push((len & 0x7f) as u8 | 0x80);
            len >>= 7;
        }
        body.push(len as u8);
        body.extend_from_slice(&sample);
        let frame = frame_of(&body);
        let envelope = read_frame(&mut frame.as_slice(), MAX_FRAME_FROM_HELPER)
            .unwrap()
            .unwrap();
        match envelope.body {
            Some(Body::Sample(sample)) => assert_eq!(sample.added.len(), entries),
            other => panic!("not a sample: {other:?}"),
        }
    }

    #[test]
    fn the_budget_leaves_64_kib_under_the_cap() {
        assert_eq!(FRAME_BUDGET, 16_711_680);
        assert_eq!(Budget::default().left(), FRAME_BUDGET);
    }

    #[test]
    fn a_budget_takes_what_fits_and_nothing_of_what_does_not() {
        let mut budget = Budget::new(10);
        assert!(budget.try_spend(7));
        assert!(!budget.try_spend(4));
        assert_eq!(budget.left(), 3);
        assert!(budget.fits(3) && !budget.fits(4));
        budget.spend(100);
        assert_eq!(budget.left(), 0);
        assert!(budget.try_spend(0));
    }

    #[test]
    fn record_len_is_the_length_of_the_record_on_the_wire() {
        use crate::v1::User;
        for name in [0, 10, 200] {
            let user = User {
                uid: 1000,
                name: vec![b'u'; name],
            };
            let mut wire = Vec::new();
            prost::encoding::message::encode(5, &user, &mut wire);
            assert_eq!(record_len(5, &user), wire.len());
        }
        assert_eq!(varint_len(127), 1);
        assert_eq!(varint_len(128), 2);
        assert_eq!(varint_len(u64::MAX), 10);
    }

    #[test]
    fn garbage_is_an_error_and_never_a_panic() {
        let mut state = 0x9e37_79b9_7f4a_7c15_u64;
        for round in 0..2000_u32 {
            let mut body = Vec::new();
            for _ in 0..(round % 64) {
                state = state
                    .wrapping_mul(6_364_136_223_846_793_005)
                    .wrapping_add(1_442_695_040_888_963_407);
                body.push((state >> 56) as u8);
            }
            let mut stream = (body.len() as u32).to_le_bytes().to_vec();
            stream.extend_from_slice(&body);
            let _ = read_frame(&mut stream.as_slice(), MAX_FRAME_TO_HELPER);
        }
    }
}
