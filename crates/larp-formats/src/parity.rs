//! Holds the C++ code and the Rust it was ported from together: the same
//! results, errors and bytes for the same inputs, good and bad.

use std::fmt::Debug;
use std::hint::black_box;
use std::time::Instant;

use crate::reference as old;
use crate::{abc, gfx, texture, xma};

struct Rng(u64);

impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }

    fn below(&mut self, n: usize) -> usize {
        (self.next() >> 16) as usize % n
    }

    fn pick<T: Copy>(&mut self, of: &[T]) -> T {
        of[self.below(of.len())]
    }

    fn bytes(&mut self, n: usize) -> Vec<u8> {
        (0..n).map(|_| (self.next() >> 24) as u8).collect()
    }
}

#[track_caller]
fn alike(new: &impl Debug, old: &impl Debug, what: &dyn Debug) {
    let (new, old) = (format!("{new:?}"), format!("{old:?}"));
    assert!(new == old, "{what:?}\n new: {new:.2000}\n old: {old:.2000}");
}

// Texture layouts.

const SWIZZLES: [u32; 20] = [
    0, 1, 2, 5, 6, 9, 10, 17, 18, 21, 22, 23, 24, 25, 26, 27, 3, 4, 28, 99,
];

fn descs(d: [u32; 9]) -> (texture::Desc, old::texture::Desc) {
    let [
        dimension,
        width,
        height,
        depth,
        mips,
        element_bytes,
        block,
        samples,
        swizzle,
    ] = d;
    macro_rules! make {
        ($m:path) => {{
            use $m as m;
            m::Desc {
                dimension: [
                    m::Dimension::Tex1d,
                    m::Dimension::Tex2d,
                    m::Dimension::Tex3d,
                ][dimension as usize],
                width,
                height,
                depth,
                mips,
                element_bytes,
                block,
                samples,
                swizzle: m::Swizzle(swizzle),
            }
        }};
    }
    (make!(crate::texture), make!(crate::reference::texture))
}

#[track_caller]
fn same_layout(new: &texture::Layout, old: &old::texture::Layout) {
    macro_rules! numbers {
        ($l:expr) => {
            (
                (
                    $l.desc,
                    $l.block,
                    $l.thick,
                    $l.slices,
                    $l.slice_size,
                    $l.size,
                ),
                ($l.alignment, $l.first_tail_mip, &$l.mips, $l.addressable()),
                (0..$l.desc.mips + 2)
                    .map(|m| ($l.bytes_from(m), $l.subresource_depth(m)))
                    .collect::<Vec<_>>(),
            )
        };
    }
    alike(&numbers!(new), &numbers!(old), &new.desc);
}

/// Both layouts of `d`, compared; `None` when both refuse it.
fn layouts(d: [u32; 9]) -> Option<(texture::Layout, old::texture::Layout)> {
    let (new, old) = descs(d);
    match (texture::Layout::new(&new), old::texture::Layout::new(&old)) {
        (Ok(new), Ok(old)) => {
            same_layout(&new, &old);
            Some((new, old))
        }
        (new, old) => {
            alike(&new.map(|_| ()), &old.map(|_| ()), &d);
            None
        }
    }
}

#[test]
fn layouts_are_the_same() {
    let mut rng = Rng(0x1234_5678_9abc);
    let sizes = [
        1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 31, 33, 64, 100, 128, 255, 256, 257, 500,
    ];
    let mut made = 0;
    // Every swizzle, element, block and dimension, at random sizes.
    for round in 0..60 {
        for swizzle in SWIZZLES {
            for element in [1, 2, 4, 8, 16] {
                for block in [1, 4] {
                    for dimension in 0..3 {
                        let mut side = || match rng.below(4) {
                            0 => 1 + rng.below(16384) as u32,
                            _ => rng.pick(&sizes),
                        };
                        let height = if dimension == 0 { 1 } else { side() };
                        let (width, depth) = (side(), side());
                        let samples = if round % 4 == 3 {
                            rng.pick(&[1, 2, 4, 8])
                        } else {
                            1
                        };
                        let mips = if samples > 1 {
                            1
                        } else {
                            1 + rng.below(16) as u32
                        };
                        let d = [
                            dimension, width, height, depth, mips, element, block, samples, swizzle,
                        ];
                        made += usize::from(layouts(d).is_some());
                    }
                }
            }
        }
    }
    assert!(made > 20_000, "{made}");
    // Numbers no texture has.
    let odd = [0, 1, 2, 3, 4, 5, 8, 16, 17, 32, 16384, 16385, u32::MAX];
    for _ in 0..50_000 {
        let mut d = [1, 64, 64, 1, 1, 4, 1, 1, rng.pick(&SWIZZLES)];
        d[0] = rng.below(3) as u32;
        for _ in 0..1 + rng.below(3) {
            d[1 + rng.below(8)] = rng.pick(&odd);
        }
        layouts(d);
    }
}

#[test]
fn textures_and_formats_are_the_same() {
    for f in (0..300).chain([u32::MAX]) {
        alike(&texture::format(f), &old::texture::format(f), &f);
    }
    let mut rng = Rng(77);
    for i in 0..60_000 {
        let format = if i % 3 == 0 {
            rng.pick(&[19, 20, 45, 118])
        } else {
            rng.below(125) as u32
        };
        let dimension = rng.below(3);
        let mut side = || rng.pick(&[0, 1, 3, 4, 16, 63, 100, 256, 1000, 4096, 16384, 20000]);
        let (width, height, depth) = (side(), side(), side());
        let height = if dimension == 0 { 1 } else { height };
        let (mips, samples) = (rng.below(18) as u32, rng.pick(&[0, 1, 1, 1, 2, 4, 3]));
        let swizzle = rng.pick(&SWIZZLES);
        macro_rules! make {
            ($m:path) => {{
                use $m as m;
                m::Texture::new(&m::TextureDesc {
                    dimension: [
                        m::Dimension::Tex1d,
                        m::Dimension::Tex2d,
                        m::Dimension::Tex3d,
                    ][dimension],
                    width,
                    height,
                    depth_or_array: depth,
                    mips,
                    format,
                    samples,
                    swizzle: m::Swizzle(swizzle),
                })
            }};
        }
        match (make!(crate::texture), make!(crate::reference::texture)) {
            (Ok(new), Ok(old)) => {
                alike(
                    &(new.size, new.alignment),
                    &(old.size, old.alignment),
                    &format,
                );
                assert_eq!(new.planes.len(), old.planes.len());
                for (n, o) in new.planes.iter().zip(&old.planes) {
                    alike(&(n.offset, n.stencil), &(o.offset, o.stencil), &format);
                    same_layout(&n.layout, &o.layout);
                }
            }
            (new, old) => alike(&new.map(|_| ()), &old.map(|_| ()), &format),
        }
    }
}

#[test]
fn offsets_are_the_same() {
    let mut rng = Rng(0xfeed_beef);
    for _ in 0..20_000 {
        let dimension = 1 + rng.below(2) as u32;
        let [w, h, z] = [0; 3].map(|_| 1 + rng.below(300) as u32);
        let element = 1 << rng.below(5);
        let mips = 1 + rng.below(9) as u32;
        let d = [dimension, w, h, z, mips, element, 1, 1, rng.pick(&SWIZZLES)];
        let Some((new, old)) = layouts(d) else {
            continue;
        };
        for _ in 0..40 {
            let mip = rng.below(mips as usize + 1) as u32;
            let [x, y, z] = [w >> mip, h >> mip, z].map(|n| rng.below(n as usize + 2) as u32);
            alike(
                &new.offset(mip, x, y, z),
                &old.offset(mip, x, y, z),
                &(d, mip, x, y, z),
            );
        }
    }
}

/// Both copies of one subresource with the same buffers, whole or cut.
fn same_copies(rng: &mut Rng, d: [u32; 9], bad: bool) {
    let Some((new, old)) = layouts(d) else { return };
    let mip = rng.below(d[4] as usize + usize::from(bad)) as u32;
    let slices = if d[0] == 2 { 1 } else { new.slices };
    let slice = rng.below(slices as usize + usize::from(bad)) as u32;
    let m = new.mips.get(mip as usize).copied().unwrap_or(new.mips[0]);
    let tight = (m.width * d[5]) as usize;
    let row_pitch =
        tight + rng.pick(&[0, 0, 1, 13, 64, 256]) - usize::from(bad && rng.below(8) == 0);
    let depth_pitch = (row_pitch * m.height as usize + rng.pick(&[0, 0, 7, 512]))
        - if bad && rng.below(6) == 0 {
            row_pitch + 1
        } else {
            0
        }
        .min(row_pitch * m.height as usize);
    let need = depth_pitch * (m.depth as usize - 1) + row_pitch * (m.height as usize - 1) + tight;
    let cut = |rng: &mut Rng| if bad { rng.pick(&[0, 0, 0, 1, 300]) } else { 0 };
    let tiled_len = (new.bytes_from(mip) as usize).saturating_sub(cut(rng));
    let linear_len = need.saturating_sub(cut(rng));
    let what = (d, mip, slice, row_pitch, depth_pitch, tiled_len, linear_len);

    let tiled = rng.bytes(tiled_len);
    let (mut a, mut b) = (vec![0x5a; linear_len], vec![0x5a; linear_len]);
    alike(
        &new.detile(&tiled, mip, slice, &mut a, row_pitch, depth_pitch),
        &old.detile(&tiled, mip, slice, &mut b, row_pitch, depth_pitch),
        &what,
    );
    assert!(a == b, "detile {what:?}");

    let linear = rng.bytes(linear_len);
    let (mut a, mut b) = (vec![0xa5; tiled_len], vec![0xa5; tiled_len]);
    alike(
        &new.tile(&mut a, mip, slice, &linear, row_pitch, depth_pitch),
        &old.tile(&mut b, mip, slice, &linear, row_pitch, depth_pitch),
        &what,
    );
    assert!(a == b, "tile {what:?}");
}

#[test]
fn copies_are_the_same() {
    // Every way to copy, as far as this CPU has them. Tests that run
    // meanwhile may use any: the bytes are the same.
    for wide in 0..3 {
        // SAFETY: only sets a number.
        unsafe { crate::ffi::larp_layout_limit(wide) };
        many_copies_are_the_same(0xabcd_ef01 + u64::from(wide));
    }
}

fn many_copies_are_the_same(seed: u64) {
    let mut rng = Rng(seed);
    for round in 0..14 {
        for swizzle in &SWIZZLES[..16] {
            for element in [1, 2, 4, 8, 16] {
                for dimension in 0..3 {
                    let most = if dimension == 2 { 70 } else { 400 };
                    let [w, h] = [0; 2].map(|_| 1 + rng.below(most) as u32);
                    let depth = 1 + rng.below(if dimension == 2 { 40 } else { 3 }) as u32;
                    let h = if dimension == 0 { 1 } else { h };
                    let mips = 1 + rng.below(9) as u32;
                    let block = rng.pick(&[1, 4]);
                    let d = [dimension, w, h, depth, mips, element, block, 1, *swizzle];
                    same_copies(&mut rng, d, round % 2 == 1);
                }
            }
        }
    }
}

#[test]
fn copies_on_several_threads_are_the_same() {
    let mut rng = Rng(5);
    // Large enough for helpers, alone and with callers that compete for them.
    for d in [
        [1, 4096, 2100, 1, 1, 4, 1, 1, 9],
        [2, 300, 300, 60, 1, 4, 1, 1, 9],
        [2, 300, 300, 60, 1, 4, 1, 1, 24],
    ] {
        same_copies(&mut rng, d, false);
    }
    std::thread::scope(|s| {
        for t in 0..6 {
            let d = [1, 4096, 1030 + t, 1, 1, 4, 1, 1, 10];
            s.spawn(move || same_copies(&mut Rng(9 + u64::from(t)), d, false));
        }
    });
}

#[test]
fn a_changed_layout_cannot_make_a_copy_leave_its_buffers() {
    let (d, _) = descs([1, 64, 64, 1, 1, 4, 1, 1, 9]);
    let mut layout = texture::Layout::new(&d).unwrap();
    layout.mips[0].width = 1 << 20;
    layout.mips[0].offset = 1 << 40;
    layout.block = [1 << 20; 3];
    layout.size = 0;
    let _ = layout.offset(0, 70_000, 63, 0);
    let mut linear = vec![0; 64 * 64 * 4];
    let tiled = vec![1; 16];
    assert_eq!(
        layout.detile(&tiled, 0, 0, &mut linear, 256, 0),
        Err(texture::Error::TooSmall)
    );
    layout.desc.width = 16384;
    let tiled = vec![1; 65536];
    assert!(layout.detile(&tiled, 0, 0, &mut linear, 256, 0).is_err());
}

/// Callers detile a buffer that holds one slice's mips, or one mip, with a
/// layout whose offsets they moved.
#[test]
fn copies_of_moved_mips_are_the_same() {
    let mut rng = Rng(0x7e10_ca7e);
    let mut done = 0;
    for _ in 0..4000 {
        let [w, h] = [0; 2].map(|_| 1 + rng.below(300) as u32);
        let (slices, mips) = (1 + rng.below(4) as u32, 1 + rng.below(9) as u32);
        let element = 1 << rng.below(5);
        let swizzle = rng.pick(&[0, 1, 2, 5, 6, 9, 10]);
        let d = [
            1,
            w,
            h,
            slices,
            mips,
            element,
            rng.pick(&[1, 4]),
            1,
            swizzle,
        ];
        let (mut new, mut old) = layouts(d).unwrap();
        let (mip, slice) = (rng.below(mips as usize), rng.below(slices as usize) as u64);
        let m = new.mips[mip];
        let extent = match m.tail {
            Some(_) => new.alignment,
            None => u64::from(m.pitch) * u64::from(m.rows) * u64::from(element),
        };
        let whole = rng.bytes(new.size as usize);
        let start = slice * new.slice_size + m.offset;
        let before = rng.below(3) as u64 * 256;
        let mut piece = vec![0; before as usize];
        piece.extend(&whole[start as usize..][..extent as usize]);
        macro_rules! relocate {
            ($l:expr) => {
                $l.slices = 1;
                $l.slice_size = piece.len() as u64;
                $l.size = piece.len() as u64;
                $l.mips.iter_mut().for_each(|m| m.offset = 0);
                $l.mips[mip].offset = before;
            };
        }
        let (row, mip) = ((m.width * element) as usize, mip as u32);
        let len = row * m.height as usize;
        let (mut full, mut a, mut b) = (vec![0; len], vec![0; len], vec![0; len]);
        new.detile(&whole, mip, slice as u32, &mut full, row, len)
            .unwrap();
        relocate!(new);
        relocate!(old);
        new.detile(&piece, mip, 0, &mut a, row, len).unwrap();
        old.detile(&piece, mip, 0, &mut b, row, len).unwrap();
        assert!(a == b && a == full, "{d:?} {mip} {slice}");
        let (mut a, mut b) = (piece.clone(), piece.clone());
        let linear = rng.bytes(len);
        new.tile(&mut a, mip, 0, &linear, row, len).unwrap();
        old.tile(&mut b, mip, 0, &linear, row, len).unwrap();
        assert!(a == b, "{d:?} {mip} {slice}");
        done += 1;
    }
    assert_eq!(done, 4000);
}

/// Any numbers in a layout's public fields give a copy or an error; run it
/// under a checked allocator to see that no byte outside is touched.
#[test]
fn a_layout_of_nonsense_never_leaves_the_buffers() {
    let mut rng = Rng(0xbad_1dea);
    let odd = [
        0,
        1,
        255,
        256,
        65535,
        65536,
        1 << 31,
        1 << 40,
        u64::MAX - 255,
        u64::MAX,
    ];
    for _ in 0..30_000 {
        let d = [
            1 + rng.below(2) as u32,
            100,
            70,
            20,
            1 + rng.below(8) as u32,
            4,
            1,
            1,
            rng.pick(&[0, 5, 9]),
        ];
        let mut layout = texture::Layout::new(&descs(d).0).unwrap();
        let mip = rng.below(layout.mips.len());
        for _ in 0..1 + rng.below(3) {
            let value = rng.pick(&odd);
            match rng.below(8) {
                0 => layout.slices = value as u32,
                1 => layout.slice_size = value,
                2 => layout.size = value,
                3 => layout.mips[mip].offset = value,
                4 => layout.mips[mip].width = value as u32,
                5 => layout.block = [value as u32; 3],
                6 => layout.alignment = value,
                _ => layout.desc.width = value as u32,
            }
        }
        let tiled = vec![1; rng.pick(&[0, 256, 65536, 70_000, 400_000])];
        let mut linear = vec![0; 100 * 70 * 4 * 20 + 1];
        let last = linear.len() - 1;
        linear[last] = 9;
        let slice = rng.pick(&[0, 0, 1, 19, u32::MAX]);
        let _ = layout.detile(&tiled, mip as u32, slice, &mut linear[..last], 400, 28_000);
        assert_eq!(linear[last], 9);
        let _ = layout.offset(mip as u32, 3, 5, slice);
    }
}

// XMA2.

#[derive(Default)]
struct BitWriter {
    data: Vec<u8>,
    bits: usize,
}

impl BitWriter {
    fn put(&mut self, value: u32, count: u32) {
        for shift in (0..count).rev() {
            if self.bits % 8 == 0 {
                self.data.push(0);
            }
            *self.data.last_mut().unwrap() |= ((value >> shift & 1) as u8) << (7 - self.bits % 8);
            self.bits += 1;
        }
    }
}

/// A frame with headers that lead somewhere, its coefficients random bits.
fn random_frame(rng: &mut Rng, channels: usize) -> (Vec<u8>, usize) {
    let bits = 60 + rng.below(6000);
    let mut w = BitWriter::default();
    w.put(bits as u32, 15);
    w.put(1, 1); // one tiling for all channels
    let sizes: &[u32] = rng.pick(&[&[0], &[2, 2], &[3, 3, 3], &[2, 3, 3], &[3, 3, 2]]);
    let mut left = 512;
    for &s in sizes {
        // (not maximal, shift); the last 128 samples take no bits.
        if left != 128 {
            w.put(s, if s == 0 { 1 } else { 2 });
        }
        left -= [512, 0, 256, 128][s as usize];
    }
    if channels == 2 {
        w.put(0, 1);
    }
    w.put(0, 9); // gain, no trim
    w.put(0, 2); // no fill bits, reserved
    if channels == 2 {
        w.put(rng.below(2) as u32, 2); // transform or none
        w.put(1, 1); // all bands
    }
    w.put(3, channels as u32); // coefficients follow
    let vectors = rng.below(2) as u32;
    w.put(vectors, 1);
    while w.bits < bits {
        // Runs of zeros reach the long codes.
        let word = rng.next() as u32
            & if rng.below(4) == 0 {
                rng.next() as u32
            } else {
                u32::MAX
            };
        w.put(word & 0xffff, 16);
    }
    (w.data, bits)
}

#[test]
fn frames_decode_the_same() {
    let mut rng = Rng(0x600d_cafe);
    let (mut good, mut heard) = (0, 0);
    let mut faults = std::collections::BTreeSet::new();
    for stream in 0..600 {
        let channels = 1 + stream % 2;
        let rate = rng.pick(&[8000, 24000, 32000, 44100, 48000]);
        let mut old = old::xma::Decoder::new(channels, rate);
        // Scalar and vector code.
        let mut new = [false, true].map(|simd| xma::Decoder::on(channels, rate, simd));
        for _ in 0..40 {
            let (mut data, mut bits) = random_frame(&mut rng, channels);
            match rng.below(12) {
                0 => data.truncate(rng.below(data.len())),
                1 => bits = rng.below(bits),
                2 => data = rng.bytes(200),
                3 => {
                    let at = rng.below(data.len().min(12));
                    data[at] ^= 1 << rng.below(8);
                }
                _ => {}
            }
            let mut expected = vec![7];
            let result = old.decode(&data, bits, &mut expected).map_err(|e| e.0);
            for new in &mut new {
                let mut actual = vec![7];
                let got = new.decode(&data, bits, &mut actual).map_err(|e| e.0);
                assert_eq!(got, result);
                assert!(actual == expected, "stream {stream} {result:?}");
            }
            match result {
                Ok(()) => good += 1,
                Err(e) => _ = faults.insert(e),
            }
            heard += usize::from(expected[1..].iter().any(|&s| s != 0));
            match rng.below(60) {
                0 => {
                    old.reset();
                    new.iter_mut().for_each(xma::Decoder::reset);
                }
                1 => {
                    let (mut a, mut b) = (Vec::new(), Vec::new());
                    old.clone().flush(&mut a);
                    new[1].clone().flush(&mut b);
                    assert_eq!(a, b);
                }
                2 => new[0] = new[0].clone(),
                _ => {}
            }
        }
        let mut expected = Vec::new();
        old.flush(&mut expected);
        for new in &mut new {
            let mut actual = Vec::new();
            new.flush(&mut actual);
            assert_eq!(actual, expected);
        }
    }
    println!("{good} good, {heard} heard, faults {faults:?}");
    assert!(
        good > 1000 && heard > 1000 && faults.len() >= 8,
        "{good} {heard} {faults:?}"
    );
}

/// Packets with plausible headers, half of them frames laid end to end.
fn random_packets(rng: &mut Rng) -> Vec<u8> {
    let count = 1 + rng.below(6);
    let mut data = rng.bytes(count * 2048);
    for p in data.chunks_mut(2048) {
        let first = rng.below(200) as u32;
        let frames = rng.below(8) as u32;
        let skip = rng.pick(&[0, 0, 0, 1, 2]);
        p[..4].copy_from_slice(&(frames << 26 | first << 11 | skip).to_be_bytes());
        let mut at = 32 + first as usize;
        while at + 15 < 16384 {
            let bits = 16 + rng.below(9000);
            for i in 0..15 {
                let (byte, mask) = ((at + i) / 8, 0x80 >> ((at + i) % 8));
                p[byte] &= !mask;
                if bits >> (14 - i) & 1 != 0 {
                    p[byte] |= mask;
                }
            }
            at += bits;
        }
    }
    let cut = if rng.below(3) == 0 {
        rng.below(data.len())
    } else {
        0
    };
    data.truncate(data.len() - cut);
    data
}

#[test]
fn frames_are_found_the_same() {
    let mut rng = Rng(0x0dd_ba11);
    let (mut read, mut followed) = (0, 0);
    for _ in 0..4000 {
        let data = random_packets(&mut rng);
        for index in [0, 1, 5, usize::MAX, usize::MAX / 2048] {
            alike(
                &xma::packet(&data, index),
                &old::xma::packet(&data, index),
                &index,
            );
        }
        let (mut a, mut b) = (Vec::new(), Vec::new());
        let (mut ca, mut cb) = (Default::default(), Default::default());
        let mut at = xma::packet(&data, 0).map_or(32, |p| 32 + p.first_frame_bit as usize);
        for _ in 0..30 {
            let new = xma::read_frame_into(&data, at, &mut a);
            alike(&new, &old::xma::read_frame_into(&data, at, &mut b), &at);
            // Without a frame, the Rust left the bytes it got; the C++ leaves none.
            assert!(if new.is_some() { a == b } else { a.is_empty() });
            let with = xma::read_frame_into_with_cursor(&data, at, &mut a, &mut ca);
            alike(
                &with,
                &old::xma::read_frame_into_with_cursor(&data, at, &mut b, &mut cb),
                &at,
            );
            assert!(if with.is_some() { a == b } else { a.is_empty() });
            read += usize::from(new.is_some());
            at = match new.and_then(|f| f.next) {
                Some(next) if rng.below(10) != 0 => {
                    followed += 1;
                    next
                }
                // Anywhere, also in headers and past the end.
                _ => rng.below(data.len() * 8 + 100),
            };
        }
    }
    println!("{read} read, {followed} followed");
    assert!(read > 20_000 && followed > 10_000, "{read} {followed}");
}

// Bytecode.

#[test]
fn bytecode_is_the_same() {
    let mut rng = Rng(0xabc);
    let names = [
        "",
        "a",
        "Icon",
        "flash.display",
        "a.b.C",
        ".x",
        "x.",
        "mx.core.SpriteAsset",
    ];
    for value in (0..32)
        .flat_map(|b| [1u32 << b, (1 << b) - 1])
        .chain([u32::MAX])
    {
        let (mut a, mut b) = (vec![1], vec![1]);
        abc::put_u30(&mut a, value);
        old::abc::put_u30(&mut b, value);
        assert_eq!(a, b);
    }
    for _ in 0..3000 {
        let seed = rng.next();
        macro_rules! build {
            ($m:path) => {{
                use $m as m;
                let rng = &mut Rng(seed);
                let mut abc = m::Abc::new();
                let mut found = Vec::new();
                for _ in 0..rng.below(12) {
                    let (a, b) = (rng.pick(&names).as_bytes(), rng.pick(&names).as_bytes());
                    match rng.below(5) {
                        0 => found.push(Some(abc.string(a))),
                        1 => found.push(Some(abc.qname(a, b))),
                        2 => found.push(abc.class_name(a)),
                        3 => found.push(abc.sprite_asset(a)),
                        _ => {
                            let mut body = || {
                                let mut code = m::Code::new().getlocal(rng.below(9) as u8);
                                for _ in 0..rng.below(40) {
                                    code = code.callproperty(rng.next() as u32, 2).not();
                                }
                                m::Body {
                                    parameters: rng.below(3) as u32,
                                    max_stack: rng.below(300) as u32,
                                    locals: rng.below(4) as u32,
                                    code,
                                }
                            };
                            let constructor = body();
                            let methods = vec![(3, body()), (1 << 20, body())];
                            let name = rng.below(9) as u32;
                            let ancestry = [1, 200, 3];
                            let ancestry = &ancestry[..rng.below(4)];
                            let slots = &[5, 6][..rng.below(3)];
                            let methods = methods.into_iter().take(rng.below(3)).collect();
                            let made = abc.class(name, ancestry, constructor, slots, methods);
                            found.push(made.map(|()| 0));
                        }
                    }
                }
                (found, abc.do_abc())
            }};
        }
        assert_eq!(build!(crate::abc), build!(crate::reference::abc));
    }
}

// Movies.

fn put_tag(out: &mut Vec<u8>, rng: &mut Rng, code: u16, body: &[u8]) {
    if body.len() >= 63 || rng.below(4) == 0 {
        out.extend((code << 6 | 63).to_le_bytes());
        out.extend((body.len() as u32).to_le_bytes());
    } else {
        out.extend((code << 6 | body.len() as u16).to_le_bytes());
    }
    out.extend(body);
}

/// A tag body with a character id where the tags have one.
fn random_tag(rng: &mut Rng, out: &mut Vec<u8>, inside: bool) {
    let id = 1 + rng.below(6) as u16;
    let code = rng.pick(if inside {
        &[1, 1, 4, 5, 26, 26, 26, 28, 43]
    } else {
        &[
            1, 4, 7, 26, 26, 28, 32, 32, 32, 32, 34, 39, 39, 56, 57, 71, 76, 82, 5, 9, 2,
        ]
    });
    let mut body = Vec::new();
    match code {
        1 => {}
        39 => {
            body.extend(id.to_le_bytes());
            body.extend([1, 0]);
            for _ in 0..rng.below(5) {
                random_tag(rng, &mut body, true);
            }
            if rng.below(5) != 0 {
                put_tag(&mut body, rng, 0, &[]);
            }
        }
        26 => {
            body.push(rng.pick(&[0b10, 0b11, 0b110, 0b1, 0b101, 0b100_0010, 0]));
            body.extend([rng.below(3) as u8, 0]);
            body.extend(id.to_le_bytes());
            body.extend(rng.bytes(4));
        }
        56 | 57 | 71 | 76 => {
            if matches!(code, 57 | 71) {
                body.extend(b"other.gfx\0");
                if code == 71 {
                    body.extend([1, 0]);
                }
            }
            let count = rng.below(4) as u16;
            body.extend((count + u16::from(rng.below(8) == 0)).to_le_bytes());
            for i in 0..count {
                body.extend((id + i).to_le_bytes());
                body.extend(rng.pick(&[&b"a.B\0"[..], b"\0", b"Icon\0"]));
            }
        }
        32 if rng.below(3) != 0 => {
            let at = |rng: &mut Rng| old::gfx::Point {
                x: rng.below(4000) as i32 - 2000,
                y: rng.below(4000) as i32 - 2000,
            };
            let start = at(rng);
            let edges = vec![old::gfx::Edge::Line(at(rng)), old::gfx::Edge::Line(start)];
            let contour = old::gfx::Contour { start, edges };
            let shape = old::gfx::shape(id, [1, 2, 3, 4], &[contour]).unwrap();
            // Its bytes, by way of a movie that has the shape.
            let mut tags = Vec::new();
            put_tag(&mut tags, &mut Rng(4), 32, &id.to_le_bytes());
            let host = movie_of(&tags);
            let made = old::gfx::Movie::parse(&host)
                .unwrap()
                .replace_shapes(&[shape])
                .unwrap();
            let header = host.len() - tags.len();
            out.extend(&made[header..]);
            return;
        }
        _ => {
            body.extend(id.to_le_bytes());
            let more = rng.below(24);
            body.extend(rng.bytes(more));
        }
    }
    if rng.below(40) == 0 {
        body.truncate(rng.below(body.len() + 1));
    }
    put_tag(out, rng, code, &body);
}

fn movie_of(tags: &[u8]) -> Vec<u8> {
    let mut bytes = b"GFX\x0b\0\0\0\0".to_vec();
    bytes.extend([11 << 3, 0, 0, 0, 0, 0, 0, 0, 30, 1, 0]);
    bytes.extend(tags);
    let len = (bytes.len() as u32).to_le_bytes();
    bytes[4..8].copy_from_slice(&len);
    bytes
}

fn random_movie(rng: &mut Rng) -> Vec<u8> {
    let mut tags = Vec::new();
    for _ in 0..rng.below(10) {
        random_tag(rng, &mut tags, false);
    }
    if rng.below(4) != 0 {
        put_tag(&mut tags, rng, 0, &[]);
    }
    let mut movie = movie_of(&tags);
    if rng.below(4) == 0 {
        for _ in 0..1 + rng.below(3) {
            let at = 8 + rng.below(movie.len() - 8);
            movie[at] = rng.next() as u8;
        }
    }
    if rng.below(50) == 0 {
        movie.truncate(rng.below(movie.len()));
    }
    movie
}

macro_rules! shape_of {
    ($m:path, $seed:expr) => {{
        use $m as m;
        let rng = &mut Rng($seed);
        let far = rng.pick(&[3, 50, 5000, 5000, 5000, 70_000, 1 << 30]);
        let point = |rng: &mut Rng| {
            let mut at = || rng.below(2 * far) as i32 - far as i32;
            let (x, y) = (at(), at());
            m::Point { x, y }
        };
        let contours: Vec<m::Contour> = (0..rng.below(4))
            .map(|_| {
                let start = point(rng);
                let mut edges = Vec::new();
                for _ in 0..rng.below(6) {
                    let to = point(rng);
                    edges.push(match rng.below(4) {
                        0 => m::Edge::Curve {
                            control: point(rng),
                            to,
                        },
                        1 => m::Edge::Line(m::Point {
                            x: start.x,
                            y: to.y,
                        }),
                        _ => m::Edge::Line(to),
                    });
                }
                if rng.below(12) != 0 {
                    edges.push(m::Edge::Line(start));
                }
                m::Contour { start, edges }
            })
            .collect();
        let id = 1 + rng.below(6) as u16;
        m::shape(id, [9, 8, 7, rng.below(256) as u8], &contours)
    }};
}

#[test]
fn movies_are_read_and_written_the_same() {
    let mut rng = Rng(0x6f7);
    let (mut parsed, mut replaced, mut copied, mut shaped) = (0, 0, 0, 0);
    for _ in 0..60_000 {
        let (bytes, other) = (random_movie(&mut rng), random_movie(&mut rng));
        let header: [u8; 8] = bytes.first_chunk().copied().unwrap_or([0; 8]);
        assert_eq!(
            gfx::names_movie(&header, bytes.len()),
            old::gfx::names_movie(&header, bytes.len())
        );
        let (new, old) = (gfx::Movie::parse(&bytes), old::gfx::Movie::parse(&bytes));
        assert_eq!(new.is_some(), old.is_some(), "{bytes:?}");
        let (Some(new), Some(old)) = (new, old) else {
            continue;
        };
        parsed += 1;
        assert_eq!(new.shape_counts(), old.shape_counts());
        assert_eq!(new.defines_buttons(), old.defines_buttons());
        alike(&new.timeline(), &old.timeline(), &bytes);
        alike(&new.sprites(), &old.sprites(), &bytes);
        assert_eq!(new.classes(), old.classes());
        for id in 0..9 {
            alike(&new.shape_look(id), &old.shape_look(id), &(id, &bytes));
        }
        let seed = rng.next();
        let count = rng.below(3) as u64;
        let a: Vec<_> = (0..count)
            .filter_map(|i| shape_of!(crate::gfx, seed ^ i))
            .collect();
        let b: Vec<_> = (0..count)
            .filter_map(|i| shape_of!(crate::reference::gfx, seed ^ i))
            .collect();
        alike(&a, &b, &seed);
        let made = new.replace_shapes(&a);
        assert_eq!(made, old.replace_shapes(&b));
        replaced += usize::from(made.is_some() && !a.is_empty());

        let (n2, o2) = (gfx::Movie::parse(&other), old::gfx::Movie::parse(&other));
        let (Some(n2), Some(o2)) = (n2, o2) else {
            continue;
        };
        macro_rules! copies {
            ($m:path, $own:expr, $other:expr) => {{
                use $m as m;
                let rng = &mut Rng(seed);
                let mut copies = Vec::new();
                for i in 0..rng.below(3) {
                    let from = if rng.below(2) == 0 { $own } else { $other };
                    let ids: Vec<u16> = from
                        .sprites()
                        .unwrap_or_default()
                        .iter()
                        .map(|s| s.id)
                        .collect();
                    let sprite = if ids.is_empty() { 1 } else { rng.pick(&ids) };
                    let class = format!("icons.C{i}").into_bytes();
                    copies.push(m::SpriteCopy {
                        from,
                        sprite,
                        class,
                    });
                }
                let abc = rng.bytes(rng.0 as usize % 90);
                ($own.with_sprite_copies(&copies, &abc), copies.len())
            }};
        }
        let made = copies!(crate::gfx, &new, &n2);
        assert_eq!(made, copies!(crate::reference::gfx, &old, &o2), "{bytes:?}");
        copied += usize::from(made.0.is_some() && made.1 != 0);
    }
    for seed in 1..60_000 {
        let made = shape_of!(crate::gfx, seed * 0x9e37_79b9);
        alike(
            &made,
            &shape_of!(crate::reference::gfx, seed * 0x9e37_79b9),
            &seed,
        );
        shaped += usize::from(made.is_some());
    }
    println!("{parsed} parsed, {replaced} replaced, {copied} copied, {shaped} shaped");
    assert!(parsed > 20_000 && replaced > 500 && copied > 500 && shaped > 5000);
}

// Speed.

/// The median of nine warm rounds of each, taken in turn, in ns per call.
fn race(calls: usize, mut new: impl FnMut(), mut old: impl FnMut()) -> (f64, f64) {
    let time = |f: &mut dyn FnMut()| {
        let start = Instant::now();
        for _ in 0..calls {
            f();
        }
        start.elapsed().as_secs_f64() * 1e9 / calls as f64
    };
    time(&mut new);
    time(&mut old);
    let (mut a, mut b): (Vec<f64>, Vec<f64>) =
        (0..9).map(|_| (time(&mut new), time(&mut old))).unzip();
    a.sort_by(f64::total_cmp);
    b.sort_by(f64::total_cmp);
    (a[4], b[4])
}

fn report(what: &str, (new, old): (f64, f64)) {
    println!(
        "{what:<34} C++ {new:>12.0} ns  Rust {old:>12.0} ns  C++ takes {:.2}x",
        new / old
    );
}

#[test]
#[ignore = "benchmark"]
fn speed() {
    let mut rng = Rng(3);
    for (what, d, calls) in [
        ("4K BC7 64KB_S", [1, 4096, 4096, 1, 1, 16, 4, 1, 9], 8),
        ("4K BC1 64KB_S", [1, 4096, 4096, 1, 1, 8, 4, 1, 9], 16),
        (
            "4K RGBA8 64KB_S (threads)",
            [1, 4096, 4096, 1, 1, 4, 1, 1, 9],
            3,
        ),
        ("2K RGBA8 64KB_S", [1, 2048, 2048, 1, 1, 4, 1, 1, 9], 8),
        ("2K R16 64KB_S", [1, 2048, 2048, 1, 1, 2, 1, 1, 9], 16),
        ("2K R8 64KB_S", [1, 2048, 2048, 1, 1, 1, 1, 1, 9], 32),
        ("2K RGBA8 64KB_D", [1, 2048, 2048, 1, 1, 4, 1, 1, 10], 8),
        ("1K BC7 4KB_S", [1, 1024, 1024, 1, 1, 16, 4, 1, 5], 100),
        ("128^3 RGBA8 64KB_S", [2, 128, 128, 128, 1, 4, 1, 1, 9], 8),
        ("64 BC7 64KB_S", [1, 64, 64, 1, 1, 16, 4, 1, 9], 20_000),
        ("8 BC7 64KB_S", [1, 8, 8, 1, 1, 16, 4, 1, 9], 100_000),
    ] {
        let (new, old) = layouts(d).unwrap();
        let m = new.mips[0];
        let row = (m.width * d[5]) as usize;
        let row = row.next_multiple_of(256);
        let depth = row * m.height as usize;
        let mut tiled = rng.bytes(new.size as usize);
        let mut a = vec![0u8; depth * m.depth as usize];
        let mut b = a.clone();
        let times = race(
            calls,
            || {
                new.detile(black_box(&tiled), 0, 0, &mut a, row, depth)
                    .unwrap()
            },
            || {
                old.detile(black_box(&tiled), 0, 0, &mut b, row, depth)
                    .unwrap()
            },
        );
        report(&format!("detile {what}"), times);
        let mut other = tiled.clone();
        let times = race(
            calls,
            || {
                new.tile(&mut tiled, 0, 0, black_box(&a), row, depth)
                    .unwrap()
            },
            || {
                old.tile(&mut other, 0, 0, black_box(&b), row, depth)
                    .unwrap()
            },
        );
        report(&format!("tile   {what}"), times);
    }
    let (new, old) = descs([1, 4096, 4096, 1, 13, 16, 4, 1, 9]);
    let times = race(
        50_000,
        || _ = black_box(texture::Layout::new(black_box(&new))),
        || _ = black_box(old::texture::Layout::new(black_box(&old))),
    );
    report("Layout::new, 13 mips", times);

    for channels in [1, 2] {
        // Frames that decode without a fault, as a title's do.
        let mut frames = Vec::new();
        while frames.len() < 64 {
            let (data, bits) = random_frame(&mut rng, channels);
            let mut decoder = old::xma::Decoder::new(channels, 48000);
            if decoder.decode(&data, bits, &mut Vec::new()).is_ok() {
                frames.push((data, bits));
            }
        }
        let mut new = xma::Decoder::new(channels, 48000);
        let mut old = old::xma::Decoder::new(channels, 48000);
        let (mut a, mut b) = (Vec::new(), Vec::new());
        let (new, old) = race(
            60,
            || {
                a.clear();
                frames
                    .iter()
                    .for_each(|(d, n)| new.decode(black_box(d), *n, &mut a).unwrap());
            },
            || {
                b.clear();
                frames
                    .iter()
                    .for_each(|(d, n)| old.decode(black_box(d), *n, &mut b).unwrap());
            },
        );
        report(
            &format!("XMA frame, {channels} channels"),
            (new / 64.0, old / 64.0),
        );
    }
}
