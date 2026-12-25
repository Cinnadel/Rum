// What the C++ files share. Nothing here needs the C++ runtime library
// (msvcp140.dll on Windows): no std containers, no std::thread, no exceptions.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include "larp_formats.h"

#if defined(__x86_64__) || defined(_M_X64)
#define LARP_X64 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#else
#define LARP_X64 0
#endif

// MSVC takes any intrinsic anywhere; the others want the function marked.
#if defined(_MSC_VER) && !defined(__clang__)
#define LARP_AVX2
#define LARP_AVX512
#define LARP_INLINE __forceinline
#else
#define LARP_AVX2 __attribute__((target("avx2,fma")))
#define LARP_AVX512 __attribute__((target("avx512f,avx2,fma")))
#define LARP_INLINE inline __attribute__((always_inline))
#endif

namespace larp {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i16 = int16_t;
using i32 = int32_t;

// A growing array of plain values.
template <class T> class Vec {
    static_assert(std::is_trivially_copyable_v<T>);
    T *data_ = nullptr;
    size_t len_ = 0, room_ = 0;

  public:
    Vec() = default;
    Vec(const Vec &) = delete;
    Vec &operator=(const Vec &) = delete;
    ~Vec() { std::free(data_); }

    T *data() { return data_; }
    const T *data() const { return data_; }
    size_t size() const { return len_; }
    T &operator[](size_t i) { return data_[i]; }
    const T &operator[](size_t i) const { return data_[i]; }
    T *begin() { return data_; }
    T *end() { return data_ + len_; }
    const T *begin() const { return data_; }
    const T *end() const { return data_ + len_; }

    void reserve(size_t want) {
        if (want <= room_)
            return;
        size_t room = room_ * 2 > want ? room_ * 2 : want;
        if (room < 16)
            room = 16;
        void *grown = room > SIZE_MAX / sizeof(T) ? nullptr : std::realloc(data_, room * sizeof(T));
        if (!grown)
            std::abort();
        data_ = static_cast<T *>(grown);
        room_ = room;
    }
    void push(const T &value) {
        T copy = value; // it may lie in this array
        reserve(len_ + 1);
        data_[len_++] = copy;
    }
    // `from` must not lie in this array.
    void extend(const T *from, size_t count) {
        if (count == 0)
            return;
        reserve(len_ + count);
        std::memcpy(data_ + len_, from, count * sizeof(T));
        len_ += count;
    }
    void fill(T value, size_t count) {
        reserve(len_ + count);
        for (size_t i = 0; i < count; ++i)
            data_[len_++] = value;
    }
    // Hands the memory to the caller, for larp_buf_free.
    LarpBuf release() {
        LarpBuf out{data_, len_ * sizeof(T)};
        data_ = nullptr;
        len_ = room_ = 0;
        return out;
    }
};

using Bytes = Vec<u8>;

inline void put16(Bytes &out, u32 v) {
    const u8 b[2] = {u8(v), u8(v >> 8)};
    out.extend(b, 2);
}
inline void put32(Bytes &out, u32 v) {
    const u8 b[4] = {u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24)};
    out.extend(b, 4);
}

template <class T> constexpr T min_of(T a, T b) { return a < b ? a : b; }
template <class T> constexpr T max_of(T a, T b) { return a > b ? a : b; }

constexpr u32 log2_floor(size_t v) {
    u32 n = 0;
    while (v >>= 1)
        ++n;
    return n;
}

#if LARP_X64
// What this CPU and system run.
struct Cpu {
    bool avx2 = false;   // with FMA
    bool avx512 = false; // where 512-bit moves cost no clock speed: Zen 4, Ice Lake and later

#if defined(_MSC_VER) && defined(__clang__)
    __attribute__((target("xsave"))) // for _xgetbv
#endif
    Cpu() {
#if defined(_MSC_VER)
        int r[4];
        __cpuid(r, 0);
        if (r[0] < 7)
            return;
        __cpuidex(r, 1, 0);
        const int need = 1 << 12 | 1 << 27 | 1 << 28; // FMA, OSXSAVE, AVX
        if ((r[2] & need) != need)
            return;
        const u64 kept = _xgetbv(0); // the registers the system saves
        __cpuidex(r, 7, 0);
        avx2 = (kept & 6) == 6 && (r[1] & 1 << 5) != 0;
        // AVX-512 F, and VBMI, which the CPUs that slow down lack.
        avx512 = avx2 && (kept & 0xe6) == 0xe6 && (r[1] & 1 << 16) != 0 && (r[2] & 1 << 1) != 0;
#else
        avx2 = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
        avx512 = avx2 && __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512vbmi");
#endif
    }
};

inline const Cpu &cpu() {
    static const Cpu found;
    return found;
}
#endif

} // namespace larp
