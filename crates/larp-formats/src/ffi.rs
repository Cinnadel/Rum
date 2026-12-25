//! `cpp/larp_formats.h`: the C interface of this crate's C++ code. Every
//! struct mirrors one there.

use std::ffi::c_void;

/// Memory the C++ code allocated.
#[repr(C)]
pub struct Buf {
    data: *mut c_void,
    bytes: usize,
}

impl Buf {
    pub const fn empty() -> Self {
        Self {
            data: std::ptr::null_mut(),
            bytes: 0,
        }
    }

    /// The buffer's items.
    ///
    /// # Safety
    /// The buffer must be empty or hold `T`s, one after the other.
    pub unsafe fn to_vec<T: Copy>(&self) -> Vec<T> {
        if self.bytes == 0 {
            return Vec::new();
        }
        // SAFETY: the caller's, and malloc aligns for every struct here.
        unsafe { std::slice::from_raw_parts(self.data.cast::<T>(), self.bytes / size_of::<T>()) }
            .to_vec()
    }
}

impl Drop for Buf {
    fn drop(&mut self) {
        // SAFETY: this owns the memory, and freeing null does nothing.
        unsafe {
            larp_buf_free(RawBuf {
                data: self.data,
                bytes: self.bytes,
            })
        };
    }
}

/// A [`Buf`] on its way back.
#[repr(C)]
struct RawBuf {
    data: *mut c_void,
    bytes: usize,
}

// Texture layouts.

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Desc {
    pub dimension: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub mips: u32,
    pub element_bytes: u32,
    pub block: u32,
    pub samples: u32,
    pub swizzle: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Mip {
    pub offset: u64,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub pitch: u32,
    pub rows: u32,
    pub depth_pitch: u32,
    pub has_tail: u32,
    pub tail_offset: u32,
    pub tail_x: u32,
    pub tail_y: u32,
    pub tail_z: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Layout {
    pub desc: Desc,
    pub block: [u32; 3],
    pub block_log2: [u32; 3],
    pub thick: u32,
    pub slices: u32,
    pub first_tail_mip: u32,
    pub slice_size: u64,
    pub size: u64,
    pub alignment: u64,
    pub table: *const c_void,
}

#[repr(C)]
pub struct Piece {
    pub held: u64,
    pub offset: u64,
    pub slice_size: u64,
    pub slices: u32,
    pub mip: u32,
    pub slice: u32,
    pub has_tail: u32,
    pub tail_x: u32,
    pub tail_y: u32,
}

#[repr(C)]
pub struct Format {
    pub bytes: u32,
    pub block: u32,
    pub stencil: u32,
}

#[repr(C)]
pub struct TextureDesc {
    pub dimension: u32,
    pub width: u32,
    pub height: u32,
    pub depth_or_array: u32,
    pub mips: u32,
    pub format: u32,
    pub samples: u32,
    pub swizzle: u32,
}

pub const MAX_MIPS: usize = 16;

#[repr(C)]
pub struct Plane {
    pub offset: u64,
    pub layout: Layout,
    pub mips: [Mip; MAX_MIPS],
}

// XMA2 audio.

#[repr(C)]
pub struct Packet {
    pub frames: u32,
    pub first_frame_bit: u32,
    pub skip: u32,
}

#[repr(C)]
pub struct Frame {
    pub bits: usize,
    pub start: usize,
    pub next: usize,
    pub has_next: u32,
}

#[repr(C)]
#[derive(Default, Clone, Copy, Debug, PartialEq, Eq)]
pub struct Cursor {
    data_ptr: usize,
    data_len: usize,
    expected_bit: usize,
    packet_index: usize,
    frame_index: u32,
    known: u32,
}

/// The most bytes a frame takes: its length has 15 bits.
pub const FRAME_BYTES: usize = 4096;

/// A C++ object, only held by pointer.
#[repr(C)]
pub struct Opaque {
    _data: [u8; 0],
}

// AS3 bytecode.

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AbcBody {
    pub parameters: u32,
    pub max_stack: u32,
    pub locals: u32,
    pub code: *const u8,
    pub code_len: usize,
}

#[repr(C)]
pub struct AbcMethod {
    pub name: u32,
    pub body: AbcBody,
}

// Scaleform movies.

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Point {
    pub x: i32,
    pub y: i32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Edge {
    pub curve: u32,
    pub control: Point,
    pub to: Point,
}

#[repr(C)]
pub struct Contour {
    pub start: Point,
    pub edges: *const Edge,
    pub count: usize,
}

#[repr(C)]
pub struct Look {
    pub low: Point,
    pub high: Point,
    pub solid: u32,
    pub rgba: [u8; 4],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ShapeCount {
    pub id: u32,
    pub count: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Placement {
    pub frame: u16,
    pub depth: u16,
    pub change: u16,
    pub character: u16,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Sprite {
    pub id: u32,
    pub placements: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Class {
    pub at: usize,
    pub len: usize,
    pub id: u32,
}

#[repr(C)]
pub struct ShapeBody {
    pub bytes: *const u8,
    pub len: usize,
    pub id: u32,
}

#[repr(C)]
pub struct SpriteCopy {
    pub from: *const Opaque,
    pub name: *const u8,
    pub name_len: usize,
    pub sprite: u32,
}

unsafe extern "C" {
    fn larp_buf_free(buf: RawBuf);

    #[cfg(test)]
    pub fn larp_layout_limit(wide: u32);
    pub fn larp_layout_new(desc: *const Desc, out: *mut Layout, mips: *mut Mip) -> u32;
    pub fn larp_layout_offset(
        l: *const Layout,
        m: *const Mip,
        x: u32,
        y: u32,
        z: u32,
        out: *mut u64,
    ) -> u32;
    pub fn larp_layout_detile(
        desc: *const Desc,
        piece: *const Piece,
        tiled: *const u8,
        tiled_len: usize,
        linear: *mut u8,
        linear_len: usize,
        row_pitch: usize,
        depth_pitch: usize,
    ) -> u32;
    pub fn larp_layout_tile(
        desc: *const Desc,
        piece: *const Piece,
        tiled: *mut u8,
        tiled_len: usize,
        linear: *const u8,
        linear_len: usize,
        row_pitch: usize,
        depth_pitch: usize,
    ) -> u32;
    pub fn larp_format(dxgi: u32, out: *mut Format) -> u32;
    pub fn larp_texture_new(
        desc: *const TextureDesc,
        planes: *mut Plane,
        count: *mut u32,
        size: *mut u64,
        alignment: *mut u64,
    ) -> u32;

    pub fn larp_xma_packet(data: *const u8, len: usize, index: usize, out: *mut Packet) -> u32;
    pub fn larp_xma_read_frame(
        data: *const u8,
        len: usize,
        start: usize,
        out: *mut u8,
        cursor: *mut Cursor,
        frame: *mut Frame,
    ) -> u32;
    pub fn larp_xma_new(channels: u32, sample_rate: u32, simd: u32) -> *mut Opaque;
    pub fn larp_xma_clone(d: *const Opaque) -> *mut Opaque;
    pub fn larp_xma_free(d: *mut Opaque);
    pub fn larp_xma_reset(d: *mut Opaque);
    pub fn larp_xma_decode(
        d: *mut Opaque,
        data: *const u8,
        len: usize,
        bits: usize,
        out: *mut i16,
    ) -> u32;
    pub fn larp_xma_flush(d: *mut Opaque, out: *mut i16);

    pub fn larp_abc_put_u30(value: u32, out: *mut u8) -> usize;
    pub fn larp_abc_new() -> *mut Opaque;
    pub fn larp_abc_free(abc: *mut Opaque);
    pub fn larp_abc_string(abc: *mut Opaque, text: *const u8, len: usize) -> u32;
    pub fn larp_abc_qname(
        abc: *mut Opaque,
        package: *const u8,
        package_len: usize,
        name: *const u8,
        name_len: usize,
    ) -> u32;
    pub fn larp_abc_class_name(abc: *mut Opaque, full: *const u8, len: usize) -> u32;
    pub fn larp_abc_class(
        abc: *mut Opaque,
        name: u32,
        ancestry: *const u32,
        ancestors: usize,
        constructor: *const AbcBody,
        slots: *const u32,
        slot_count: usize,
        methods: *const AbcMethod,
        method_count: usize,
    ) -> u32;
    pub fn larp_abc_write(abc: *mut Opaque, out: *mut Buf);

    pub fn larp_gfx_names_movie(header: *const u8, len: usize) -> u32;
    pub fn larp_gfx_parse(bytes: *const u8, len: usize) -> *mut Opaque;
    pub fn larp_gfx_free(movie: *mut Opaque);
    pub fn larp_gfx_shape_counts(movie: *const Opaque, out: *mut Buf);
    pub fn larp_gfx_shape_look(movie: *const Opaque, id: u32, out: *mut Look) -> u32;
    pub fn larp_gfx_defines_buttons(movie: *const Opaque) -> u32;
    pub fn larp_gfx_timeline(movie: *const Opaque, out: *mut Buf) -> u32;
    pub fn larp_gfx_sprites(movie: *const Opaque, sprites: *mut Buf, placements: *mut Buf) -> u32;
    pub fn larp_gfx_classes(movie: *const Opaque, out: *mut Buf) -> u32;
    pub fn larp_gfx_replace_shapes(
        movie: *const Opaque,
        bodies: *const ShapeBody,
        count: usize,
        out: *mut Buf,
    ) -> u32;
    pub fn larp_gfx_with_sprite_copies(
        movie: *const Opaque,
        copies: *const SpriteCopy,
        count: usize,
        abc: *const u8,
        abc_len: usize,
        out: *mut Buf,
    ) -> u32;
    pub fn larp_gfx_shape(
        id: u32,
        rgba: *const u8,
        contours: *const Contour,
        count: usize,
        out: *mut Buf,
    ) -> u32;
}
