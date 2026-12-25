// Texture layouts of the console GPU (RDNA2, GFX10.3). ../src/texture.rs says
// what they are; this is the code.
//
// The algorithm follows AMD's address library (addrlib), as shipped in Mesa
// under `src/amd/addrlib`: block dimensions, mip placement and mip tails
// from `gfx10addrlib.cpp` and `addrlib2.cpp`
// (`ComputeSurfaceInfoMacroTiled`, `ComputeThinBlockDimension`,
// `GetMipTailDim`, `GetMaxNumMipsInTail`, `HwlComputeSurfaceInfoLinear`,
// `ComputeSurfaceAddrFromCoordMacroTiled`), and the 256-byte micro tile
// patterns in `MICRO` from `gfx10SwizzlePattern.h` (the RB+ tables, as on
// RDNA2). addrlib carries this notice:
//
// Copyright (C) 2007-2026 Advanced Micro Devices, Inc. All rights reserved.
// SPDX-License-Identifier: MIT
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions: the above copyright notice and this permission
// notice shall be included in all copies or substantial portions of the
// Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
// EXPRESS OR IMPLIED.
#include <atomic>
#include <initializer_list>

#include "common.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <process.h>
#include <windows.h>
#else
#include <thread>
#endif

using namespace larp;

namespace {

enum Status : u32 { OK, INVALID, UNSUPPORTED, TOO_SMALL };
enum Dimension : u32 { TEX_1D, TEX_2D, TEX_3D };

constexpr u32 LINEAR = 0;

// log2 of the block size in bytes (0 for linear), or -1 for modes GFX10 does
// not have.
constexpr int swizzle_block_log2(u32 s) {
    switch (s) {
    case 0:
        return 0;
    case 1: case 2:
        return 8;
    case 5: case 6: case 21: case 22: case 23:
        return 12;
    case 9: case 10: case 17: case 18: case 24: case 25: case 26: case 27:
        return 16;
    default:
        return -1;
    }
}
constexpr bool in(u32 v, std::initializer_list<u32> set) {
    for (u32 s : set)
        if (s == v)
            return true;
    return false;
}
constexpr bool standard(u32 s) { return in(s, {1, 5, 9, 17, 21, 25}); }
constexpr bool display(u32 s) { return in(s, {2, 6, 10, 18, 22, 26}); }
constexpr bool z_order(u32 s) { return s == 24; }
// Pipe and bank XOR modes (_T, _X): their addresses depend on the GPU.
constexpr bool is_xor(u32 s) { return s >= 16; }

constexpr bool power_of_two(u32 v) { return v != 0 && (v & (v - 1)) == 0; }
constexpr u32 div_ceil(u32 a, u32 b) { return (a + b - 1) / b; }
constexpr u32 round_up(u32 a, u32 b) { return div_ceil(a, b) * b; }
constexpr u32 log2_exact(u32 v) { return log2_floor(v); }

// Elements along one side of a mip, as data and copies see it: texels halve
// rounding down (to at least 1), then round up to whole elements.
constexpr u32 dim(u32 texels, u32 mip, u32 block) {
    return div_ceil(max_of(texels >> mip, 1u), block);
}
// The same for placement: addrlib halves mip 0's elements rounding up, which
// can be one more than dim for odd sizes.
constexpr u32 padded_dim(u32 texels, u32 mip, u32 block) {
    return div_ceil(div_ceil(max_of(texels, 1u), block), 1u << mip);
}

// Runs of a macro-tile that lie together in memory: `rows` consecutive rows
// of `run` bytes each make one chunk.
enum class Strip : u8 {
    ROWS_4X16, // all thin S modes, 2 and 4 byte D
    ROWS_2X32, // 16 byte D
    ROWS_2X16, // 8 byte D
    SINGLE,    // one row at a time
};

// Byte offsets and copy plan of a macro-tile for one element size.
struct Table {
    u32 axis_len[3];
    u32 axes[3][256]; // byte offsets for coordinates along X, Y, Z
    u32 run_bytes;    // contiguous bytes along X: 4 to 32
    u32 run_elems;
    Strip strip;
    u16 col_runs[256];   // each X run's offset / run_bytes
    u16 col_strips[256]; // each X run's offset / the strip's bytes
};

// Micro tile (256 bytes) patterns by log2 of the element size: for each
// address bit, the element coordinate bit it takes, "--" for the bits inside
// an element. Thin S, thin D, thick S (also the D 3D modes). From addrlib's
// GFX10_SW_256_S_RBPLUS, GFX10_SW_256_D_RBPLUS and GFX10_SW_4K_S3_RBPLUS
// patterns; larger blocks add bits Y, X (thin) or Y, X, Z (thick) in turn.
constexpr const char *MICRO[3][5] = {
    {"x0x1x2x3y0y1y2y3", "--x0x1x2y0y1y2x3", "----x0x1y0y1y2x2", "------x0y0y1x1x2",
     "--------y0y1x0x1"},
    {"x0x1x2y1y0y2x3y3", "--x0x1x2y0y1y2x3", "----x0x1y0y1x2y2", "------x0y0x1x2y1",
     "--------x0y0x1y1"},
    {"x0x1z0y0z1y1x2z2", "--x0z0y0z1y1x1z2", "----x0y0z0y1x1z1", "------x0z0y0x1z1",
     "--------z0y0x0z1"},
};

void build_table(Table &t, u32 kind, u32 element_log2, u32 block_log2) {
    // For each axis, the address bit each coordinate bit lands on.
    u32 bits[3][8], count[3] = {0, 0, 0};
    const char *micro = MICRO[kind][element_log2];
    for (u32 bit = 0; bit < 8; ++bit) {
        if (micro[2 * bit] == '-')
            continue;
        const u32 axis = u32(micro[2 * bit] - 'x'), index = u32(micro[2 * bit + 1] - '0');
        bits[axis][index] = bit;
        count[axis] = max_of(count[axis], index + 1);
    }
    constexpr u32 ORDER[3] = {1, 0, 2};
    for (u32 bit = 8; bit < block_log2; ++bit) {
        const u32 axis = ORDER[(bit - 8) % (kind == 2 ? 3 : 2)];
        bits[axis][count[axis]++] = bit;
    }
    for (u32 a = 0; a < 3; ++a) {
        t.axis_len[a] = 1u << count[a];
        for (u32 c = 0; c < t.axis_len[a]; ++c) {
            t.axes[a][c] = 0;
            for (u32 i = 0; i < count[a]; ++i)
                t.axes[a][c] |= (c >> i & 1) << bits[a][i];
        }
    }

    const u32 size = 1u << element_log2, bw = t.axis_len[0], bh = t.axis_len[1];
    u32 run = 1;
    while (run * 2 <= bw && t.axes[0][run] == run * size)
        run *= 2;
    // All runs are contiguous and aligned to their length.
    bool valid = in(run * size, {4, 8, 16, 32});
    for (u32 x = 0; valid && x < bw; ++x)
        valid = t.axes[0][x - x % run] % (run * size) == 0 &&
                t.axes[0][x] == t.axes[0][x - x % run] + x % run * size;
    for (u32 a = 1; a < 3; ++a)
        for (u32 c = 0; valid && c < t.axis_len[a]; ++c)
            valid = t.axes[a][c] % (run * size) == 0;
    if (!valid)
        run = 1;
    t.run_elems = run;
    t.run_bytes = run * size;

    const auto strips = [&](u32 rows, u32 run_bytes) {
        const u32 bytes = rows * run_bytes;
        if (!valid || t.run_bytes != run_bytes || bh < rows)
            return false;
        for (u32 x = 0; x < bw; x += run)
            if (t.axes[0][x] % bytes != 0)
                return false;
        for (u32 y = 0; y < bh; ++y) {
            const u32 base = t.axes[1][y - y % rows];
            if (base % bytes != 0 || t.axes[1][y] != base + y % rows * run_bytes)
                return false;
        }
        return true;
    };
    t.strip = strips(4, 16)   ? Strip::ROWS_4X16
              : strips(2, 32) ? Strip::ROWS_2X32
              : strips(2, 16) ? Strip::ROWS_2X16
                              : Strip::SINGLE;
    const u32 chunk = t.strip == Strip::ROWS_2X16 ? 32 : 64;
    for (u32 c = 0; c < bw / run; ++c) {
        t.col_runs[c] = u16(t.axes[0][c * run] / t.run_bytes);
        t.col_strips[c] = u16(t.axes[0][c * run] / chunk);
    }
}

// 3 kinds, 5 element sizes, 3 block sizes (256 B, 4 KiB, 64 KiB).
struct Tables {
    Table at[3][5][3];

    Tables() {
        for (u32 kind = 0; kind < 3; ++kind)
            for (u32 e = 0; e < 5; ++e)
                for (u32 b = 0; b < 3; ++b)
                    build_table(at[kind][e][b], kind, e, 8 + 4 * b);
    }
};

const Table &table_of(u32 kind, u32 element_log2, u32 block_log2) {
    static const Tables tables;
    return tables.at[kind][element_log2][(block_log2 - 8) / 4];
}

constexpr u32 MAX_MIPS = LARP_MAX_MIPS;

// The most texels per side (or array slices): GFX10's image descriptors hold
// no more. It also keeps every size below within its integer.
constexpr u32 MAX_EXTENT = 1 << 14;

// 256-byte micro tile dimensions by log2 element size, 2D and 3D.
constexpr u32 BLOCK_256_2D[5][2] = {{16, 16}, {16, 8}, {8, 8}, {8, 4}, {4, 4}};
constexpr u32 BLOCK_256_3D[5][3] = {{8, 4, 8}, {4, 4, 8}, {4, 4, 4}, {4, 2, 4}, {2, 2, 4}};
constexpr u32 BLOCK_1K_3D[5][3] = {{16, 8, 8}, {8, 8, 8}, {8, 8, 4}, {8, 4, 4}, {4, 4, 4}};

bool describes_a_texture(const LarpDesc &d) {
    const auto extent = [](u32 v) { return v >= 1 && v <= MAX_EXTENT; };
    return extent(d.width) && extent(d.height) && extent(d.depth) && d.mips >= 1 &&
           d.mips <= MAX_MIPS && power_of_two(d.element_bytes) && d.element_bytes <= 16 &&
           (d.block == 1 || d.block == 4) && power_of_two(d.samples) && d.samples <= 8 &&
           (d.samples == 1 || (d.dimension == TEX_2D && d.mips == 1)) &&
           (d.dimension != TEX_1D || d.height == 1) &&
           (d.dimension != TEX_3D || in(d.swizzle, {0, 5, 9, 17, 21, 24, 25, 26, 27}));
}

// HwlComputeSurfaceInfoLinear: rows aligned to 256 bytes, mips packed
// smallest first; each depth slice of a 3D texture holds the chain.
void lay_out_linear(const LarpDesc &d, LarpLayout &l, LarpMip *mips) {
    const u32 align = 256 / d.element_bytes;
    const bool volume = d.dimension == TEX_3D;
    u64 offset = 0;
    for (u32 i = d.mips; i-- > 0;) {
        const u32 rows = padded_dim(d.height, i, d.block);
        const u32 pitch = round_up(padded_dim(d.width, i, d.block), align);
        mips[i] = {offset,
                   dim(d.width, i, d.block),
                   dim(d.height, i, d.block),
                   volume ? dim(d.depth, i, 1) : 1,
                   pitch,
                   rows,
                   volume ? d.depth : 1,
                   0, 0, 0, 0, 0, 0};
        offset += u64(pitch) * rows * d.element_bytes;
    }
    l = {d,      {align, 1, 1}, {log2_exact(align), 0, 0}, 0,   d.depth,
         d.mips, offset,        offset * d.depth,          256, nullptr};
}

void lay_out_tiled(const LarpDesc &d, u32 block_log2, LarpLayout &l, LarpMip *mips) {
    const u32 e = log2_exact(d.element_bytes);
    const u64 block_bytes = u64(1) << block_log2;
    const bool volume = d.dimension == TEX_3D;
    // 3D blocks of the S and D modes span several depth slices.
    const bool thick = volume && (standard(d.swizzle) || display(d.swizzle));
    u32 block[3];
    if (thick) {
        // ComputeThickBlockDimension
        const u32 amp = (block_log2 - 10) / 3, rest = (block_log2 - 10) % 3;
        block[0] = BLOCK_1K_3D[e][0] << amp;
        block[1] = BLOCK_1K_3D[e][1] << (amp + rest / 2);
        block[2] = BLOCK_1K_3D[e][2] << (amp + (rest != 0));
    } else {
        // ComputeThinBlockDimension
        const u32 samples_log2 = log2_exact(d.samples);
        const u32 elements_log2 = block_log2 - e - samples_log2;
        const bool wide = (samples_log2 & 1) == 0 || (block_log2 & 1) != 0;
        const u32 w = (elements_log2 + wide) / 2;
        block[0] = 1u << w;
        block[1] = 1u << (elements_log2 - w);
        block[2] = 1;
    }
    const u32 padded_depth = round_up(d.depth, block[2]);
    const u32 slices = padded_depth / block[2];
    // Each thick slab repeats the whole chain (oVolkra, VODKA #991,
    // larpcity/larp#4123). Thin layouts have one depth slice per slab.
    const u64 slab_bytes = u64(block[2]) * d.element_bytes * d.samples;
    // Padded mip depths of a 3D texture (a thin one stores each depth slice
    // as a slice, but its mips still span them).
    const auto mip_depth = [&](u32 i) { return volume ? padded_dim(d.depth, i, 1) : 1; };
    const auto start_mip = [&](u32 i) -> LarpMip & {
        mips[i] = {0, dim(d.width, i, d.block), dim(d.height, i, d.block),
                   volume ? dim(d.depth, i, 1) : 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        return mips[i];
    };
    const Table *table = nullptr;
    if (!is_xor(d.swizzle) && d.samples == 1)
        table = &table_of(thick ? 2 : display(d.swizzle), e, block_log2);

    u32 first_tail = d.mips;
    u64 slice_size = 0;
    if (d.mips == 1) {
        LarpMip &m = start_mip(0);
        m.pitch = round_up(m.width, block[0]);
        m.rows = round_up(m.height, block[1]);
        m.depth_pitch = volume ? padded_depth : 1;
        slice_size = u64(m.pitch) * m.rows * slab_bytes;
    } else {
        // GetMipTailDim: the largest mip the tail takes.
        u32 tail_max[3] = {block[0], block[1], block[2]};
        constexpr u32 HALVED[3] = {1, 0, 2};
        tail_max[thick ? HALVED[block_log2 % 3] : 0] >>= 1;
        // GetMaxNumMipsInTail; 256-byte blocks have no tail
        // (ComputeSurfaceInfoMicroTiled).
        const u32 effective = thick ? block_log2 - (block_log2 - 8) / 3 : block_log2;
        const u32 max_in_tail = effective == 8   ? 0
                                : effective < 12 ? 1 + (1u << (effective - 9))
                                                 : effective - 4;
        // dsMipmapHtileFix: 8- and 16-bit depth enter the tail as 32-bit.
        u32 enter[2] = {tail_max[0], tail_max[1]};
        if (z_order(d.swizzle) && e <= 1)
            for (u32 a = 0; a < 2; ++a)
                enter[a] /= BLOCK_256_2D[e][a] / BLOCK_256_2D[2][a];
        u64 sizes[MAX_MIPS];
        for (u32 i = 0; i < d.mips; ++i) {
            const u32 w = padded_dim(d.width, i, d.block), h = padded_dim(d.height, i, d.block);
            // IsInMipTail permits deep mips to span several slabs.
            if (w <= enter[0] && h <= enter[1] && d.mips - i <= max_in_tail) {
                first_tail = i;
                slice_size += block_bytes;
                break;
            }
            LarpMip &m = start_mip(i);
            m.pitch = round_up(w, block[0]);
            m.rows = round_up(h, block[1]);
            m.depth_pitch = volume ? round_up(mip_depth(i), block[2]) : 1;
            sizes[i] = u64(m.pitch) * m.rows * slab_bytes;
            slice_size += sizes[i];
        }
        // addrlib's macroBlockOffset counts one slab of each smaller mip
        // after the tail block, even when the mip spans many slabs.
        u64 offset = first_tail < d.mips ? block_bytes : 0;
        for (u32 i = first_tail; i-- > 0;) {
            mips[i].offset = offset;
            offset += sizes[i];
        }
        const u32 *micro = thick ? BLOCK_256_3D[e] : BLOCK_256_2D[e];
        u32 pitch = tail_max[0], rows = tail_max[1];
        for (u32 i = first_tail; i < d.mips; ++i) {
            const u32 order = max_in_tail - 1 - (i - first_tail);
            const u32 at = order > 6 ? 16u << order : order << 8;
            // Address bits 8 and up of the offset: odd ones x, even ones y.
            u32 x = 0, y = 0;
            for (u32 b = 0; b < 6; ++b) {
                x |= (at >> (9 + 2 * b) & 1) << b;
                y |= (at >> (8 + 2 * b) & 1) << b;
            }
            LarpMip &m = start_mip(i);
            m.pitch = pitch;
            m.rows = rows;
            m.depth_pitch = thick ? round_up(mip_depth(i), BLOCK_256_3D[e][2]) : mip_depth(i);
            m.has_tail = 1;
            m.tail_x = x * micro[0];
            m.tail_y = y * micro[1];
            if (!thick) {
                m.tail_offset = at;
            } else if (table) {
                m.tail_offset = table->axes[0][m.tail_x] | table->axes[1][m.tail_y];
            } else {
                for (u32 b = 0; b < 6; ++b)
                    m.tail_offset |= (y >> b & 1) << (8 + 3 * b) | (x >> b & 1) << (9 + 3 * b);
            }
            pitch = max_of(pitch >> 1, micro[0]);
            rows = max_of(rows >> 1, micro[1]);
        }
    }
    l = {d,
         {block[0], block[1], block[2]},
         {log2_exact(block[0]), log2_exact(block[1]), log2_exact(block[2])},
         thick,
         slices,
         first_tail,
         slice_size,
         slice_size * slices,
         block_bytes,
         table};
}

Status lay_out(const LarpDesc &d, LarpLayout &l, LarpMip *mips) {
    const int block_log2 = swizzle_block_log2(d.swizzle);
    if (block_log2 < 0 || !describes_a_texture(d))
        return INVALID;
    if (block_log2 == 0)
        lay_out_linear(d, l, mips);
    else
        lay_out_tiled(d, u32(block_log2), l, mips);
    return OK;
}

// Addressing.

struct View {
    const LarpLayout &l;
    const LarpMip &m;
    const Table *table;
    u32 block_bytes_log2;

    View(const LarpLayout &l, const LarpMip &m)
        : l(l), m(m), table(static_cast<const Table *>(l.table)),
          block_bytes_log2(log2_exact(u32(l.alignment))) {}

    bool linear() const { return l.desc.swizzle == LINEAR; }
    // Linear and the modes without pipe or bank XOR, single-sampled.
    bool addressable() const { return linear() || table; }

    // Where depth or array slice `z` starts, and the depth inside its block.
    u64 slice(u32 z, u32 &inner) const {
        inner = l.thick ? z & (l.block[2] - 1) : 0;
        return u64(l.thick ? z >> l.block_log2[2] : z) * l.slice_size + m.offset;
    }
    // The part of a tiled address that depends on the row and depth. In the
    // tail, the shifted position's pattern gives the mip's own offset.
    u64 row(u32 y, u32 z) const {
        y += m.tail_y;
        z += m.tail_z;
        const u64 blocks = u64(y >> l.block_log2[1]) * (m.pitch >> l.block_log2[0]);
        return (blocks << block_bytes_log2) +
               (table->axes[1][y & (l.block[1] - 1) & 255] | table->axes[2][z & 255]);
    }
    u64 column(u32 x) const {
        x += m.tail_x;
        return (u64(x >> l.block_log2[0]) << block_bytes_log2) +
               table->axes[0][x & (l.block[0] - 1) & 255];
    }
};

// Copies. DETILE says which way: out of tiled memory, or into it.

template <bool DETILE, size_t N> LARP_INLINE void move(u8 *tiled, u8 *linear) {
    std::memcpy(DETILE ? linear : tiled, DETILE ? tiled : linear, N);
}
template <bool DETILE> LARP_INLINE void move(u8 *tiled, u8 *linear, size_t n) {
    std::memcpy(DETILE ? linear : tiled, DETILE ? tiled : linear, n);
}

// Which instructions the copies may use.
enum class Wide : u8 { NO, AVX2, AVX512 };

std::atomic<Wide> widest_allowed{Wide::AVX512}; // less only in tests

Wide widest() {
#if LARP_X64
    const Wide here = cpu().avx512 ? Wide::AVX512 : cpu().avx2 ? Wide::AVX2 : Wide::NO;
    return min_of(here, widest_allowed.load(std::memory_order_relaxed));
#else
    return Wide::NO;
#endif
}

#if LARP_X64

// Several neighbouring chunks at once, so that each row gets (or gives) 32 or
// 64 bytes in one move. Swapping the chunks' rows for the rows' chunks is its
// own inverse: both directions share the shuffles. Each returns the first
// chunk not done.

template <bool DETILE, size_t ROWS, size_t RUN>
LARP_AVX512 LARP_INLINE size_t wide_avx512(const u16 *strips, u8 *line, u8 *row, size_t row_pitch,
                                           size_t cols) {
    size_t c = 0;
    if constexpr (ROWS == 4 && RUN == 16) {
        for (; c + 4 <= cols; c += 4) {
            u8 *tiled[4], *linear[4];
            for (size_t i = 0; i < 4; ++i) {
                tiled[i] = line + size_t(strips[c + i]) * 64;
                linear[i] = row + i * row_pitch + c * 16;
            }
            u8 **const from = DETILE ? tiled : linear, **const to = DETILE ? linear : tiled;
            const __m512i a = _mm512_loadu_si512(from[0]), b = _mm512_loadu_si512(from[1]);
            const __m512i d = _mm512_loadu_si512(from[2]), e = _mm512_loadu_si512(from[3]);
            const __m512i ab0 = _mm512_shuffle_i64x2(a, b, 0x44), ab1 = _mm512_shuffle_i64x2(a, b, 0xee);
            const __m512i de0 = _mm512_shuffle_i64x2(d, e, 0x44), de1 = _mm512_shuffle_i64x2(d, e, 0xee);
            _mm512_storeu_si512(to[0], _mm512_shuffle_i64x2(ab0, de0, 0x88));
            _mm512_storeu_si512(to[1], _mm512_shuffle_i64x2(ab0, de0, 0xdd));
            _mm512_storeu_si512(to[2], _mm512_shuffle_i64x2(ab1, de1, 0x88));
            _mm512_storeu_si512(to[3], _mm512_shuffle_i64x2(ab1, de1, 0xdd));
        }
    } else if constexpr (ROWS == 2 && RUN == 32) {
        for (; c + 2 <= cols; c += 2) {
            u8 *const tiled[2] = {line + size_t(strips[c]) * 64, line + size_t(strips[c + 1]) * 64};
            u8 *const linear[2] = {row + c * 32, row + row_pitch + c * 32};
            u8 *const *const from = DETILE ? tiled : linear, *const *const to = DETILE ? linear : tiled;
            const __m512i a = _mm512_loadu_si512(from[0]), b = _mm512_loadu_si512(from[1]);
            _mm512_storeu_si512(to[0], _mm512_shuffle_i64x2(a, b, 0x44));
            _mm512_storeu_si512(to[1], _mm512_shuffle_i64x2(a, b, 0xee));
        }
    }
    return c;
}

LARP_AVX2 LARP_INLINE __m256i load32(const u8 *p) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p));
}
LARP_AVX2 LARP_INLINE void store32(u8 *p, __m256i v) {
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(p), v);
}

// Runs of 32 bytes need no shuffles: the plain moves are as good.
template <bool DETILE, size_t ROWS, size_t RUN>
LARP_AVX2 LARP_INLINE size_t wide_avx2(size_t c, const u16 *strips, u8 *line, u8 *row,
                                       size_t row_pitch, size_t cols) {
    if constexpr (RUN == 16) {
        for (; c + 2 <= cols; c += 2) {
            u8 *const a = line + size_t(strips[c]) * (ROWS * 16);
            u8 *const b = line + size_t(strips[c + 1]) * (ROWS * 16);
            for (size_t r = 0; r < ROWS; r += 2) {
                u8 *const tiled[2] = {a + r * 16, b + r * 16};
                u8 *const linear[2] = {row + r * row_pitch + c * 16, row + (r + 1) * row_pitch + c * 16};
                u8 *const *const from = DETILE ? tiled : linear, *const *const to = DETILE ? linear : tiled;
                const __m256i x = load32(from[0]), y = load32(from[1]);
                store32(to[0], _mm256_permute2x128_si256(x, y, 0x20));
                store32(to[1], _mm256_permute2x128_si256(x, y, 0x31));
            }
        }
    }
    return c;
}

#endif // LARP_X64

// The part of a macro-tile that a mip covers. Mips in the tail start at an
// element of their own, (x0, y0), on a micro tile's corner.
struct Part {
    u8 *block, *linear;
    size_t row_pitch, z_off, x0, y0, width, height, size;
};

// Whole strips: ROWS rows at a time, each chunk of ROWS * RUN bytes read or
// written once. Returns the rows done.
struct Strips {
    const u16 *chunks; // where each X run's chunk is, in chunks
    size_t end;        // the rows in whole strips

    Strips(const Table &t, const Part &p, size_t rows)
        : chunks(t.col_strips + p.x0 / t.run_elems), end(p.height & ~(rows - 1)) {}
};
LARP_INLINE u8 *tiled_line(const Table &t, const Part &p, size_t y) {
    return p.block + (t.axes[1][p.y0 + y] | p.z_off);
}

// The chunks from c on, one at a time.
template <bool DETILE, size_t ROWS, size_t RUN>
LARP_INLINE void chunks_from(size_t c, const u16 *chunks, u8 *line, u8 *row, size_t row_pitch,
                             size_t cols) {
    for (; c < cols; ++c) {
        u8 *const chunk = line + size_t(chunks[c]) * (ROWS * RUN);
        u8 *const to = row + c * RUN;
        move<DETILE, RUN>(chunk, to);
        move<DETILE, RUN>(chunk + RUN, to + row_pitch);
        if constexpr (ROWS == 4) {
            move<DETILE, RUN>(chunk + 2 * RUN, to + 2 * row_pitch);
            move<DETILE, RUN>(chunk + 3 * RUN, to + 3 * row_pitch);
        }
    }
}

template <bool DETILE, size_t ROWS, size_t RUN>
size_t strips_plain(const Table &t, const Part &p, size_t cols) {
    const Strips s(t, p, ROWS);
    for (size_t y = 0; y < s.end; y += ROWS)
        chunks_from<DETILE, ROWS, RUN>(0, s.chunks, tiled_line(t, p, y), p.linear + y * p.row_pitch,
                                       p.row_pitch, cols);
    return s.end;
}
#if LARP_X64
// These loops are written out per instruction set, as compilers other than
// MSVC inline vector code only into functions marked for it.
template <bool DETILE, size_t ROWS, size_t RUN>
LARP_AVX2 size_t strips_avx2(const Table &t, const Part &p, size_t cols) {
    const Strips s(t, p, ROWS);
    for (size_t y = 0; y < s.end; y += ROWS) {
        u8 *const line = tiled_line(t, p, y), *const row = p.linear + y * p.row_pitch;
        const size_t c = wide_avx2<DETILE, ROWS, RUN>(0, s.chunks, line, row, p.row_pitch, cols);
        chunks_from<DETILE, ROWS, RUN>(c, s.chunks, line, row, p.row_pitch, cols);
    }
    return s.end;
}
template <bool DETILE, size_t ROWS, size_t RUN>
LARP_AVX512 size_t strips_avx512(const Table &t, const Part &p, size_t cols) {
    const Strips s(t, p, ROWS);
    for (size_t y = 0; y < s.end; y += ROWS) {
        u8 *const line = tiled_line(t, p, y), *const row = p.linear + y * p.row_pitch;
        size_t c = wide_avx512<DETILE, ROWS, RUN>(s.chunks, line, row, p.row_pitch, cols);
        c = wide_avx2<DETILE, ROWS, RUN>(c, s.chunks, line, row, p.row_pitch, cols);
        chunks_from<DETILE, ROWS, RUN>(c, s.chunks, line, row, p.row_pitch, cols);
    }
    return s.end;
}
#endif
template <bool DETILE, size_t ROWS, size_t RUN>
size_t copy_strips(Wide wide, const Table &t, const Part &p, size_t cols) {
#if LARP_X64
    if (wide == Wide::AVX512)
        return strips_avx512<DETILE, ROWS, RUN>(t, p, cols);
    if (wide == Wide::AVX2)
        return strips_avx2<DETILE, ROWS, RUN>(t, p, cols);
#endif
    (void)wide;
    return strips_plain<DETILE, ROWS, RUN>(t, p, cols);
}

template <bool DETILE, size_t RUN>
LARP_INLINE void copy_runs(const u16 *runs, u8 *line, u8 *row, size_t cols) {
    for (size_t c = 0; c < cols; ++c)
        move<DETILE, RUN>(line + size_t(runs[c]) * RUN, row + c * RUN);
}

template <bool DETILE> void copy_part(Wide wide, const Table &t, const Part &p) {
    const size_t cols = p.width / t.run_elems, whole = cols * t.run_elems;
    if (cols != 0) {
        size_t y = 0;
        // A thick block's depth offset can break a strip's alignment.
        if (t.strip == Strip::ROWS_4X16 && p.z_off % 64 == 0)
            y = copy_strips<DETILE, 4, 16>(wide, t, p, cols);
        else if (t.strip == Strip::ROWS_2X32 && p.z_off % 64 == 0)
            y = copy_strips<DETILE, 2, 32>(wide, t, p, cols);
        else if (t.strip == Strip::ROWS_2X16 && p.z_off % 32 == 0)
            y = copy_strips<DETILE, 2, 16>(wide, t, p, cols);
        // The bottom edge, or patterns without strips.
        const u16 *const runs = t.col_runs + p.x0 / t.run_elems;
        for (; y < p.height; ++y) {
            u8 *const line = p.block + (t.axes[1][p.y0 + y] | p.z_off);
            u8 *const row = p.linear + y * p.row_pitch;
            switch (t.run_bytes) {
            case 32: copy_runs<DETILE, 32>(runs, line, row, cols); break;
            case 16: copy_runs<DETILE, 16>(runs, line, row, cols); break;
            case 8: copy_runs<DETILE, 8>(runs, line, row, cols); break;
            case 4: copy_runs<DETILE, 4>(runs, line, row, cols); break;
            default:
                for (size_t x = 0; x < whole; ++x)
                    move<DETILE>(line + t.axes[0][p.x0 + x], row + x * p.size, p.size);
            }
        }
    }
    // The elements of a partial run at the right edge.
    if (whole < p.width)
        for (size_t y = 0; y < p.height; ++y)
            for (size_t x = whole; x < p.width; ++x)
                move<DETILE>(p.block + (t.axes[1][p.y0 + y] | p.z_off) + t.axes[0][p.x0 + x],
                             p.linear + y * p.row_pitch + x * p.size, p.size);
}

// Helper threads for large detiles, shared by the whole process.
constexpr u32 HELPERS = 3;
std::atomic<u32> helpers_busy{0};

u32 take_helpers(u32 want) {
    u32 now = helpers_busy.load(std::memory_order_relaxed);
    for (;;) {
        const u32 n = min_of(want, HELPERS - min_of(now, HELPERS));
        if (n == 0 || helpers_busy.compare_exchange_weak(now, now + n, std::memory_order_acq_rel,
                                                         std::memory_order_relaxed))
            return n;
    }
}

// One mip's copy, by rows of macro-tiles.
template <bool DETILE> struct Copy {
    const View &v;
    u8 *tiled, *linear;
    size_t row_pitch, depth_pitch, tile_rows;
    u32 first;
    Wide wide;

    void units(size_t from, size_t to) const {
        const LarpLayout &l = v.l;
        const LarpMip &m = v.m;
        const Table &t = *v.table;
        const size_t bw = l.block[0], bh = l.block[1], size = l.desc.element_bytes;
        const size_t blocks_per_row = m.pitch >> l.block_log2[0];
        for (size_t u = from; u < to; ++u) {
            const size_t z = u / tile_rows, by = u % tile_rows, y0 = by * bh;
            u32 inner;
            const u64 base = v.slice(first + u32(z), inner);
            u8 *block = tiled + base + ((by * blocks_per_row) << v.block_bytes_log2);
            u8 *to_row = linear + z * depth_pitch + y0 * row_pitch;
            const size_t height = min_of(size_t(m.height) - y0, bh);
            for (size_t x0 = 0; x0 < m.width; x0 += bw) {
                copy_part<DETILE>(wide, t,
                                  {block, to_row + x0 * size, row_pitch, t.axes[2][inner], 0, 0,
                                   min_of(size_t(m.width) - x0, bw), height, size});
                block += l.alignment;
            }
        }
    }
};

struct Band {
    const Copy<true> *copy;
    size_t from, to;
};

#ifdef _WIN32
struct Thread {
    HANDLE handle;

    static unsigned __stdcall main(void *p) {
        const Band &band = *static_cast<const Band *>(p);
        band.copy->units(band.from, band.to);
        return 0;
    }
    bool start(Band &band) {
        handle = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, main, &band, 0, nullptr));
        return handle != nullptr;
    }
    void join() {
        WaitForSingleObject(handle, INFINITE);
        CloseHandle(handle);
    }
};
u32 processors() {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors;
}
#else
struct Thread {
    std::thread thread;

    bool start(Band &band) {
        thread = std::thread([&band] { band.copy->units(band.from, band.to); });
        return true;
    }
    void join() { thread.join(); }
};
u32 processors() { return max_of(std::thread::hardware_concurrency(), 1u); }
#endif

// Detiles in bands of macro-tile rows, on up to three helpers and this
// thread (larpcity/larp#3635).
void run_bands(const Copy<true> &copy, size_t units, size_t total) {
    const size_t wanted =
        min_of(min_of(size_t(min_of(processors(), HELPERS + 1)), total / (2u << 20)), units);
    const u32 helpers = take_helpers(u32(wanted) - 1);
    const size_t each = (units + helpers) / (helpers + 1);
    Band bands[HELPERS];
    Thread threads[HELPERS];
    bool started[HELPERS] = {};
    size_t at = 0;
    u32 used = 0;
    for (; used < helpers && units - at > each; ++used, at += each) {
        bands[used] = {&copy, at, at + each};
        started[used] = threads[used].start(bands[used]);
    }
    copy.units(at, units);
    for (u32 i = 0; i < used; ++i) {
        if (started[i])
            threads[i].join();
        else
            copy.units(bands[i].from, bands[i].to);
    }
    if (helpers != 0)
        helpers_busy.fetch_sub(helpers, std::memory_order_acq_rel);
}

// a * b + c, or false past the integer's end.
bool extent(size_t a, size_t b, size_t c, size_t &out) {
    if (b != 0 && a > SIZE_MAX / b)
        return false;
    out = a * b;
    return c <= SIZE_MAX - out && (out += c, true);
}

// What a copy of one mip needs of its layout, or false for no texture. The
// shape comes from the description, not from the caller's copy of the
// numbers, which anyone can change. Laying out the other mips too would take
// longer than copying a small one.
bool shape(const LarpDesc &d, const LarpPiece &piece, LarpLayout &l, LarpMip &m) {
    const int block_log2 = swizzle_block_log2(d.swizzle);
    if (block_log2 < 0 || !describes_a_texture(d) || piece.mip >= d.mips)
        return false;
    const bool volume = d.dimension == TEX_3D;
    l.desc = d;
    l.thick = 0;
    l.slices = piece.slices;
    l.slice_size = piece.slice_size;
    l.table = nullptr;
    l.alignment = 256;
    m = {piece.offset, dim(d.width, piece.mip, d.block), dim(d.height, piece.mip, d.block),
         volume ? dim(d.depth, piece.mip, 1) : 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    if (block_log2 == 0) {
        l.block[0] = 256 / d.element_bytes;
        l.block[1] = l.block[2] = 1;
    } else {
        if (is_xor(d.swizzle) || d.samples != 1)
            return true; // not addressable, which the caller finds
        l.thick = volume; // the 3D modes left are S and D
        const Table &t = table_of(volume ? 2 : display(d.swizzle), log2_exact(d.element_bytes),
                                  u32(block_log2));
        for (u32 a = 0; a < 3; ++a)
            l.block[a] = t.axis_len[a];
        l.alignment = u64(1) << block_log2;
        l.table = &t;
        m.has_tail = piece.has_tail;
        m.tail_x = piece.tail_x;
        m.tail_y = piece.tail_y;
    }
    for (u32 a = 0; a < 3; ++a)
        l.block_log2[a] = log2_exact(l.block[a]);
    m.pitch = round_up(padded_dim(d.width, piece.mip, d.block), l.block[0]);
    return true;
}

template <bool DETILE>
Status walk(const LarpDesc &desc, const LarpPiece &piece, u8 *tiled, size_t tiled_len, u8 *linear,
            size_t linear_len, size_t row_pitch, size_t depth_pitch) {
    // Where the pieces lie is the caller's to say (a buffer may hold only some
    // of a texture's mips), so the reach of the copy is checked below.
    LarpLayout l;
    LarpMip m;
    if (!shape(desc, piece, l, m))
        return INVALID;
    const u32 slice = piece.slice;
    const View v(l, m);
    const bool volume = l.desc.dimension == TEX_3D;
    if ((volume && slice != 0) || slice >= l.slices)
        return INVALID;
    if (!v.addressable())
        return UNSUPPORTED;
    // A mip in the tail lies inside one block, on a micro tile's corner.
    if (m.has_tail && (m.tail_x > l.block[0] || m.width > l.block[0] - m.tail_x ||
                       m.tail_y > l.block[1] || m.height > l.block[1] - m.tail_y ||
                       m.tail_x % v.table->run_elems != 0 ||
                       (v.table->strip != Strip::SINGLE && m.tail_y % 4 != 0)))
        return INVALID;
    const size_t size = l.desc.element_bytes, bytes = m.width * size;
    size_t slice_len, need;
    if (!extent(m.height - 1, row_pitch, bytes, slice_len) || row_pitch < bytes ||
        (m.depth > 1 && depth_pitch < slice_len) ||
        !extent(m.depth - 1, depth_pitch, slice_len, need) || tiled_len < piece.held ||
        linear_len < need)
        return TOO_SMALL;

    // How far the mip reaches in its last slice: to the end of its last row,
    // or of the last block of its last row of blocks.
    const size_t tile_rows = div_ceil(m.height, l.block[1]);
    const u64 blocks = u64(tile_rows - 1) * (m.pitch >> l.block_log2[0]) +
                       div_ceil(m.width, l.block[0]);
    const u64 reach = v.linear()   ? u64(m.height - 1) * m.pitch * size + bytes
                      : m.has_tail ? l.alignment
                                   : blocks << v.block_bytes_log2;
    // Slices are few enough that sums of sizes within the buffer cannot wrap.
    const u64 last = l.thick ? (m.depth - 1) >> l.block_log2[2] : u64(slice) + m.depth - 1;
    if (reach > tiled_len || m.offset > tiled_len || (last != 0 && l.slice_size > tiled_len) ||
        last * l.slice_size + m.offset + reach > tiled_len)
        return TOO_SMALL;

    if (v.linear()) {
        for (u32 z = 0; z < m.depth; ++z)
            for (u32 y = 0; y < m.height; ++y)
                move<DETILE>(tiled + u64(slice + z) * l.slice_size + m.offset + u64(y) * m.pitch * size,
                             linear + z * depth_pitch + y * row_pitch, bytes);
        return OK;
    }
    const Wide wide = widest();
    if (m.has_tail) {
        for (u32 z = 0; z < m.depth; ++z) {
            u32 inner;
            const u64 base = v.slice(slice + z, inner);
            copy_part<DETILE>(wide, *v.table,
                              {tiled + base, linear + z * depth_pitch, row_pitch,
                               v.table->axes[2][inner], m.tail_x, m.tail_y, m.width, m.height, size});
        }
        return OK;
    }

    const size_t units = m.depth * tile_rows;
    const Copy<DETILE> copy{v, tiled, linear, row_pitch, depth_pitch, tile_rows, slice, wide};
    if constexpr (DETILE) {
        const size_t total = size_t(m.depth) * m.height * bytes;
        if (units >= 8 && total >= (16u << 20)) {
            run_bands(copy, units, total);
            return OK;
        }
    }
    copy.units(0, units);
    return OK;
}

// What a DXGI format stores per element. Stencil is a second plane: the GPU
// keeps depth and stencil apart. No 96-bit, 1-bit, packed 4:2:2 or video
// formats.
bool format_of(u32 f, LarpFormat &out) {
    const auto within = [f](u32 low, u32 high) { return f >= low && f <= high; };
    if (within(1, 4))
        out = {16, 1, 0};
    else if (within(9, 18))
        out = {8, 1, 0};
    else if (within(19, 22) || within(44, 47))
        out = {4, 1, 1};
    else if (within(23, 43) || f == 67 || within(87, 93) || within(116, 117))
        out = {4, 1, 0};
    else if (within(48, 59) || within(85, 86) || f == 115)
        out = {2, 1, 0};
    else if (within(118, 120))
        out = {2, 1, 1};
    else if (within(60, 65))
        out = {1, 1, 0};
    else if (within(70, 72) || within(79, 81))
        out = {8, 4, 0};
    else if (within(73, 78) || within(82, 84) || within(94, 99))
        out = {16, 4, 0};
    else
        return false;
    return true;
}

} // namespace

extern "C" {

void larp_layout_limit(uint32_t wide) {
    widest_allowed.store(Wide(min_of(wide, 2u)), std::memory_order_relaxed);
}

uint32_t larp_layout_new(const LarpDesc *desc, LarpLayout *out, LarpMip *mips) {
    return lay_out(*desc, *out, mips);
}

uint32_t larp_layout_offset(const LarpLayout *l, const LarpMip *m, uint32_t x, uint32_t y,
                            uint32_t z, uint64_t *out) {
    const View v(*l, *m);
    if (x >= m->width || y >= m->height || z >= (l->desc.dimension == TEX_3D ? m->depth : l->slices))
        return INVALID;
    if (!v.addressable())
        return UNSUPPORTED;
    u32 inner;
    const u64 base = v.slice(z, inner);
    *out = v.linear() ? base + (u64(y) * m->pitch + x) * l->desc.element_bytes
                      : base + v.row(y, inner) + v.column(x);
    return OK;
}

uint32_t larp_layout_detile(const LarpDesc *desc, const LarpPiece *piece,
                            const uint8_t *tiled, size_t tiled_len, uint8_t *linear,
                            size_t linear_len, size_t row_pitch, size_t depth_pitch) {
    return walk<true>(*desc, *piece, const_cast<u8 *>(tiled), tiled_len, linear, linear_len,
                      row_pitch, depth_pitch);
}

uint32_t larp_layout_tile(const LarpDesc *desc, const LarpPiece *piece, uint8_t *tiled,
                          size_t tiled_len, const uint8_t *linear, size_t linear_len,
                          size_t row_pitch, size_t depth_pitch) {
    return walk<false>(*desc, *piece, tiled, tiled_len, const_cast<u8 *>(linear), linear_len,
                       row_pitch, depth_pitch);
}

uint32_t larp_format(uint32_t dxgi, LarpFormat *out) { return format_of(dxgi, *out); }

uint32_t larp_texture_new(const LarpTextureDesc *desc, LarpPlane planes[2], uint32_t *count,
                          uint64_t *size, uint64_t *alignment) {
    LarpFormat f;
    if (!format_of(desc->format, f))
        return INVALID;
    u32 mips = desc->mips;
    if (mips == 0) { // the full chain of the largest side
        const u32 depth = desc->dimension == TEX_3D ? desc->depth_or_array : 1;
        mips = log2_floor(max_of(max_of(desc->width, desc->height), max_of(depth, 1u))) + 1;
    }
    LarpDesc d{desc->dimension, desc->width, desc->height, desc->depth_or_array, mips, f.bytes,
               f.block, max_of(desc->samples, 1u), desc->swizzle};
    if (const Status s = lay_out(d, planes[0].layout, planes[0].mips))
        return s;
    planes[0].offset = 0;
    *size = planes[0].layout.size;
    *alignment = planes[0].layout.alignment;
    *count = 1;
    if (f.stencil) {
        d.element_bytes = 1;
        if (const Status s = lay_out(d, planes[1].layout, planes[1].mips))
            return s;
        const u64 align = planes[1].layout.alignment;
        planes[1].offset = (*size + align - 1) / align * align;
        *size = planes[1].offset + planes[1].layout.size;
        *alignment = max_of(*alignment, align);
        *count = 2;
    }
    return OK;
}

} // extern "C"
