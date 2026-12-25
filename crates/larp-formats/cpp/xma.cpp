// XMA2, the console's hardware audio codec. ../src/xma.rs describes the
// packets. The frame decoder follows FFmpeg's wmaprodec.c (LGPL-2.1-or-later,
// used under GPL-3.0-or-later) restricted to what XMA needs: at most two
// channels, subframes of 512 down to 128 samples, no LFE channel.
//
// Its output is the same bit for bit on every path: keep additions and
// multiplications apart (no fused ones), in the order written.
#include <cmath>
#include <new>

#include "common.hpp"
#include "xma_tables.hpp"

using namespace larp;
using namespace larp::xma;

namespace {

constexpr size_t PACKET_BYTES = 2048, PACKET_BITS = PACKET_BYTES * 8, HEADER_BITS = 32;
constexpr size_t FRAME_SAMPLES = 512; // per channel
constexpr size_t MIN_SUBFRAME = 128;
constexpr u32 LENGTH_BITS = 15;
constexpr size_t BLOCK_SIZES = 3, MAX_BANDS = 29, MAX_SUBFRAMES = 32;

u32 be32(const u8 *p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
u64 be64(const u8 *p) { return u64(be32(p)) << 32 | be32(p + 4); }

// Packets.

bool read_packet(const u8 *data, size_t len, size_t index, LarpXmaPacket &out) {
    if (index > SIZE_MAX / PACKET_BYTES)
        return false;
    const size_t start = index * PACKET_BYTES;
    if (start > len || len - start < 4)
        return false;
    const u32 h = be32(data + start);
    out = {h >> 26, h >> 11 & 0x7fff, h & 0xff};
    return true;
}

// Bit positions in a buffer of packets, skipping each packet's header and
// the packets of other streams.
struct PacketBits {
    const u8 *data;
    size_t len, pos;

    bool bit(u32 &out) {
        if (pos % PACKET_BITS == 0) {
            // Leaving a packet: jump over the other streams' packets.
            if (const size_t previous = pos / PACKET_BITS) {
                LarpXmaPacket p;
                if (!read_packet(data, len, previous - 1, p))
                    return false;
                pos = (previous + p.skip) * PACKET_BITS;
            }
            pos += HEADER_BITS;
        }
        if (pos / 8 >= len)
            return false;
        out = data[pos / 8] >> (7 - pos % 8) & 1;
        ++pos;
        return true;
    }

    // n is 1 to 24.
    bool bits(u32 n, u32 &out) {
        const size_t in_packet = pos % PACKET_BITS, at = pos / 8;
        if (in_packet > 0 && in_packet + n <= PACKET_BITS && at < len && len - at >= 4) {
            out = be32(data + at) << (pos & 7) >> (32 - n);
            pos += n;
            return true;
        }
        out = 0;
        for (u32 i = 0; i < n; ++i) {
            u32 b;
            if (!bit(b))
                return false;
            out = out << 1 | b;
        }
        return true;
    }
};

bool frame_length(u32 bits) { return bits > LENGTH_BITS && bits != 0x7fff; }

// Where the frame after the one at start..end begins: right after it, unless
// it was the last to begin in its packet and the rest is padding. `known`:
// the frame's number in its packet if nonnegative; becomes the next one's.
bool next_frame(const u8 *data, size_t len, size_t start, size_t end, int64_t &known,
                size_t &next) {
    const int64_t given = known;
    known = -1;
    const size_t index = start / PACKET_BITS;
    LarpXmaPacket header;
    if (!read_packet(data, len, index, header))
        return false;
    const size_t first_at = index * PACKET_BITS + HEADER_BITS + header.first_frame_bit;
    u32 number = u32(given);
    if (given < 0) {
        number = 0;
        const size_t packet_end = (index + 1) * PACKET_BITS;
        for (size_t at = first_at; at < start; ++number) {
            u32 bits;
            if (at + LENGTH_BITS <= packet_end && at / 8 < len && len - at / 8 >= 4) {
                bits = be32(data + at / 8) << (at & 7) >> (32 - LENGTH_BITS);
            } else {
                PacketBits cursor{data, len, at};
                if (!cursor.bits(LENGTH_BITS, bits))
                    return false;
            }
            if (!frame_length(bits))
                return false;
            at += bits;
        }
    }
    const bool last = number + 1 >= header.frames;
    const size_t end_packet = end / PACKET_BITS;
    bool jumped = end % PACKET_BITS == 0 || (last && end_packet == index);
    LarpXmaPacket p;
    if (end_packet != index && end % PACKET_BITS != 0) {
        if (!read_packet(data, len, end_packet, p))
            return false;
        jumped |= p.frames == 0;
    }
    if (jumped) {
        const size_t last_packet = (end - 1) / PACKET_BITS;
        if (!read_packet(data, len, last_packet, p))
            return false;
        size_t at = last_packet + 1 + p.skip;
        for (;;) {
            if (!read_packet(data, len, at, p))
                return false;
            if (p.frames != 0)
                break;
            at += 1 + p.skip;
        }
        end = at * PACKET_BITS + HEADER_BITS + p.first_frame_bit;
    } else if (end_packet == index && start >= first_at) {
        known = int64_t(number) + 1;
    }
    next = end;
    return end / 8 < len;
}

bool read_frame(const u8 *data, size_t len, size_t start, u8 *out, int64_t &known,
                LarpXmaFrame &frame) {
    PacketBits cursor{data, len, start};
    u32 bits;
    if (!cursor.bits(LENGTH_BITS, bits) || !frame_length(bits))
        return false;
    cursor.pos = start;
    for (size_t bytes = bits / 8; bytes != 0;) {
        // Leave header and stream skips and split bytes to the bit cursor.
        // Wide loads stay in the current payload, even in a cut packet.
        const size_t offset = cursor.pos % PACKET_BITS, at = cursor.pos / 8;
        const size_t available = min_of(PACKET_BYTES - offset / 8, at < len ? len - at : 0);
        const u32 shift = cursor.pos & 7;
        size_t n;
        if (offset != 0 && shift == 0 && available != 0) {
            n = min_of(bytes, available);
            std::memcpy(out, data + at, n);
            cursor.pos += n * 8;
        } else if (offset != 0 && bytes >= 8 && available >= 9) {
            n = 8;
            const u64 word = be64(data + at) << shift | data[at + 8] >> (8 - shift);
            for (u32 i = 0; i < 8; ++i)
                out[i] = u8(word >> (56 - 8 * i));
            cursor.pos += 64;
        } else {
            n = 1;
            u32 byte;
            if (!cursor.bits(8, byte))
                return false;
            *out = u8(byte);
        }
        out += n;
        bytes -= n;
    }
    if (const u32 tail = bits % 8) {
        u32 byte;
        if (!cursor.bits(tail, byte))
            return false;
        *out = u8(byte << (8 - tail));
    }
    size_t next = 0;
    const bool has_next = next_frame(data, len, start, cursor.pos, known, next);
    frame = {bits, start, has_next ? next : 0, has_next};
    return true;
}

// Bitstream reading inside a frame.

struct Bits {
    const u8 *data;
    size_t len;
    // The input is virtually zero-padded past its end. Counting those bytes
    // too keeps consumed() exact for reads beyond a cut frame.
    size_t byte_pos = 0;
    u64 cache = 0; // unread bits at the high end, zeros below them
    u32 avail = 0;
    size_t end; // the frame's limit, whatever peek32 may see

    Bits(const u8 *data, size_t len, size_t end) : data(data), len(len), end(end) {}

    LARP_INLINE void refill() {
        u32 word;
        if (byte_pos < len && len - byte_pos >= 4) {
            word = be32(data + byte_pos);
        } else {
            word = 0;
            for (u32 i = 0; i < 4; ++i)
                word = word << 8 | (byte_pos + i < len ? data[byte_pos + i] : 0);
        }
        cache |= u64(word) << (32 - avail);
        byte_pos += 4;
        avail += 32;
    }
    LARP_INLINE u32 peek32() {
        if (avail < 32)
            refill();
        return u32(cache >> 32);
    }
    LARP_INLINE void consume(u32 n) {
        cache <<= n;
        avail -= n;
    }
    LARP_INLINE u32 read(u32 n) { // 0 to 32
        if (n == 0)
            return 0;
        if (avail < n)
            refill();
        const u32 v = u32(cache >> (64 - n));
        consume(n);
        return v;
    }
    bool bit() { return read(1) != 0; }
    void skip(size_t n) {
        const size_t pos = consumed() + n;
        byte_pos = pos / 8;
        cache = 0;
        avail = 0;
        if (pos % 8 != 0) {
            refill();
            consume(u32(pos % 8));
        }
    }
    size_t consumed() const { return byte_pos * 8 - avail; }
    bool overread() const { return consumed() > end; }
};

// A two-level prefix code table built like FFmpeg's ff_vlc_init_from_lengths:
// codes are handed out in table order, each the next free one of its length.
struct Vlc {
    static constexpr u32 PRIMARY = 11, SUBTABLE = 0x8000;
    static constexpr i32 BIAS = 60;

    struct Sub {
        u32 base, width;
    };
    // A leaf holds five length bits and ten biased symbol bits. A set high
    // bit selects the subtable of a longer prefix instead.
    u16 primary[1 << PRIMARY];
    Vec<Sub> subs;
    Vec<u32> leaves; // length << 24 | biased symbol

    template <class Entry> void build(size_t n, Entry entry) {
        struct Code {
            u64 at;
            i32 symbol;
            u32 len;
        };
        Vec<Code> codes;
        u64 at = 0;
        for (size_t i = 0; i < n; ++i) {
            const Pair e = entry(i);
            codes.push({at, i32(e.symbol), e.length});
            at += u64(1) << (32 - e.length);
        }
        codes.push({u64(1) << 32, 0, 0});
        size_t from = 0;
        for (u32 p = 0; p < 1u << PRIMARY; ++p) {
            const u64 low = u64(p) << (32 - PRIMARY), high = u64(p + 1) << (32 - PRIMARY);
            while (codes[from + 1].at <= low)
                ++from;
            if (codes[from + 1].at >= high) {
                primary[p] = u16(codes[from].len << 10 | u32(codes[from].symbol));
                continue;
            }
            u32 longest = 0;
            for (size_t i = from; codes[i].at < high; ++i)
                longest = max_of(longest, codes[i].len);
            const u32 base = u32(leaves.size());
            for (size_t i = from; codes[i].at < high; ++i) {
                const u64 a = max_of(codes[i].at, low), b = min_of(codes[i + 1].at, high);
                leaves.fill(codes[i].len << 24 | u32(codes[i].symbol),
                            size_t((b - a) >> (32 - longest)));
            }
            primary[p] = u16(SUBTABLE | subs.size());
            subs.push({base, longest - PRIMARY});
        }
    }

    LARP_INLINE u32 lookup(u32 v, i32 &symbol) const {
        const u32 e = primary[v >> (32 - PRIMARY)];
        if (!(e & SUBTABLE)) {
            symbol = i32(e & 1023) - BIAS;
            return e >> 10;
        }
        const Sub &s = subs[e & ~SUBTABLE];
        const u32 leaf = leaves[s.base + (v << PRIMARY >> (32 - s.width))];
        symbol = i32(leaf & 0xffffff) - BIAS;
        return leaf >> 24;
    }
    LARP_INLINE i32 read(Bits &bits) const {
        i32 symbol;
        bits.consume(lookup(bits.peek32(), symbol));
        return symbol;
    }
    // A run-level code with the sign that follows it, except after an escape
    // (0) or the end of the block (1), which have none.
    LARP_INLINE i32 read_run(Bits &bits, bool &negative) const {
        const u32 word = bits.peek32();
        i32 code;
        const u32 len = lookup(word, code);
        bits.consume(len + (code > 1));
        negative = word << len >> 31 == 0;
        return code;
    }
};

struct Codes {
    Vlc scale, scale_rl, coef[2], vec4, vec2, vec1;

    // Entries come biased by Vlc::BIAS plus `offset`.
    template <size_t N> static void pairs(Vlc &to, const Pair (&t)[N], i32 offset) {
        to.build(N, [&](size_t i) { return Pair{u16(t[i].symbol + Vlc::BIAS + offset), t[i].length}; });
    }
    Codes() {
        pairs(scale, SCALE, -60);
        pairs(scale_rl, SCALE_RL, 0);
        coef[0].build(272, [](size_t i) { return Pair{u16(COEF0_SYMS[i] + Vlc::BIAS), COEF0_LENS[i]}; });
        pairs(coef[1], COEF1, 0);
        // An index into VEC4_SYMS: the packed vector can exceed ten bits.
        vec4.build(127, [](size_t i) { return Pair{u16(i + Vlc::BIAS), VEC4_LENS[i]}; });
        pairs(vec2, VEC2, -1);
        pairs(vec1, VEC1, 0);
    }
};

const Codes &codes() {
    static const Codes made;
    return made;
}

// ff_wma_get_large_val.
u32 large_value(Bits &bits) {
    u32 n = 8;
    if (bits.bit()) {
        n += 8;
        if (bits.bit()) {
            n += 8;
            if (bits.bit())
                n += 7;
        }
    }
    return bits.read(n);
}

// The inverse transform.

constexpr double PI = 3.14159265358979323846;

// Rotations and FFT twiddles of one subframe size, and its sine window.
struct Plan {
    double pre_re[256], pre_im[256], post_re[256], post_im[256];
    double twiddle_re[256], twiddle_im[256];
    u32 reversed[256];
    float window[512];

    void build(size_t n) {
        const size_t m = n / 2;
        const u32 bits = log2_floor(m);
        for (size_t k = 0; k < m; ++k) {
            const double pre = -PI * double(k) / double(n);
            const double post = -PI * double(4 * k + 1) / double(4 * n);
            pre_re[k] = std::cos(pre);
            pre_im[k] = std::sin(pre);
            post_re[k] = std::cos(post);
            post_im[k] = std::sin(post);
            reversed[k] = 0;
            for (u32 b = 0; b < bits; ++b)
                reversed[k] |= u32(k >> b & 1) << (bits - 1 - b);
        }
        for (size_t half = 1; half < m; half *= 2)
            for (size_t k = 0; k < half; ++k) {
                const double a = -PI * double(k) / double(half);
                twiddle_re[half - 1 + k] = std::cos(a);
                twiddle_im[half - 1 + k] = std::sin(a);
            }
        // ff_sine_windows: the rising half of a sine window.
        for (size_t i = 0; i < n; ++i)
            window[i] = float(std::sin((double(i) + 0.5) * PI / (2.0 * double(n))));
    }
};

constexpr i32 QUANT_MIN = -64, QUANT_LEN = 320;

struct Shared {
    Plan plans[BLOCK_SIZES]; // for 128, 256 and 512 samples
    float quant[QUANT_LEN];  // 10^(i/20)

    Shared() {
        for (size_t i = 0; i < BLOCK_SIZES; ++i)
            plans[i].build(MIN_SUBFRAME << i);
        for (i32 i = 0; i < QUANT_LEN; ++i)
            quant[i] = ::powf(10.0f, float(i + QUANT_MIN) / 20.0f);
    }
};

const Shared &shared() {
    static const Shared made;
    return made;
}
const Plan &plan_of(size_t n) { return shared().plans[log2_floor(n) - 7]; }

struct Scratch {
    double re[256], im[256];
};

void butterflies(double *re, double *im, size_t half, const double *wr, const double *wi) {
    for (size_t k = 0; k < half; ++k) {
        const double br = re[half + k], bi = im[half + k];
        const double tr = br * wr[k] - bi * wi[k], ti = br * wi[k] + bi * wr[k];
        re[half + k] = re[k] - tr;
        im[half + k] = im[k] - ti;
        re[k] += tr;
        im[k] += ti;
    }
}

void late_stages(const Plan &plan, double *re, double *im, size_t m) {
    for (size_t half = 4; half < m; half *= 2)
        for (size_t at = 0; at < m; at += 2 * half)
            butterflies(re + at, im + at, half, plan.twiddle_re + half - 1,
                        plan.twiddle_im + half - 1);
}

// FFmpeg's vector_fmul_window in place: the first half of `block` holds the
// previous block's tail, the second half the current block's head.
void window_overlap(float *block, const float *window, size_t n) {
    for (size_t i = 0, j = n - 1; i < j; ++i, --j) {
        const float a = block[i], b = block[j], wi = window[i], wj = window[j];
        block[i] = a * wj - b * wi;
        block[j] = a * wi + b * wj;
    }
}

i16 to_i16(float v) {
    const float s = std::round(v * 32768.0f);
    if (!(s > -32768.0f)) // or not a number, which is silence
        return s == s ? INT16_MIN : 0;
    return s < 32767.0f ? i16(s) : INT16_MAX;
}

#if LARP_X64

LARP_AVX2 void late_stages_avx2(const Plan &plan, double *re, double *im, size_t m) {
    for (size_t half = 4; half < m; half *= 2) {
        const double *wr = plan.twiddle_re + half - 1, *wi = plan.twiddle_im + half - 1;
        for (size_t at = 0; at < m; at += 2 * half) {
            double *ar = re + at, *ai = im + at, *br = ar + half, *bi = ai + half;
            for (size_t k = 0; k < half; k += 4) {
                const __m256d a = _mm256_loadu_pd(ar + k), b = _mm256_loadu_pd(ai + k);
                const __m256d c = _mm256_loadu_pd(br + k), d = _mm256_loadu_pd(bi + k);
                const __m256d r = _mm256_loadu_pd(wr + k), i = _mm256_loadu_pd(wi + k);
                const __m256d tr = _mm256_sub_pd(_mm256_mul_pd(c, r), _mm256_mul_pd(d, i));
                const __m256d ti = _mm256_add_pd(_mm256_mul_pd(c, i), _mm256_mul_pd(d, r));
                _mm256_storeu_pd(br + k, _mm256_sub_pd(a, tr));
                _mm256_storeu_pd(bi + k, _mm256_sub_pd(b, ti));
                _mm256_storeu_pd(ar + k, _mm256_add_pd(a, tr));
                _mm256_storeu_pd(ai + k, _mm256_add_pd(b, ti));
            }
        }
    }
}

struct Points {
    __m256d re, im;
};

// Points k to k + 3 of imdct_half's first loop.
LARP_AVX2 LARP_INLINE Points rotate_in(const Plan &plan, const float *in, size_t n, size_t k) {
    const __m256 front = _mm256_loadu_ps(in + 2 * k), back = _mm256_loadu_ps(in + n - 8 - 2 * k);
    const __m128 a4 = _mm_shuffle_ps(_mm256_castps256_ps128(front), _mm256_extractf128_ps(front, 1), 0x88);
    // The odd ones, last first.
    const __m128 b4 = _mm_shuffle_ps(_mm256_extractf128_ps(back, 1), _mm256_castps256_ps128(back), 0x77);
    const __m256d a = _mm256_cvtps_pd(a4), b = _mm256_cvtps_pd(b4);
    const __m256d c = _mm256_loadu_pd(plan.pre_re + k), s = _mm256_loadu_pd(plan.pre_im + k);
    return {_mm256_sub_pd(_mm256_mul_pd(a, c), _mm256_mul_pd(b, s)),
            _mm256_add_pd(_mm256_mul_pd(a, s), _mm256_mul_pd(b, c))};
}

// Rows to columns, each column to its place.
LARP_AVX2 LARP_INLINE void store_columns(double *to, const u32 *at, __m256d a, __m256d b, __m256d c,
                                         __m256d d) {
    const __m256d ab0 = _mm256_unpacklo_pd(a, b), ab1 = _mm256_unpackhi_pd(a, b);
    const __m256d cd0 = _mm256_unpacklo_pd(c, d), cd1 = _mm256_unpackhi_pd(c, d);
    _mm256_storeu_pd(to + at[0], _mm256_permute2f128_pd(ab0, cd0, 0x20));
    _mm256_storeu_pd(to + at[1], _mm256_permute2f128_pd(ab1, cd1, 0x20));
    _mm256_storeu_pd(to + at[2], _mm256_permute2f128_pd(ab0, cd0, 0x31));
    _mm256_storeu_pd(to + at[3], _mm256_permute2f128_pd(ab1, cd1, 0x31));
}

// The rotation and the first two stages of the FFT together. The four points
// of one group come from k and the same place in the other three quarters, so
// four groups fit side by side, and the reversed order costs nothing extra.
LARP_AVX2 void early_stages_avx2(const Plan &plan, const float *in, size_t n, Scratch &scratch) {
    const size_t quarter = n / 8;
    const __m256d w0r = _mm256_set1_pd(plan.twiddle_re[1]), w0i = _mm256_set1_pd(plan.twiddle_im[1]);
    const __m256d w1r = _mm256_set1_pd(plan.twiddle_re[2]), w1i = _mm256_set1_pd(plan.twiddle_im[2]);
    for (size_t k = 0; k < quarter; k += 4) {
        const Points p0 = rotate_in(plan, in, n, k), p1 = rotate_in(plan, in, n, k + 2 * quarter);
        const Points p2 = rotate_in(plan, in, n, k + quarter);
        const Points p3 = rotate_in(plan, in, n, k + 3 * quarter);
        const __m256d ar = _mm256_add_pd(p0.re, p1.re), ai = _mm256_add_pd(p0.im, p1.im);
        const __m256d br = _mm256_sub_pd(p0.re, p1.re), bi = _mm256_sub_pd(p0.im, p1.im);
        const __m256d cr = _mm256_add_pd(p2.re, p3.re), ci = _mm256_add_pd(p2.im, p3.im);
        const __m256d dr = _mm256_sub_pd(p2.re, p3.re), di = _mm256_sub_pd(p2.im, p3.im);
        const __m256d cwr = _mm256_sub_pd(_mm256_mul_pd(cr, w0r), _mm256_mul_pd(ci, w0i));
        const __m256d cwi = _mm256_add_pd(_mm256_mul_pd(cr, w0i), _mm256_mul_pd(ci, w0r));
        const __m256d dwr = _mm256_sub_pd(_mm256_mul_pd(dr, w1r), _mm256_mul_pd(di, w1i));
        const __m256d dwi = _mm256_add_pd(_mm256_mul_pd(dr, w1i), _mm256_mul_pd(di, w1r));
        const u32 *at = plan.reversed + k;
        store_columns(scratch.re, at, _mm256_add_pd(ar, cwr), _mm256_add_pd(br, dwr),
                      _mm256_sub_pd(ar, cwr), _mm256_sub_pd(br, dwr));
        store_columns(scratch.im, at, _mm256_add_pd(ai, cwi), _mm256_add_pd(bi, dwi),
                      _mm256_sub_pd(ai, cwi), _mm256_sub_pd(bi, dwi));
    }
}

struct Turned {
    __m128 odd, even; // for out[n - 1 - 2k] and out[2k]
};

LARP_AVX2 LARP_INLINE Turned turn(const Plan &plan, const Scratch &scratch, size_t k, __m128 scale) {
    const __m256d re = _mm256_loadu_pd(scratch.re + k), im = _mm256_loadu_pd(scratch.im + k);
    const __m256d c = _mm256_loadu_pd(plan.post_re + k), s = _mm256_loadu_pd(plan.post_im + k);
    const __m128 odd = _mm256_cvtpd_ps(_mm256_sub_pd(_mm256_mul_pd(re, c), _mm256_mul_pd(im, s)));
    const __m128 even = _mm256_cvtpd_ps(_mm256_add_pd(_mm256_mul_pd(re, s), _mm256_mul_pd(im, c)));
    return {_mm_mul_ps(odd, scale), _mm_mul_ps(_mm_xor_ps(even, _mm_set1_ps(-0.0f)), scale)};
}

LARP_AVX2 LARP_INLINE void store_pairs(float *out, __m128 even, __m128 odd) {
    odd = _mm_shuffle_ps(odd, odd, 0x1b);
    _mm_storeu_ps(out, _mm_unpacklo_ps(even, odd));
    _mm_storeu_ps(out + 4, _mm_unpackhi_ps(even, odd));
}

// imdct_half's last loop, from both ends at once: the odd outputs of one end
// belong between the even ones of the other.
LARP_AVX2 void rotate_out_avx2(const Plan &plan, const Scratch &scratch, float *out, size_t n,
                               float scale) {
    const __m128 by = _mm_set1_ps(scale);
    for (size_t k = 0, last = n / 2 - 4; k < last; k += 4, last -= 4) {
        const Turned low = turn(plan, scratch, k, by), high = turn(plan, scratch, last, by);
        store_pairs(out + 2 * k, low.even, high.odd);
        store_pairs(out + 2 * last, high.even, low.odd);
    }
}

// n is a multiple of 16.
LARP_AVX2 void window_overlap_avx2(float *block, const float *window, size_t n) {
    const __m256i reverse = _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0);
    for (size_t i = 0, j = n - 8; i < j; i += 8, j -= 8) {
        const __m256 a = _mm256_loadu_ps(block + i);
        const __m256 b = _mm256_permutevar8x32_ps(_mm256_loadu_ps(block + j), reverse);
        const __m256 wi = _mm256_loadu_ps(window + i);
        const __m256 wj = _mm256_permutevar8x32_ps(_mm256_loadu_ps(window + j), reverse);
        const __m256 low = _mm256_sub_ps(_mm256_mul_ps(a, wj), _mm256_mul_ps(b, wi));
        const __m256 high = _mm256_add_ps(_mm256_mul_ps(a, wi), _mm256_mul_ps(b, wj));
        _mm256_storeu_ps(block + i, low);
        _mm256_storeu_ps(block + j, _mm256_permutevar8x32_ps(high, reverse));
    }
}

// Rounds half away from zero, as to_i16 does. Work in magnitudes: MAX with
// zero second maps NaN to zero; clamp at 32768 and let signed packing
// saturate it. Comparing the exact remainder, not adding 0.5, keeps the
// float just below 0.5 at 0. The sign comes back last.
LARP_AVX2 LARP_INLINE __m128i pack_avx2(const float *p) {
    const __m256 x = _mm256_loadu_ps(p);
    const __m256 scaled =
        _mm256_mul_ps(_mm256_andnot_ps(_mm256_set1_ps(-0.0f), x), _mm256_set1_ps(32768.0f));
    const __m256 v =
        _mm256_min_ps(_mm256_max_ps(scaled, _mm256_setzero_ps()), _mm256_set1_ps(32768.0f));
    const __m256i whole = _mm256_cvttps_epi32(v);
    const __m256 rest = _mm256_sub_ps(v, _mm256_cvtepi32_ps(whole));
    const __m256i up = _mm256_castps_si256(_mm256_cmp_ps(rest, _mm256_set1_ps(0.5f), _CMP_GE_OQ));
    const __m256i sign = _mm256_srai_epi32(_mm256_castps_si256(x), 31);
    const __m256i out = _mm256_sub_epi32(_mm256_xor_si256(_mm256_sub_epi32(whole, up), sign), sign);
    return _mm_packs_epi32(_mm256_castsi256_si128(out), _mm256_extracti128_si256(out, 1));
}

inline __m128i round_sse2(__m128 x) {
    const __m128 scaled = _mm_mul_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), x), _mm_set1_ps(32768.0f));
    const __m128 v = _mm_min_ps(_mm_max_ps(scaled, _mm_setzero_ps()), _mm_set1_ps(32768.0f));
    const __m128i whole = _mm_cvttps_epi32(v);
    const __m128 rest = _mm_sub_ps(v, _mm_cvtepi32_ps(whole));
    const __m128i up = _mm_castps_si128(_mm_cmpge_ps(rest, _mm_set1_ps(0.5f)));
    const __m128i sign = _mm_srai_epi32(_mm_castps_si128(x), 31);
    return _mm_sub_epi32(_mm_xor_si128(_mm_sub_epi32(whole, up), sign), sign);
}
inline __m128i pack_sse2(const float *p) {
    return _mm_packs_epi32(round_sse2(_mm_loadu_ps(p)), round_sse2(_mm_loadu_ps(p + 4)));
}

LARP_INLINE void store(i16 *out, __m128i l, __m128i r) {
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out), _mm_unpacklo_epi16(l, r));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + 8), _mm_unpackhi_epi16(l, r));
}
LARP_INLINE void store(i16 *out, __m128i v) {
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out), v);
}

// `right` is null for mono; n is a multiple of eight.
LARP_AVX2 void pcm_avx2(const float *left, const float *right, i16 *out, size_t n) {
    for (size_t i = 0; i < n; i += 8)
        right ? store(out + 2 * i, pack_avx2(left + i), pack_avx2(right + i))
              : store(out + i, pack_avx2(left + i));
}
void pcm_sse2(const float *left, const float *right, i16 *out, size_t n) {
    for (size_t i = 0; i < n; i += 8)
        right ? store(out + 2 * i, pack_sse2(left + i), pack_sse2(right + i))
              : store(out + i, pack_sse2(left + i));
}

#endif // LARP_X64

enum class Simd : u8 { SCALAR, SSE2, AVX2 };

Simd choose(bool wanted) {
#if LARP_X64
    if (wanted)
        return cpu().avx2 ? Simd::AVX2 : Simd::SSE2;
#endif
    (void)wanted;
    return Simd::SCALAR;
}

void to_pcm(Simd simd, const float *left, const float *right, i16 *out, size_t n) {
#if LARP_X64
    if (simd == Simd::AVX2)
        return pcm_avx2(left, right, out, n);
    if (simd == Simd::SSE2)
        return pcm_sse2(left, right, out, n);
#endif
    (void)simd;
    for (size_t i = 0; i < n; ++i) {
        if (right) {
            out[2 * i] = to_i16(left[i]);
            out[2 * i + 1] = to_i16(right[i]);
        } else {
            out[i] = to_i16(left[i]);
        }
    }
}

// Half-length inverse MDCT as FFmpeg defines it: n coefficients to the
// middle n samples of the 2n-sample window, negated and scaled. A DCT-IV
// through an n/2-point complex FFT.
void imdct_half(const float *in, float *out, size_t n, float scale, Simd simd, Scratch &scratch) {
    const Plan &plan = plan_of(n);
    const size_t m = n / 2;
#if LARP_X64
    if (simd == Simd::AVX2) {
        early_stages_avx2(plan, in, n, scratch);
        late_stages_avx2(plan, scratch.re, scratch.im, m);
        return rotate_out_avx2(plan, scratch, out, n, scale);
    }
#endif
    (void)simd;
    double *re = scratch.re, *im = scratch.im;
    // Each point goes to its bit-reversed place, as the FFT wants them.
    for (size_t k = 0; k < m; ++k) {
        const double a = in[2 * k], b = in[n - 1 - 2 * k];
        const double c = plan.pre_re[k], s = plan.pre_im[k];
        re[plan.reversed[k]] = a * c - b * s;
        im[plan.reversed[k]] = a * s + b * c;
    }
    for (size_t k = 0; k < m; k += 2) {
        const double ar = re[k], br = re[k + 1], ai = im[k], bi = im[k + 1];
        re[k] = ar + br;
        re[k + 1] = ar - br;
        im[k] = ai + bi;
        im[k + 1] = ai - bi;
    }
    for (size_t k = 0; k < m; k += 4)
        butterflies(re + k, im + k, 2, plan.twiddle_re + 1, plan.twiddle_im + 1);
    late_stages(plan, re, im, m);
    for (size_t k = 0; k < m; ++k) {
        const double c = plan.post_re[k], s = plan.post_im[k];
        out[n - 1 - 2 * k] = float(re[k] * c - im[k] * s) * scale;
        out[2 * k] = -float(re[k] * s + im[k] * c) * scale;
    }
}

// The frame decoder.

struct Channel {
    size_t prev_block_len = FRAME_SAMPLES;
    bool transmit_coefs = false, reuse_sf = false;
    size_t num_subframes = 0;
    size_t subframe_len[MAX_SUBFRAMES] = {};
    size_t cur_subframe = 0, decoded_samples = 0;
    i32 quant_step = 0, scale_factor_step = 1, max_scale_factor = 0;
    i32 saved_scale_factors[2][MAX_BANDS] = {};
    u32 scale_factor_idx = 0;
    u32 scale_factors = 0; // which of the two sets this subframe uses
    size_t table_idx = 0, num_vec_coeffs = 0;
    float coeffs[FRAME_SAMPLES] = {};
    // The frame's output, then half a frame of overlap for the next one.
    float out[FRAME_SAMPLES + FRAME_SAMPLES / 2] = {};
};

// The numbers ../src/xma.rs has the messages for.
enum Fault : u32 {
    FINE,
    FRAME_OVERREAD,
    SUBFRAME_LENGTH,
    TOO_MANY_SUBFRAMES,
    CHANNEL_TOO_LONG,
    TILE_HEADER,
    TRANSFORM_BIT,
    TRANSFORM_TYPE,
    VECTOR_COEFFICIENTS,
    RUN_LEVEL_COEFFICIENTS,
    SCALE_FACTOR_RUN,
    NO_CHANNEL,
    RESERVED_BIT,
    VECTOR_COUNT,
    SUBFRAME_OVERRUN,
    SUBFRAME_OVERREAD,
};

#define TRY(expression)                                                                            \
    do {                                                                                           \
        if (const Fault fault = (expression))                                                      \
            return fault;                                                                          \
    } while (0)

} // namespace

struct LarpXmaDecoder {
    Simd simd;
    size_t channels;
    size_t num_sfb[BLOCK_SIZES] = {};
    size_t sfb_offsets[BLOCK_SIZES][MAX_BANDS + 1] = {};
    size_t sf_offsets[BLOCK_SIZES][BLOCK_SIZES][MAX_BANDS] = {};
    Channel ch[2];
    Scratch scratch;
    // Per subframe.
    size_t subframe_len = FRAME_SAMPLES;
    size_t active = 0; // channels of this subframe, listed in channel_at
    size_t channel_at[2] = {0, 1};
    size_t num_bands = 0, table_idx = 0;
    u32 esc_len = 0;
    bool transmit_num_vec_coeffs = false, transform = false, parsed_all_subframes = false;
    bool transform_band[MAX_BANDS] = {};

    // The channel count, and the sample rate, which sets the bands.
    LarpXmaDecoder(size_t channel_count, u32 sample_rate, bool wanted)
        : simd(choose(wanted)), channels(min_of(max_of(channel_count, size_t(1)), size_t(2))) {
        const size_t rate = sample_rate > 44100   ? 48000
                            : sample_rate > 32000 ? 44100
                            : sample_rate > 24000 ? 32000
                                                  : 24000;
        for (size_t i = 0; i < BLOCK_SIZES; ++i) {
            const size_t len = FRAME_SAMPLES >> i;
            size_t *offsets = sfb_offsets[i], band = 1;
            for (size_t f = 0; f < MAX_BANDS - 1 && offsets[band - 1] < len; ++f) {
                const size_t offset = (len * 2 * CRITICAL_FREQ[f] / rate + 2) & ~size_t(3);
                if (offset > offsets[band - 1])
                    offsets[band++] = offset;
                if (offset >= len)
                    break;
            }
            offsets[band - 1] = len;
            num_sfb[i] = band - 1;
        }
        for (size_t i = 0; i < BLOCK_SIZES; ++i)
            for (size_t b = 0; b < num_sfb[i]; ++b) {
                const size_t offset = ((sfb_offsets[i][b] + sfb_offsets[i][b + 1] - 1) << i) >> 1;
                for (size_t x = 0; x < BLOCK_SIZES; ++x) {
                    size_t v = 0;
                    while (v + 1 < MAX_BANDS && sfb_offsets[x][v + 1] << x < offset)
                        ++v;
                    sf_offsets[i][x][b] = v;
                }
            }
    }

    void reset() {
        ch[0] = Channel();
        ch[1] = Channel();
    }

    void append(i16 *out, size_t samples) const {
        to_pcm(simd, ch[0].out, channels == 2 ? ch[1].out : nullptr, out, samples);
    }

    Fault decode(const u8 *data, size_t len, size_t bits, i16 *out) {
        Bits b(data, len, bits);
        const Fault fault = frame(b, b.read(LENGTH_BITS));
        for (size_t c = 0; fault && c < channels; ++c)
            // Whatever the frame held is lost; keep the stream's timing.
            std::memset(ch[c].out, 0, sizeof ch[c].out);
        append(out, FRAME_SAMPLES);
        for (size_t c = 0; c < channels; ++c)
            std::memcpy(ch[c].out, ch[c].out + FRAME_SAMPLES, FRAME_SAMPLES / 2 * sizeof(float));
        return fault;
    }

  private:
    Fault frame(Bits &b, size_t len) {
        TRY(tile_header(b));
        // Post-processing transform.
        if (channels > 1 && b.bit() && b.bit())
            b.read(u32(channels * channels * 4));
        b.read(8); // dynamic range compression gain, unused
        if (b.bit()) {
            // Trim at start and end, which only WMA Pro files apply.
            for (int side = 0; side < 2; ++side)
                if (b.bit())
                    b.read(log2_floor(FRAME_SAMPLES * 2));
        }
        parsed_all_subframes = false;
        for (size_t c = 0; c < channels; ++c) {
            ch[c].decoded_samples = 0;
            ch[c].cur_subframe = 0;
            ch[c].reuse_sf = false;
        }
        while (!parsed_all_subframes)
            TRY(subframe(b));
        // FFmpeg flags len != consumed + 2 but keeps the samples; so do we.
        return b.overread() || b.consumed() > len ? FRAME_OVERREAD : FINE;
    }

    Fault tile_header(Bits &b) {
        size_t num_samples[2] = {0, 0}, channels_here = channels, shortest = 0;
        bool contains[2] = {false, false};
        for (size_t c = 0; c < channels; ++c)
            ch[c].num_subframes = 0;
        const bool fixed = b.bit();
        do {
            for (size_t c = 0; c < channels; ++c)
                contains[c] = num_samples[c] == shortest &&
                              (fixed || channels_here == 1 ||
                               shortest == FRAME_SAMPLES - MIN_SUBFRAME || b.bit());
            // Sizes: a 1-bit "not maximal", then 1 bit of shift.
            size_t len = MIN_SUBFRAME;
            if (shortest != FRAME_SAMPLES - MIN_SUBFRAME)
                len = FRAME_SAMPLES >> (b.bit() ? 1 + b.read(1) : 0);
            if (len < MIN_SUBFRAME)
                return SUBFRAME_LENGTH;
            shortest += len;
            for (size_t c = 0; c < channels; ++c) {
                if (contains[c]) {
                    if (ch[c].num_subframes >= MAX_SUBFRAMES)
                        return TOO_MANY_SUBFRAMES;
                    ch[c].subframe_len[ch[c].num_subframes++] = len;
                    num_samples[c] += len;
                    if (num_samples[c] > FRAME_SAMPLES)
                        return CHANNEL_TOO_LONG;
                } else if (num_samples[c] <= shortest) {
                    if (num_samples[c] < shortest) {
                        channels_here = 0;
                        shortest = num_samples[c];
                    }
                    ++channels_here;
                }
            }
        } while (shortest < FRAME_SAMPLES && !b.overread());
        return b.overread() ? TILE_HEADER : FINE;
    }

    Fault channel_transform(Bits &b) {
        transform = false;
        if (channels == 1)
            return FINE;
        if (b.bit())
            return TRANSFORM_BIT;
        // One group holding every channel of the subframe.
        if (active == 2) {
            if (!b.bit())
                transform = true;
            else if (b.bit())
                return TRANSFORM_TYPE;
        }
        if (transform) {
            const bool all = b.bit();
            for (size_t i = 0; i < (all ? MAX_BANDS : num_bands); ++i)
                transform_band[i] = all || b.bit();
        }
        return FINE;
    }

    // On a copy of the reader, which the compiler can keep in registers.
    Fault coefficients(Bits &from, Channel &c) {
        Bits b = from;
        const Fault fault = read_coefficients(b, c);
        from = b;
        return fault;
    }

    LARP_INLINE Fault read_coefficients(Bits &b, Channel &c) {
        const Codes &code_tables = codes();
        const bool table = b.bit();
        const u16 *run = table ? COEF1_RUN : COEF0_RUN;
        const float *level = table ? COEF1_LEVEL : COEF0_LEVEL;
        const size_t len = subframe_len, vectors = c.num_vec_coeffs;
        const bool only_vectors = transmit_num_vec_coeffs;
        const u32 escape = esc_len;
        float *coeffs = c.coeffs;
        bool run_level = false;
        size_t cur = 0, zeros = 0;
        while ((only_vectors || !run_level) && cur + 3 < vectors) {
            u32 vals[4];
            const i32 idx = i32(VEC4_SYMS[code_tables.vec4.read(b)]) - 1;
            if (idx < 0) {
                for (u32 i = 0; i < 4; i += 2) {
                    const i32 two = code_tables.vec2.read(b);
                    if (two >= 0) {
                        vals[i] = u32(two >> 4);
                        vals[i + 1] = two & 0xf;
                        continue;
                    }
                    for (u32 k = i; k < i + 2; ++k) {
                        vals[k] = u32(code_tables.vec1.read(b));
                        if (vals[k] == sizeof VEC1 / sizeof VEC1[0] - 1)
                            vals[k] += large_value(b);
                    }
                }
            } else {
                for (u32 k = 0; k < 4; ++k)
                    vals[k] = u32(idx >> (12 - 4 * k)) & 0xf;
            }
            for (u32 v : vals) {
                if (v != 0) {
                    coeffs[cur++] = b.bit() ? float(v) : -float(v);
                    zeros = 0;
                } else {
                    coeffs[cur++] = 0.0f;
                    run_level |= ++zeros > len >> 8;
                }
            }
            if (b.overread())
                return VECTOR_COEFFICIENTS;
        }
        if (cur >= len)
            return FINE;
        std::memset(coeffs + cur, 0, (len - cur) * sizeof(float));
        // ff_wma_run_level_decode, version 1.
        for (size_t offset = cur; offset < len; ++offset) {
            bool negative;
            const i32 code = code_tables.coef[table].read_run(b, negative);
            if (code > 1) {
                offset += run[code];
                coeffs[offset & (len - 1)] = negative ? -level[code] : level[code];
            } else if (code == 1) {
                break;
            } else {
                const i32 value = i32(large_value(b));
                if (b.bit()) {
                    if (!b.bit())
                        offset += b.read(2) + 1;
                    else if (!b.bit())
                        offset += b.read(escape) + 4;
                    else
                        break; // a broken escape ends the channel, as in FFmpeg
                }
                coeffs[offset & (len - 1)] = float(b.bit() ? value : -value);
            }
            if (b.overread())
                return RUN_LEVEL_COEFFICIENTS;
        }
        return FINE;
    }

    Fault scale_factors(Bits &b) {
        const Codes &code_tables = codes();
        for (size_t i = 0; i < active; ++i) {
            Channel &c = ch[channel_at[i]];
            const size_t *offsets = sf_offsets[table_idx][c.table_idx];
            const u32 target = 1 - c.scale_factor_idx;
            i32 *sf = c.saved_scale_factors[target];
            c.scale_factors = target;
            if (c.reuse_sf)
                for (size_t band = 0; band < num_bands; ++band)
                    sf[band] = c.saved_scale_factors[c.scale_factor_idx][offsets[band]];
            if (c.cur_subframe == 0 || b.bit()) {
                if (!c.reuse_sf) {
                    c.scale_factor_step = i32(b.read(2)) + 1;
                    i32 val = 45 / c.scale_factor_step;
                    for (size_t band = 0; band < num_bands; ++band)
                        sf[band] = val += code_tables.scale.read(b);
                } else {
                    for (size_t band = 0; band < num_bands; ++band) {
                        const i32 idx = code_tables.scale_rl.read(b);
                        if (idx == 1)
                            break;
                        i32 val;
                        bool negative;
                        if (idx == 0) {
                            const u32 code = b.read(14);
                            band += (code & 0x3f) >> 1;
                            val = i32(code >> 6);
                            negative = !(code & 1);
                        } else {
                            band += SCALE_RL_RUN[idx];
                            val = SCALE_RL_LEVEL[idx];
                            negative = !b.bit();
                        }
                        if (band >= num_bands)
                            return SCALE_FACTOR_RUN;
                        sf[band] += negative ? -val : val;
                    }
                }
                c.scale_factor_idx = target;
                c.table_idx = table_idx;
                c.reuse_sf = true;
            }
            c.max_scale_factor = num_bands ? sf[0] : 0;
            for (size_t band = 1; band < num_bands; ++band)
                c.max_scale_factor = max_of(c.max_scale_factor, sf[band]);
        }
        return FINE;
    }

    // Which channels the next subframe has, and where in the frame it is.
    Fault pick_subframe(size_t &offset) {
        size_t left = FRAME_SAMPLES * channels;
        offset = subframe_len = FRAME_SAMPLES;
        for (size_t c = 0; c < channels; ++c)
            if (offset > ch[c].decoded_samples) {
                offset = ch[c].decoded_samples;
                subframe_len = ch[c].subframe_len[min_of(ch[c].cur_subframe, MAX_SUBFRAMES - 1)];
            }
        active = 0;
        for (size_t i = 0; i < channels; ++i) {
            Channel &c = ch[i];
            left -= c.decoded_samples;
            if (offset == c.decoded_samples && c.cur_subframe < c.num_subframes &&
                subframe_len == c.subframe_len[c.cur_subframe]) {
                left -= subframe_len;
                c.decoded_samples += subframe_len;
                channel_at[active++] = i;
            }
        }
        if (active == 0)
            return NO_CHANNEL;
        parsed_all_subframes |= left == 0;
        table_idx = log2_floor(FRAME_SAMPLES / subframe_len);
        num_bands = num_sfb[table_idx];
        esc_len = log2_floor(subframe_len - 1) + 1;
        return FINE;
    }

    void quant_steps(Bits &b) {
        // 16-bit samples: 90 * 16 >> 4.
        const i32 step = i32(b.read(6) << 26) >> 26;
        i32 quant_step = 90 + step;
        if (step == -32 || step == 31) {
            i32 quant = 0;
            while (b.consumed() + 5 <= b.end) {
                const i32 more = i32(b.read(5));
                quant += more;
                if (more != 31)
                    break;
            }
            quant_step += step == -32 ? -quant : quant;
        }
        if (active == 1) {
            ch[channel_at[0]].quant_step = quant_step;
            return;
        }
        const u32 modifier_len = b.read(3);
        for (size_t i = 0; i < active; ++i)
            ch[channel_at[i]].quant_step =
                quant_step + (b.bit() ? i32(b.read(modifier_len)) + 1 : 0);
    }

    Fault subframe(Bits &b) {
        size_t offset;
        TRY(pick_subframe(offset));
        const size_t len = subframe_len;
        if (b.bit()) { // extended header: fill bits
            size_t fill = b.read(2);
            if (fill == 0)
                fill = size_t(b.read(b.read(4))) + 1;
            b.skip(fill);
        }
        if (b.bit())
            return RESERVED_BIT;
        TRY(channel_transform(b));

        bool any = false;
        for (size_t i = 0; i < active; ++i)
            any |= ch[channel_at[i]].transmit_coefs = b.bit();
        if (any) {
            transmit_num_vec_coeffs = b.bit();
            for (size_t i = 0; i < active; ++i) {
                size_t n = len;
                if (transmit_num_vec_coeffs)
                    n = size_t(b.read(log2_floor((len + 3) / 4) + 1)) << 2;
                if (n > len)
                    return VECTOR_COUNT;
                ch[channel_at[i]].num_vec_coeffs = n;
            }
            quant_steps(b);
            TRY(scale_factors(b));
        }
        for (size_t i = 0; i < active; ++i) {
            Channel &c = ch[channel_at[i]];
            if (c.transmit_coefs && b.consumed() < b.end) {
                TRY(coefficients(b, c));
            } else {
                std::memset(c.coeffs, 0, len * sizeof(float));
            }
        }

        // Where this subframe's samples go in the channel's output.
        const size_t at = offset + FRAME_SAMPLES / 2;
        if (any && transform && active == 2)
            inverse_channel_transform();
        for (size_t i = 0; i < active; ++i) {
            Channel &c = ch[channel_at[i]];
            if (any)
                synthesize(c, at);
            else
                std::memset(c.out + at, 0, len * sizeof(float));
        }
        // Window and overlap-add with the previous block.
        for (size_t i = 0; i < active; ++i) {
            Channel &c = ch[channel_at[i]];
            const size_t n = min_of(c.prev_block_len, len);
            float *block = c.out + at - n / 2;
            const float *window = plan_of(n).window;
#if LARP_X64
            if (simd == Simd::AVX2)
                window_overlap_avx2(block, window, n);
            else
#endif
                window_overlap(block, window, n);
            c.prev_block_len = len;
        }
        for (size_t i = 0; i < active; ++i) {
            Channel &c = ch[channel_at[i]];
            if (c.cur_subframe >= c.num_subframes)
                return SUBFRAME_OVERRUN;
            ++c.cur_subframe;
        }
        return b.overread() ? SUBFRAME_OVERREAD : FINE;
    }

    void synthesize(Channel &c, size_t at) {
        float scaled[FRAME_SAMPLES];
        const float *quants = shared().quant, *__restrict coeffs = c.coeffs;
        const size_t *bands = sfb_offsets[table_idx];
        for (size_t band = 0; band < num_bands; ++band) {
            const i32 sf = c.saved_scale_factors[c.scale_factors][band];
            const i32 exp = c.quant_step - (c.max_scale_factor - sf) * c.scale_factor_step;
            const i32 q = exp - QUANT_MIN;
            const float quant =
                q >= 0 && q < QUANT_LEN ? quants[q] : ::powf(10.0f, float(exp) / 20.0f);
            const size_t end = bands[band + 1];
            for (size_t y = bands[band]; y < end; ++y)
                scaled[y] = coeffs[y] * quant;
        }
        // Output in [-1, 1] for 16-bit streams.
        const float scale = 2.0f / float(subframe_len) / 32768.0f;
        imdct_half(scaled, c.out + at, subframe_len, scale, simd, scratch);
    }

    void inverse_channel_transform() {
        const size_t *bands = sfb_offsets[table_idx];
        for (size_t band = 0; band < num_bands; ++band) {
            float *__restrict l = ch[0].coeffs + bands[band];
            float *__restrict r = ch[1].coeffs + bands[band];
            const size_t n = bands[band + 1] - bands[band];
            if (transform_band[band]) {
                for (size_t y = 0; y < n; ++y) {
                    const float a = l[y], b = r[y];
                    l[y] = a - b;
                    r[y] = a + b;
                }
            } else {
                for (size_t y = 0; y < n; ++y) {
                    l[y] *= 181.0f / 128.0f;
                    r[y] *= 181.0f / 128.0f;
                }
            }
        }
    }
};

extern "C" {

uint32_t larp_xma_packet(const uint8_t *data, size_t len, size_t index, LarpXmaPacket *out) {
    return read_packet(data, len, index, *out);
}

uint32_t larp_xma_read_frame(const uint8_t *data, size_t len, size_t start, uint8_t *out,
                             LarpXmaCursor *cursor, LarpXmaFrame *frame) {
    // Frames in a packet are found by counting from its first. The cursor
    // keeps the count, so reading in order does not start over each time.
    const size_t index = start / PACKET_BITS, address = reinterpret_cast<size_t>(data);
    int64_t known = -1;
    if (cursor && cursor->known == 2 && cursor->data_ptr == address && cursor->data_len == len &&
        cursor->expected_bit == start && cursor->packet_index == index)
        known = cursor->frame_index;
    const bool read = read_frame(data, len, start, out, known, *frame);
    if (cursor) {
        *cursor = {};
        if (read && frame->has_next) {
            const size_t next = frame->next / PACKET_BITS;
            const bool counted = known >= 0 && next == index;
            *cursor = {address, len, frame->next, next, counted ? u32(known) : 0, counted ? 2u : 1u};
        }
    }
    return read;
}

LarpXmaDecoder *larp_xma_new(uint32_t channels, uint32_t sample_rate, uint32_t simd) {
    auto *d = new (std::nothrow) LarpXmaDecoder(channels, sample_rate, simd != 0);
    if (!d)
        std::abort();
    return d;
}

LarpXmaDecoder *larp_xma_clone(const LarpXmaDecoder *d) {
    auto *copy = new (std::nothrow) LarpXmaDecoder(*d);
    if (!copy)
        std::abort();
    return copy;
}

void larp_xma_free(LarpXmaDecoder *d) { delete d; }

void larp_xma_reset(LarpXmaDecoder *d) { d->reset(); }

uint32_t larp_xma_decode(LarpXmaDecoder *d, const uint8_t *data, size_t len, size_t bits,
                         int16_t *out) {
    return d->decode(data, len, bits, out);
}

void larp_xma_flush(LarpXmaDecoder *d, int16_t *out) {
    d->append(out, FRAME_SAMPLES / 2);
    d->reset();
}

} // extern "C"
