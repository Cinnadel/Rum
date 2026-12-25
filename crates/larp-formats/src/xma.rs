//! XMA2, the console's hardware audio codec: mono or stereo WMA Pro frames of
//! 512 samples per channel, packed into 2048-byte packets.
//!
//! A packet starts with a 32-bit header (MSB first): the number of frames
//! that begin in it (6 bits), the number of bits that finish the previous
//! frame before the first new one (15), metadata (3) and how many packets of
//! other streams follow before this stream's next packet (8). Every frame
//! starts with its length in bits (15) and ends with a "more frames" bit.
//!
//! The frame decoder follows FFmpeg's `wmaprodec.c` (LGPL-2.1-or-later, used
//! under GPL-3.0-or-later) restricted to what XMA needs: at most two
//! channels, four subframe sizes (512 down to 128), no LFE channel.
//!
//! The code is C++, in `cpp/xma.cpp`; this is its Rust face.

use std::ptr::NonNull;
use std::sync::OnceLock;

use crate::ffi;

pub const PACKET_BYTES: usize = 2048;
/// Samples per channel in one frame.
pub const FRAME_SAMPLES: usize = 512;
/// Samples per channel in one subframe, the unit of skips and loop ends.
pub const SUBFRAME_SAMPLES: usize = 128;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Error(pub &'static str);

impl std::fmt::Display for Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "XMA: {}", self.0)
    }
}

impl std::error::Error for Error {}

/// By the C++ code's `Fault` numbers.
const FAULTS: [&str; 16] = [
    "",
    "frame overread",
    "subframe length",
    "too many subframes",
    "channel longer than a frame",
    "tile header",
    "channel transform bit",
    "channel transform type",
    "vector coefficients",
    "run level coefficients",
    "scale factor run",
    "no channel in subframe",
    "reserved bit",
    "vector coefficient count",
    "subframe overrun",
    "subframe overread",
];

/// A packet's header fields.
#[derive(Debug, Clone, Copy)]
pub struct Packet {
    pub frames: u32,
    pub first_frame_bit: u32,
    pub skip: u32,
}

pub fn packet(data: &[u8], index: usize) -> Option<Packet> {
    let mut p = ffi::Packet {
        frames: 0,
        first_frame_bit: 0,
        skip: 0,
    };
    // SAFETY: a slice with its length, and one packet out.
    let read = unsafe { ffi::larp_xma_packet(data.as_ptr(), data.len(), index, &mut p) } != 0;
    read.then_some(Packet {
        frames: p.frames,
        first_frame_bit: p.first_frame_bit,
        skip: p.skip,
    })
}

/// Metadata returned by [`read_frame_into`] and [`read_frame_into_with_cursor`].
#[derive(Debug, Clone, Copy)]
pub struct FrameMeta {
    pub bits: usize,
    /// Bit offset in the buffer where it starts, and where the next frame
    /// starts (`None` when the buffer has no further frame).
    pub start: usize,
    pub next: Option<usize>,
}

/// Cached within-packet frame index from sequential
/// [`read_frame_into_with_cursor`] calls so advancing within a packet is `O(1)`
/// instead of rescanning from `first_frame_bit` on every frame (LarpCity `#3828`).
#[derive(Default, Clone, Copy, Debug, PartialEq, Eq)]
pub struct PacketCursor(ffi::Cursor);

/// One frame's bits gathered out of its packets.
#[derive(Debug, Clone)]
pub struct Frame {
    /// The frame from its length field on, MSB first.
    pub data: Vec<u8>,
    pub bits: usize,
    /// Bit offset in the buffer where it starts, and where the next frame
    /// starts (`None` when the buffer has no further frame).
    pub start: usize,
    pub next: Option<usize>,
}

/// Reads the frame starting at bit `start` into `out` (cleared and reused;
/// empty on failure), returning its length and next-frame offset.
pub fn read_frame_into(data: &[u8], start: usize, out: &mut Vec<u8>) -> Option<FrameMeta> {
    read(data, start, out, std::ptr::null_mut())
}

/// Sequential variant of [`read_frame_into`] that carries the within-packet
/// frame index in `cursor` across consecutive frames, avoiding `O(frames^2)`
/// rescans per packet while matching [`read_frame_into`] identically on seeks
/// or buffer changes.
pub fn read_frame_into_with_cursor(
    data: &[u8],
    start: usize,
    out: &mut Vec<u8>,
    cursor: &mut PacketCursor,
) -> Option<FrameMeta> {
    read(data, start, out, &mut cursor.0)
}

fn read(
    data: &[u8],
    start: usize,
    out: &mut Vec<u8>,
    cursor: *mut ffi::Cursor,
) -> Option<FrameMeta> {
    out.clear();
    out.reserve(ffi::FRAME_BYTES);
    let mut f = ffi::Frame {
        bits: 0,
        start: 0,
        next: 0,
        has_next: 0,
    };
    // SAFETY: `out` has room for the longest frame; on success the C++ code
    // wrote the bytes the frame's bits take. `cursor` is null or a cursor.
    unsafe {
        let to = out.as_mut_ptr();
        if ffi::larp_xma_read_frame(data.as_ptr(), data.len(), start, to, cursor, &mut f) == 0 {
            return None;
        }
        out.set_len(f.bits.div_ceil(8));
    }
    Some(FrameMeta {
        bits: f.bits,
        start: f.start,
        next: (f.has_next != 0).then_some(f.next),
    })
}

/// Reads the frame starting at bit `start` (a frame start inside a packet's
/// payload) of `data`, a buffer of whole packets of one stream.
pub fn read_frame(data: &[u8], start: usize) -> Option<Frame> {
    let mut out = Vec::new();
    let meta = read_frame_into(data, start, &mut out)?;
    Some(Frame {
        data: out,
        bits: meta.bits,
        start: meta.start,
        next: meta.next,
    })
}

/// `LARP_XMA_SIMD=0` keeps the decoder to scalar code. Read once.
fn simd() -> bool {
    static SIMD: OnceLock<bool> = OnceLock::new();
    *SIMD.get_or_init(|| {
        std::env::var("LARP_XMA_SIMD")
            .ok()
            .is_none_or(|v| v.trim() != "0")
    })
}

/// Decodes the frames of one mono or stereo stream.
pub struct Decoder {
    decoder: NonNull<ffi::Opaque>,
    channels: usize,
}

// SAFETY: this alone owns the C++ decoder, which has no tie to a thread.
unsafe impl Send for Decoder {}
// SAFETY: a shared decoder can only be cloned, which just reads it.
unsafe impl Sync for Decoder {}

impl Clone for Decoder {
    fn clone(&self) -> Self {
        // SAFETY: a live decoder.
        let copy = unsafe { ffi::larp_xma_clone(self.decoder.as_ptr()) };
        Self {
            decoder: NonNull::new(copy).expect("a decoder"),
            channels: self.channels,
        }
    }
}

impl Drop for Decoder {
    fn drop(&mut self) {
        // SAFETY: the decoder this owns.
        unsafe { ffi::larp_xma_free(self.decoder.as_ptr()) };
    }
}

/// What the decoder needs from the stream format: the channel count and
/// the sample rate, which sets the scale factor band layout.
impl Decoder {
    pub fn new(channels: usize, sample_rate: u32) -> Decoder {
        Self::with_simd(channels, sample_rate, simd())
    }

    fn with_simd(channels: usize, sample_rate: u32, simd: bool) -> Decoder {
        let channels = channels.clamp(1, 2);
        // SAFETY: plain values; never null (it aborts without memory).
        let decoder = unsafe { ffi::larp_xma_new(channels as u32, sample_rate, simd.into()) };
        Decoder {
            decoder: NonNull::new(decoder).expect("a decoder"),
            channels,
        }
    }

    pub fn channels(&self) -> usize {
        self.channels
    }

    /// Forgets the overlap with earlier frames (a new stream or a seek).
    pub fn reset(&mut self) {
        // SAFETY: a live decoder.
        unsafe { ffi::larp_xma_reset(self.decoder.as_ptr()) };
    }

    /// Decodes one frame (`frame.data`, `frame.bits`) and appends
    /// `FRAME_SAMPLES` interleaved samples per channel to `out`.
    pub fn decode(&mut self, data: &[u8], bits: usize, out: &mut Vec<i16>) -> Result<(), Error> {
        let samples = FRAME_SAMPLES * self.channels;
        out.reserve(samples);
        // SAFETY: a live decoder and a slice with its length. The C++ code
        // writes every sample there is now room for, on errors too.
        let fault = unsafe {
            let to = out.as_mut_ptr().add(out.len());
            let fault =
                ffi::larp_xma_decode(self.decoder.as_ptr(), data.as_ptr(), data.len(), bits, to);
            out.set_len(out.len() + samples);
            fault
        };
        if fault == 0 {
            Ok(())
        } else {
            Err(Error(FAULTS[fault as usize]))
        }
    }

    /// The overlap left after the last frame, then silence: half a frame of
    /// samples per channel.
    pub fn flush(&mut self, out: &mut Vec<i16>) {
        let samples = FRAME_SAMPLES / 2 * self.channels;
        out.reserve(samples);
        // SAFETY: as in `decode`.
        unsafe {
            ffi::larp_xma_flush(self.decoder.as_ptr(), out.as_mut_ptr().add(out.len()));
            out.set_len(out.len() + samples);
        }
    }
}

#[cfg(test)]
impl Decoder {
    /// A decoder on scalar or the best vector code, for tests.
    pub(crate) fn on(channels: usize, sample_rate: u32, simd: bool) -> Decoder {
        Self::with_simd(channels, sample_rate, simd)
    }
}
