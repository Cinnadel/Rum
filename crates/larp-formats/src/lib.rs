//! Platform-level data formats, shared by every Xbox Series title.
//!
//! Each module is pure (bytes in, bytes out, no I/O): [`texture`] (the
//! GPU's tiled texture layouts and copies to and from linear rows). Planned:
//! BCPack textures, audio codecs (XMA2, Opus), and the zlib streams used by
//! hardware decompression.
//!
//! [`abc`], [`gfx`], [`texture`] and [`xma`] are C++ (the `cpp` folder, built
//! by `build.rs`) behind the safe types here. The Rust they were ported from
//! is kept in `reference` for the tests, which hold the two together.

pub mod abc;
pub mod bcpack;
mod ffi;
pub mod gfx;
pub mod texture;
pub mod xma;

/// The Rust code the C++ was ported from, with its own tests.
#[cfg(test)]
#[allow(dead_code)]
mod reference {
    pub mod abc;
    pub mod gfx;
    pub mod texture;
    pub mod xma;
}

#[cfg(test)]
mod parity;
