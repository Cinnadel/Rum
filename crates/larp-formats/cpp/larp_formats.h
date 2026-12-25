// The C interface of larp-formats' C++ code, as the Rust bindings in ../src
// declare it. Every struct here has a #[repr(C)] twin there: change both.
//
// No function throws. Running out of memory aborts, as it does in Rust.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bytes made by this library; give them back with larp_buf_free.
typedef struct LarpBuf {
    void *data;
    size_t bytes;
} LarpBuf;

void larp_buf_free(LarpBuf buf);

// Texture layouts (texture.cpp).

typedef struct LarpDesc {
    uint32_t dimension; // 0 1D, 1 2D, 2 3D
    uint32_t width, height, depth, mips, element_bytes, block, samples, swizzle;
} LarpDesc;

typedef struct LarpMip {
    uint64_t offset;
    uint32_t width, height, depth, pitch, rows, depth_pitch;
    uint32_t has_tail, tail_offset, tail_x, tail_y, tail_z, reserved;
} LarpMip;

typedef struct LarpLayout {
    LarpDesc desc;
    uint32_t block[3], block_log2[3];
    uint32_t thick, slices, first_tail_mip;
    uint64_t slice_size, size, alignment;
    const void *table;
} LarpLayout;

typedef struct LarpFormat {
    uint32_t bytes, block, stencil;
} LarpFormat;

typedef struct LarpTextureDesc {
    uint32_t dimension, width, height, depth_or_array, mips, format, samples, swizzle;
} LarpTextureDesc;

enum { LARP_MAX_MIPS = 16 };

typedef struct LarpPlane {
    uint64_t offset;
    LarpLayout layout;
    LarpMip mips[LARP_MAX_MIPS];
} LarpPlane;

// 0 success, 1 invalid, 2 unsupported, 3 a buffer is too small.
uint32_t larp_layout_new(const LarpDesc *desc, LarpLayout *out, LarpMip *mips);
uint32_t larp_layout_offset(const LarpLayout *l, const LarpMip *m, uint32_t x, uint32_t y,
                            uint32_t z, uint64_t *out);
// For tests: the widest moves copies may use from now on. 0: no vectors of
// 32 bytes, 1: AVX2, 2: AVX-512. Never more than the CPU has.
void larp_layout_limit(uint32_t wide);

// One subresource, and where its bytes lie: at `slice` * `slice_size` +
// `offset`, which need not be where the whole texture has them.
typedef struct {
    uint64_t held; // the least the tiled memory may have
    uint64_t offset;
    uint64_t slice_size;
    uint32_t slices;
    uint32_t mip;
    uint32_t slice;
    uint32_t has_tail; // the mip lies in the tail block, at this element
    uint32_t tail_x;
    uint32_t tail_y;
} LarpPiece;

uint32_t larp_layout_detile(const LarpDesc *desc, const LarpPiece *piece,
                            const uint8_t *tiled, size_t tiled_len, uint8_t *linear,
                            size_t linear_len, size_t row_pitch, size_t depth_pitch);
uint32_t larp_layout_tile(const LarpDesc *desc, const LarpPiece *piece, uint8_t *tiled,
                          size_t tiled_len, const uint8_t *linear, size_t linear_len,
                          size_t row_pitch, size_t depth_pitch);
uint32_t larp_format(uint32_t dxgi, LarpFormat *out); // 1 when known
uint32_t larp_texture_new(const LarpTextureDesc *desc, LarpPlane planes[2], uint32_t *count,
                          uint64_t *size, uint64_t *alignment);

// XMA2 audio (xma.cpp).

typedef struct LarpXmaPacket {
    uint32_t frames, first_frame_bit, skip;
} LarpXmaPacket;

typedef struct LarpXmaFrame {
    size_t bits, start, next;
    uint32_t has_next;
} LarpXmaFrame;

// All zero: knows nothing.
typedef struct LarpXmaCursor {
    size_t data_ptr, data_len, expected_bit, packet_index;
    uint32_t frame_index, known; // known: 0 nothing, 1 the bit, 2 the index too
} LarpXmaCursor;

enum { LARP_XMA_FRAME_BYTES = 4096 };

typedef struct LarpXmaDecoder LarpXmaDecoder;

uint32_t larp_xma_packet(const uint8_t *data, size_t len, size_t index, LarpXmaPacket *out);
// `out` takes LARP_XMA_FRAME_BYTES. `cursor` may be null. 1 on success.
uint32_t larp_xma_read_frame(const uint8_t *data, size_t len, size_t start, uint8_t *out,
                             LarpXmaCursor *cursor, LarpXmaFrame *frame);
LarpXmaDecoder *larp_xma_new(uint32_t channels, uint32_t sample_rate, uint32_t simd);
LarpXmaDecoder *larp_xma_clone(const LarpXmaDecoder *d);
void larp_xma_free(LarpXmaDecoder *d);
void larp_xma_reset(LarpXmaDecoder *d);
// `out` takes 512 samples per channel (flush: 256). 0, or an error's number.
uint32_t larp_xma_decode(LarpXmaDecoder *d, const uint8_t *data, size_t len, size_t bits,
                         int16_t *out);
void larp_xma_flush(LarpXmaDecoder *d, int16_t *out);

// AS3 bytecode (abc.cpp).

typedef struct LarpAbc LarpAbc;

typedef struct LarpAbcBody {
    uint32_t parameters, max_stack, locals;
    const uint8_t *code;
    size_t code_len;
} LarpAbcBody;

typedef struct LarpAbcMethod {
    uint32_t name;
    LarpAbcBody body;
} LarpAbcMethod;

size_t larp_abc_put_u30(uint32_t value, uint8_t out[5]);
LarpAbc *larp_abc_new(void);
void larp_abc_free(LarpAbc *abc);
uint32_t larp_abc_string(LarpAbc *abc, const uint8_t *text, size_t len);
uint32_t larp_abc_qname(LarpAbc *abc, const uint8_t *package, size_t package_len,
                        const uint8_t *name, size_t name_len);
uint32_t larp_abc_class_name(LarpAbc *abc, const uint8_t *full, size_t len); // 0: none
uint32_t larp_abc_class(LarpAbc *abc, uint32_t name, const uint32_t *ancestry, size_t ancestors,
                        const LarpAbcBody *constructor, const uint32_t *slots, size_t slot_count,
                        const LarpAbcMethod *methods, size_t method_count);
void larp_abc_write(LarpAbc *abc, LarpBuf *out);

// Scaleform movies (gfx.cpp).

typedef struct LarpMovie LarpMovie;

typedef struct LarpPoint {
    int32_t x, y;
} LarpPoint;

typedef struct LarpEdge {
    uint32_t curve;
    LarpPoint control, to;
} LarpEdge;

typedef struct LarpContour {
    LarpPoint start;
    const LarpEdge *edges;
    size_t count;
} LarpContour;

typedef struct LarpLook {
    LarpPoint low, high;
    uint32_t solid;
    uint8_t rgba[4];
} LarpLook;

typedef struct LarpShapeCount {
    uint32_t id, count;
} LarpShapeCount;

typedef struct LarpPlacement {
    uint16_t frame, depth;
    uint16_t change; // 0 place, 1 mask, 2 replace, 3 modify, 4 remove, 5 unread
    uint16_t character;
} LarpPlacement;

typedef struct LarpSprite {
    uint32_t id, placements;
} LarpSprite;

typedef struct LarpClass {
    size_t at, len; // the name, in the movie's bytes
    uint32_t id;
} LarpClass;

typedef struct LarpShapeBody {
    const uint8_t *bytes;
    size_t len;
    uint32_t id;
} LarpShapeBody;

typedef struct LarpSpriteCopy {
    const LarpMovie *from;
    const uint8_t *name;
    size_t name_len;
    uint32_t sprite;
} LarpSpriteCopy;

uint32_t larp_gfx_names_movie(const uint8_t header[8], size_t len);
// Keeps `bytes`, which must outlive the movie. Null when they are none.
LarpMovie *larp_gfx_parse(const uint8_t *bytes, size_t len);
void larp_gfx_free(LarpMovie *movie);
void larp_gfx_shape_counts(const LarpMovie *movie, LarpBuf *out);
// The rest give 1 on success; `out` is only set then.
uint32_t larp_gfx_shape_look(const LarpMovie *movie, uint32_t id, LarpLook *out);
uint32_t larp_gfx_defines_buttons(const LarpMovie *movie);
uint32_t larp_gfx_timeline(const LarpMovie *movie, LarpBuf *out);
uint32_t larp_gfx_sprites(const LarpMovie *movie, LarpBuf *sprites, LarpBuf *placements);
uint32_t larp_gfx_classes(const LarpMovie *movie, LarpBuf *out);
uint32_t larp_gfx_replace_shapes(const LarpMovie *movie, const LarpShapeBody *bodies, size_t count,
                                 LarpBuf *out);
uint32_t larp_gfx_with_sprite_copies(const LarpMovie *movie, const LarpSpriteCopy *copies,
                                     size_t count, const uint8_t *abc, size_t abc_len,
                                     LarpBuf *out);
uint32_t larp_gfx_shape(uint32_t id, const uint8_t rgba[4], const LarpContour *contours,
                        size_t count, LarpBuf *out);

#ifdef __cplusplus
}
#endif
