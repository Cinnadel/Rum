//! Texture layouts of the console GPU (RDNA2, GFX10.3): a texture's size and
//! alignment, where each mip and array slice starts, the address of each
//! element, and copies between tiled memory and linear rows.
//!
//! Units: an element is a texel, or a 4x4 block of a block-compressed
//! format. Mips of one array slice (or one depth slab of a thick 3D texture)
//! are stored together, smallest first: the mip tail (the small mips sharing
//! one block) at offset 0, mip 0 last.
//!
//! The code is C++, in `cpp/texture.cpp`; this is its Rust face.

use std::ffi::c_void;
use std::mem::MaybeUninit;

use crate::ffi::{self, MAX_MIPS};

/// A swizzle mode, by its hardware number (addrlib's `ADDR_SW_*` order).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct Swizzle(pub u32);

impl Swizzle {
    pub const LINEAR: Swizzle = Swizzle(0);
    pub const SW_256B_S: Swizzle = Swizzle(1);
    pub const SW_256B_D: Swizzle = Swizzle(2);
    pub const SW_4KB_S: Swizzle = Swizzle(5);
    pub const SW_4KB_D: Swizzle = Swizzle(6);
    pub const SW_64KB_S: Swizzle = Swizzle(9);
    pub const SW_64KB_D: Swizzle = Swizzle(10);
    pub const SW_64KB_S_T: Swizzle = Swizzle(17);
    pub const SW_64KB_D_T: Swizzle = Swizzle(18);
    pub const SW_4KB_S_X: Swizzle = Swizzle(21);
    pub const SW_4KB_D_X: Swizzle = Swizzle(22);
    pub const SW_4KB_R_X: Swizzle = Swizzle(23);
    pub const SW_64KB_Z_X: Swizzle = Swizzle(24);
    pub const SW_64KB_S_X: Swizzle = Swizzle(25);
    pub const SW_64KB_D_X: Swizzle = Swizzle(26);
    pub const SW_64KB_R_X: Swizzle = Swizzle(27);

    /// log2 of the block size in bytes (0 for linear); `None` for modes
    /// GFX10 does not have.
    pub fn block_log2(self) -> Option<u32> {
        Some(match self.0 {
            0 => 0,
            1 | 2 => 8,
            5 | 6 | 21..=23 => 12,
            9 | 10 | 17 | 18 | 24..=27 => 16,
            _ => return None,
        })
    }

    /// Pipe and bank XOR modes (`_T`, `_X`): their addresses depend on the
    /// GPU's pipe configuration.
    pub fn xor(self) -> bool {
        self.0 >= 16
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Dimension {
    Tex1d,
    Tex2d,
    Tex3d,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Error {
    /// The description makes no texture (zero size, bad element size, a
    /// mode this dimension cannot use, too many mips).
    Invalid,
    /// A valid layout whose addressing is not implemented here.
    Unsupported,
    /// A buffer is smaller than the layout or the rows need.
    TooSmall,
}

/// One plane of a texture.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Desc {
    pub dimension: Dimension,
    /// In texels.
    pub width: u32,
    pub height: u32,
    /// Depth of a 3D texture, else the array size.
    pub depth: u32,
    pub mips: u32,
    /// 1, 2, 4, 8 or 16.
    pub element_bytes: u32,
    /// Texels per element side: 1, or 4 for block compression.
    pub block: u32,
    pub samples: u32,
    pub swizzle: Swizzle,
}

/// Where one mip lives inside a slice.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Mip {
    /// Size in elements (depth 1 unless the texture is 3D).
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    /// Padded size in elements: whole blocks, or the tail's share of one.
    pub pitch: u32,
    pub rows: u32,
    pub depth_pitch: u32,
    /// Byte offset of its first block in the slice (0 in the tail).
    pub offset: u64,
    /// In the mip tail: byte offset inside the tail block and the element
    /// position the mip starts at.
    pub tail: Option<Tail>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Tail {
    pub offset: u32,
    pub x: u32,
    pub y: u32,
    pub z: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Layout {
    pub desc: Desc,
    /// Block dimensions in elements (linear: the pitch alignment, 1, 1).
    pub block: [u32; 3],
    /// Log2 of each block dimension for coordinate shifts.
    block_log2: [u32; 3],
    /// 3D blocks span `block[2]` depth slices (GFX10 3D `S` and `D` modes).
    pub thick: bool,
    /// Array slices, depth slices (thin and linear 3D), or depth slabs of
    /// `block[2]` slices (thick 3D), each holding the whole mip chain.
    pub slices: u32,
    /// Bytes of one slice: its whole mip chain.
    pub slice_size: u64,
    pub size: u64,
    pub alignment: u64,
    /// The first mip in the tail; `mips.len()` without one.
    pub first_tail_mip: u32,
    pub mips: Vec<Mip>,
    /// Precomputed block-local byte offsets and strip plan; `None` for linear
    /// and unsupported modes.
    table: Option<Table>,
}

/// One of the C++ code's swizzle tables, which live as long as the process.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct Table(*const c_void);

// SAFETY: the tables never change once made.
unsafe impl Send for Table {}
// SAFETY: as above.
unsafe impl Sync for Table {}

fn status(code: u32) -> Result<(), Error> {
    match code {
        0 => Ok(()),
        2 => Err(Error::Unsupported),
        3 => Err(Error::TooSmall),
        _ => Err(Error::Invalid),
    }
}

const NO_MIP: ffi::Mip = ffi::Mip {
    offset: 0,
    width: 0,
    height: 0,
    depth: 0,
    pitch: 0,
    rows: 0,
    depth_pitch: 0,
    has_tail: 0,
    tail_offset: 0,
    tail_x: 0,
    tail_y: 0,
    tail_z: 0,
    reserved: 0,
};

const NO_LAYOUT: ffi::Layout = ffi::Layout {
    desc: ffi::Desc {
        dimension: 0,
        width: 0,
        height: 0,
        depth: 0,
        mips: 0,
        element_bytes: 0,
        block: 0,
        samples: 0,
        swizzle: 0,
    },
    block: [0; 3],
    block_log2: [0; 3],
    thick: 0,
    slices: 0,
    first_tail_mip: 0,
    slice_size: 0,
    size: 0,
    alignment: 0,
    table: std::ptr::null(),
};

impl Mip {
    fn from_ffi(m: &ffi::Mip) -> Self {
        Self {
            width: m.width,
            height: m.height,
            depth: m.depth,
            pitch: m.pitch,
            rows: m.rows,
            depth_pitch: m.depth_pitch,
            offset: m.offset,
            tail: (m.has_tail != 0).then_some(Tail {
                offset: m.tail_offset,
                x: m.tail_x,
                y: m.tail_y,
                z: m.tail_z,
            }),
        }
    }

    fn to_ffi(self) -> ffi::Mip {
        let tail = self.tail.unwrap_or(Tail {
            offset: 0,
            x: 0,
            y: 0,
            z: 0,
        });
        ffi::Mip {
            offset: self.offset,
            width: self.width,
            height: self.height,
            depth: self.depth,
            pitch: self.pitch,
            rows: self.rows,
            depth_pitch: self.depth_pitch,
            has_tail: self.tail.is_some().into(),
            tail_offset: tail.offset,
            tail_x: tail.x,
            tail_y: tail.y,
            tail_z: tail.z,
            reserved: 0,
        }
    }
}

impl Desc {
    fn to_ffi(self) -> ffi::Desc {
        ffi::Desc {
            dimension: self.dimension as u32,
            width: self.width,
            height: self.height,
            depth: self.depth,
            mips: self.mips,
            element_bytes: self.element_bytes,
            block: self.block,
            samples: self.samples,
            swizzle: self.swizzle.0,
        }
    }
}

impl Layout {
    pub fn new(desc: &Desc) -> Result<Layout, Error> {
        let mut l = NO_LAYOUT;
        let mut mips = [const { MaybeUninit::<ffi::Mip>::uninit() }; MAX_MIPS];
        // SAFETY: the C++ code writes one layout and at most MAX_MIPS mips.
        status(unsafe { ffi::larp_layout_new(&desc.to_ffi(), &mut l, mips.as_mut_ptr().cast()) })?;
        // SAFETY: a layout has `desc.mips` mips, at most MAX_MIPS, all written.
        let mips = unsafe { std::slice::from_raw_parts(mips.as_ptr().cast(), desc.mips as usize) };
        Ok(Self::from_ffi(*desc, &l, mips))
    }

    fn from_ffi(desc: Desc, l: &ffi::Layout, mips: &[ffi::Mip]) -> Self {
        Layout {
            desc,
            block: l.block,
            block_log2: l.block_log2,
            thick: l.thick != 0,
            slices: l.slices,
            slice_size: l.slice_size,
            size: l.size,
            alignment: l.alignment,
            first_tail_mip: l.first_tail_mip,
            mips: mips.iter().map(Mip::from_ffi).collect(),
            table: (!l.table.is_null()).then_some(Table(l.table)),
        }
    }

    fn to_ffi(&self) -> ffi::Layout {
        ffi::Layout {
            desc: self.desc.to_ffi(),
            block: self.block,
            block_log2: self.block_log2,
            thick: self.thick.into(),
            slices: self.slices,
            first_tail_mip: self.first_tail_mip,
            slice_size: self.slice_size,
            size: self.size,
            alignment: self.alignment,
            table: self.table.map_or(std::ptr::null(), |t| t.0),
        }
    }

    /// Whether [`Layout::offset`] and the copies work for this layout:
    /// linear and the modes without pipe or bank XOR, single-sampled.
    ///
    /// shortcut: no addressing for the XOR modes (`_X`, `_T`) and MSAA;
    /// they need the GPU's pipe and bank configuration (Series X and S
    /// differ). Titles use them for render targets and depth, which the
    /// host renders; add them when a title copies into or out of one.
    pub fn addressable(&self) -> bool {
        self.desc.swizzle == Swizzle::LINEAR || self.table.is_some()
    }

    /// Byte offset of element (`x`, `y`) of mip `mip` in array slice or
    /// depth slice `z`. Coordinates must lie inside the mip.
    pub fn offset(&self, mip: u32, x: u32, y: u32, z: u32) -> Result<u64, Error> {
        let m = self.mips.get(mip as usize).ok_or(Error::Invalid)?.to_ffi();
        let mut offset = 0;
        // SAFETY: plain values in and out; the C++ code checks the position.
        status(unsafe { ffi::larp_layout_offset(&self.to_ffi(), &m, x, y, z, &mut offset) })?;
        Ok(offset)
    }

    /// Depth slices a subresource of mip `mip` covers: the mip's depth for
    /// 3D textures, else 1 (one array slice).
    pub fn subresource_depth(&self, mip: u32) -> u32 {
        self.mips.get(mip as usize).map_or(0, |m| m.depth)
    }

    /// The bytes from the texture's start that mip `first` and the smaller
    /// ones take: the smaller a mip, the nearer the start it lies, so a
    /// title that streams textures has memory for the smaller mips only and
    /// another texture right behind them. All of the layout where slices
    /// follow each other (each holds its whole chain).
    pub fn bytes_from(&self, first: u32) -> u64 {
        // Here and not in C++: handing the mips over takes longer.
        let d = &self.desc;
        let smaller = self.mips.get(first as usize..).unwrap_or_default();
        if first == 0
            || self.slices != 1
            || self.thick
            || d.dimension == Dimension::Tex3d
            || d.samples != 1
            || first >= d.mips
            || smaller.is_empty()
        {
            return self.size;
        }
        let end = |m: &Mip| match m.tail {
            Some(_) => self.alignment,
            None => m.offset + u64::from(m.pitch) * u64::from(m.rows) * u64::from(d.element_bytes),
        };
        smaller.iter().map(end).max().unwrap_or(0).min(self.size)
    }

    /// One subresource where this layout places it. Callers move the mips of
    /// a copy of a layout to detile a buffer that holds only some of them.
    fn piece(&self, mip: u32, slice: u32) -> Result<ffi::Piece, Error> {
        let m = self.mips.get(mip as usize).ok_or(Error::Invalid)?;
        Ok(ffi::Piece {
            held: self.bytes_from(mip),
            offset: m.offset,
            slice_size: self.slice_size,
            slices: self.slices,
            mip,
            slice,
            has_tail: m.tail.is_some().into(),
            tail_x: m.tail.map_or(0, |t| t.x),
            tail_y: m.tail.map_or(0, |t| t.y),
        })
    }

    /// Copies one subresource out of tiled memory (the whole texture,
    /// [`Layout::size`] bytes, or the [`Layout::bytes_from`] of the mip)
    /// into linear rows: mip `mip` of array slice
    /// `slice` (3D: every depth slice of the mip, `slice` 0). Rows are
    /// `row_pitch` bytes apart, depth slices `depth_pitch`.
    pub fn detile(
        &self,
        tiled: &[u8],
        mip: u32,
        slice: u32,
        linear: &mut [u8],
        row_pitch: usize,
        depth_pitch: usize,
    ) -> Result<(), Error> {
        let piece = self.piece(mip, slice)?;
        // SAFETY: both slices with their lengths, which the C++ code checks
        // against the reach of the copy, whatever `self` says; it reads
        // the first and writes the second.
        status(unsafe {
            ffi::larp_layout_detile(
                &self.desc.to_ffi(),
                &piece,
                tiled.as_ptr(),
                tiled.len(),
                linear.as_mut_ptr(),
                linear.len(),
                row_pitch,
                depth_pitch,
            )
        })
    }

    /// The reverse of [`Layout::detile`]: linear rows into tiled memory.
    pub fn tile(
        &self,
        tiled: &mut [u8],
        mip: u32,
        slice: u32,
        linear: &[u8],
        row_pitch: usize,
        depth_pitch: usize,
    ) -> Result<(), Error> {
        let piece = self.piece(mip, slice)?;
        // SAFETY: as for `detile`, the other way round.
        status(unsafe {
            ffi::larp_layout_tile(
                &self.desc.to_ffi(),
                &piece,
                tiled.as_mut_ptr(),
                tiled.len(),
                linear.as_ptr(),
                linear.len(),
                row_pitch,
                depth_pitch,
            )
        })
    }
}

/// What a DXGI format stores per element: bytes, texels per element side
/// (4 for block compression), and whether its stencil is a second plane
/// (the GPU keeps depth and stencil apart).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Format {
    pub bytes: u32,
    pub block: u32,
    pub stencil: bool,
}

/// By DXGI format number. `None` for 96-bit, 1-bit, packed 4:2:2 and video
/// formats.
///
/// shortcut: those formats have no layout here; add them when a title uses
/// one.
pub fn format(dxgi: u32) -> Option<Format> {
    let mut f = ffi::Format {
        bytes: 0,
        block: 0,
        stencil: 0,
    };
    // SAFETY: plain values in and out.
    let known = unsafe { ffi::larp_format(dxgi, &mut f) } != 0;
    known.then_some(Format {
        bytes: f.bytes,
        block: f.block,
        stencil: f.stencil != 0,
    })
}

/// A texture as the console allocates it: a D3D12-style description with
/// a swizzle mode.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct TextureDesc {
    pub dimension: Dimension,
    /// In texels.
    pub width: u32,
    pub height: u32,
    /// Depth of a 3D texture, else the array size.
    pub depth_or_array: u32,
    /// 0: the full chain.
    pub mips: u32,
    /// DXGI format number.
    pub format: u32,
    pub samples: u32,
    pub swizzle: Swizzle,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Plane {
    /// From the start of the texture.
    pub offset: u64,
    pub stencil: bool,
    pub layout: Layout,
}

/// Every data plane of a texture (depth, then stencil), placed one after
/// the other.
///
/// shortcut: no compression metadata planes (HTILE, CMASK, FMASK, DCC);
/// the console adds them to render targets and depth buffers unless the
/// description denies them, so those are smaller here than on the console.
/// The host GPU renders them, so nothing reads that memory; add the planes
/// if a title sizes a pool from console sizes and runs out.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Texture {
    pub planes: Vec<Plane>,
    pub size: u64,
    pub alignment: u64,
}

impl Texture {
    pub fn new(desc: &TextureDesc) -> Result<Texture, Error> {
        let d = ffi::TextureDesc {
            dimension: desc.dimension as u32,
            width: desc.width,
            height: desc.height,
            depth_or_array: desc.depth_or_array,
            mips: desc.mips,
            format: desc.format,
            samples: desc.samples,
            swizzle: desc.swizzle.0,
        };
        let mut planes = [const {
            ffi::Plane {
                offset: 0,
                layout: NO_LAYOUT,
                mips: [NO_MIP; MAX_MIPS],
            }
        }; 2];
        let (mut count, mut size, mut alignment) = (0, 0, 0);
        // SAFETY: the C++ code writes at most two planes and the counts.
        status(unsafe {
            ffi::larp_texture_new(
                &d,
                planes.as_mut_ptr(),
                &mut count,
                &mut size,
                &mut alignment,
            )
        })?;
        let planes = planes[..count as usize]
            .iter()
            .enumerate()
            .map(|(i, p)| {
                let of = &p.layout.desc;
                let own = Desc {
                    dimension: desc.dimension,
                    width: of.width,
                    height: of.height,
                    depth: of.depth,
                    mips: of.mips,
                    element_bytes: of.element_bytes,
                    block: of.block,
                    samples: of.samples,
                    swizzle: desc.swizzle,
                };
                Plane {
                    offset: p.offset,
                    stencil: i == 1,
                    layout: Layout::from_ffi(own, &p.layout, &p.mips[..of.mips as usize]),
                }
            })
            .collect();
        Ok(Texture {
            planes,
            size,
            alignment,
        })
    }
}
