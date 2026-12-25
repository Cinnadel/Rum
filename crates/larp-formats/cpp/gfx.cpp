// Scaleform GFx movies: the GFX container around a SWF tag stream. See
// ../src/gfx.rs for what this does and does not read.
#include <new>

#include "common.hpp"

using namespace larp;

namespace {

enum Code : u16 {
    END = 0,
    SHOW_FRAME = 1,
    PLACE_OBJECT = 4,
    REMOVE_OBJECT = 5,
    DEFINE_BUTTON = 7,
    PLACE_OBJECT_2 = 26,
    REMOVE_OBJECT_2 = 28,
    DEFINE_SHAPE_3 = 32,
    DEFINE_BUTTON_2 = 34,
    DEFINE_SPRITE = 39,
    EXPORT_ASSETS = 56,
    IMPORT_ASSETS = 57,
    PLACE_OBJECT_3 = 70,
    IMPORT_ASSETS_2 = 71,
    SYMBOL_CLASS = 76,
    DO_ABC = 82,
};

// Tags that define one character, its id first: shapes, bitmaps, buttons,
// fonts, texts, sounds, sprites, morph shapes, video streams, binary data.
constexpr u16 DEFINES_CHARACTER[] = {2,  6,  7,  10, 11, 14, 20, 21, 22, 32, 33, 34, 35,
                                     36, 37, 39, 46, 48, 60, 75, 83, 84, 87, 90, 91};

constexpr u32 LONG_TAG = 0x3F; // the length follows as a u32
constexpr u8 PLACE_MOVES = 1, PLACE_NAMES_CHARACTER = 2, PLACE_CLIPS = 0x40;
constexpr u32 MOVE_TO = 1, FILL_STYLE_0 = 2;
constexpr u32 WIDEST_FIELD_BITS = 31; // of a signed field of bounds or a move
constexpr u32 WIDEST_EDGE_BITS = 17;  // of an edge's delta: a 4-bit count plus 2

struct Slice {
    const u8 *p;
    size_t len;

    Slice from(size_t at) const { return {p + at, len - at}; } // at <= len
    bool u16_at(size_t at, u16 &out) const {
        if (at > len || len - at < 2)
            return false;
        out = u16(p[at] | p[at + 1] << 8);
        return true;
    }
    bool find_nul(size_t &at) const {
        const void *found = len ? std::memchr(p, 0, len) : nullptr;
        if (found)
            at = size_t(static_cast<const u8 *>(found) - p);
        return found != nullptr;
    }
};

struct Tag {
    size_t start, body, end;
    u16 code;

    Slice in(Slice bytes) const { return {bytes.p + body, end - body}; }
};

// The tags from `at` to the end of `bytes`, up to and including the first
// end tag. False when `at` is past the end or a tag runs past it.
bool read_tags(Slice bytes, size_t at, Vec<Tag> &out) {
    if (at > bytes.len)
        return false;
    while (at < bytes.len) {
        u16 head;
        if (!bytes.u16_at(at, head))
            return false;
        size_t body = at + 2, len = head & LONG_TAG;
        if (len == LONG_TAG) {
            u16 low, high;
            if (!bytes.u16_at(at + 2, low) || !bytes.u16_at(at + 4, high))
                return false;
            body = at + 6;
            len = u32(low) | u32(high) << 16;
        }
        if (len > bytes.len - body)
            return false;
        const u16 code = head >> 6;
        out.push({at, body, body + len, code});
        if (code == END)
            break;
        at = body + len;
    }
    return true;
}

enum Change : u16 { PLACE, MASK, REPLACE, MODIFY, REMOVE, UNREAD };

bool read_placements(Slice bytes, const Vec<Tag> &tags, Vec<LarpPlacement> &out) {
    u16 frame = 0;
    for (const Tag &tag : tags) {
        const Slice body = tag.in(bytes);
        u16 depth = 0, character = 0, change = REMOVE;
        bool read = true;
        switch (tag.code) {
        case SHOW_FRAME:
            frame += frame != UINT16_MAX;
            continue;
        case PLACE_OBJECT: // a character, then a depth
            read = body.u16_at(2, depth) && body.u16_at(0, character);
            change = PLACE;
            break;
        case PLACE_OBJECT_2: { // flags, a depth, then the character if named
            if (body.len == 0)
                return false;
            const u8 flags = body.p[0];
            read = body.u16_at(1, depth);
            if (flags & PLACE_NAMES_CHARACTER) {
                read = read && body.u16_at(3, character);
                change = flags & PLACE_MOVES ? REPLACE : flags & PLACE_CLIPS ? MASK : PLACE;
            } else {
                change = MODIFY;
            }
            break;
        }
        case PLACE_OBJECT_3: // two bytes of flags, then a depth
            read = body.u16_at(2, depth);
            change = UNREAD;
            break;
        case REMOVE_OBJECT: // a character, then a depth
            read = body.u16_at(2, depth);
            break;
        case REMOVE_OBJECT_2: // the depth alone
            read = body.u16_at(0, depth);
            break;
        default:
            continue;
        }
        if (!read)
            return false;
        out.push({frame, depth, change, character});
    }
    return true;
}

// SymbolClass, ExportAssets and the two import tags share this table.
template <class Visit> bool character_names(Slice body, Visit visit) {
    u16 count;
    if (!body.u16_at(0, count))
        return false;
    Slice rest = body.from(2);
    for (u32 i = 0; i < count; ++i) {
        u16 id;
        size_t end;
        if (!rest.u16_at(0, id))
            return false;
        const Slice named = rest.from(2);
        if (!named.find_nul(end))
            return false;
        visit(id, Slice{named.p, end});
        rest = named.from(end + 1);
    }
    return true;
}

// A whole tag: its header, long when the body needs it, then the body.
bool put_tag(Bytes &out, u16 code, const u8 *body, size_t len) {
    if (len > UINT32_MAX)
        return false;
    if (len < LONG_TAG) {
        put16(out, u32(code) << 6 | u32(len));
    } else {
        put16(out, u32(code) << 6 | LONG_TAG);
        put32(out, u32(len));
    }
    out.extend(body, len);
    return true;
}

// The bounds (a 5-bit field width, then x min, x max, y min, y max), then
// the fill styles (a count, 0xFF and a u16 for a long one; a solid one is a
// type 0 and RGBA).
bool read_look(Slice b, LarpLook &out) {
    if (b.len == 0)
        return false;
    const u32 width = b.p[0] >> 3;
    i32 field[4];
    for (u32 i = 0; i < 4; ++i) {
        const u32 start = 5 + i * width;
        u32 value = 0;
        for (u32 bit = start; bit < start + width; ++bit) {
            if (bit / 8 >= b.len)
                return false;
            value = value << 1 | (b.p[bit / 8] >> (7 - bit % 8) & 1);
        }
        const u32 unused = 32 - max_of(width, 1u);
        field[i] = i32(value << unused) >> unused;
    }
    size_t at = (5 + 4 * width + 7) / 8;
    if (at >= b.len)
        return false;
    u16 count = b.p[at];
    if (count == 0xFF) {
        at += 2;
        if (!b.u16_at(at - 1, count))
            return false;
    }
    out = {{field[0], field[2]}, {field[1], field[3]}, 0, {}};
    if (count != 0 && at + 1 < b.len && b.p[at + 1] == 0) {
        if (b.len - (at + 2) < 4)
            return false;
        out.solid = 1;
        std::memcpy(out.rgba, b.p + at + 2, 4);
    }
    return true;
}

// Bits written most significant first.
struct BitWriter {
    Bytes bytes;
    u32 free = 0; // in the last byte

    void put(u32 value, u32 count) {
        while (count != 0) {
            if (free == 0) {
                bytes.push(0);
                free = 8;
            }
            const u32 n = min_of(free, count);
            count -= n;
            free -= n;
            bytes[bytes.size() - 1] |= u8((value >> count & ((1u << n) - 1)) << free);
        }
    }
};

// The bits a signed field needs to hold every value.
u32 field_bits(const i32 *values, size_t count) {
    u32 all = 0;
    for (size_t i = 0; i < count; ++i)
        all |= u32(values[i] ^ values[i] >> 31);
    return all ? log2_floor(all) + 2 : 1;
}

bool delta(LarpPoint from, LarpPoint to, i32 out[2]) {
    const int64_t x = int64_t(to.x) - from.x, y = int64_t(to.y) - from.y;
    out[0] = i32(x);
    out[1] = i32(y);
    return x == out[0] && y == out[1];
}

bool fix_length(Bytes &movie) {
    if (movie.size() > UINT32_MAX || movie.size() < 8)
        return false;
    for (u32 i = 0; i < 4; ++i)
        movie[4 + i] = u8(movie.size() >> 8 * i);
    return true;
}

} // namespace

struct LarpMovie {
    Slice bytes{};
    size_t first = 0; // the first tag, after the header
    Vec<Tag> tags;
    Vec<LarpShapeCount> counts;

    u32 count_of(u32 id) const {
        // Sorted by id.
        size_t low = 0, high = counts.size();
        while (low < high) {
            const size_t middle = (low + high) / 2;
            if (counts[middle].id < id)
                low = middle + 1;
            else
                high = middle;
        }
        return low < counts.size() && counts[low].id == id ? counts[low].count : 0;
    }

    // The one tag with `code` whose body starts with the character `id`.
    bool defined(u16 code, u16 id, Slice &out) const {
        bool found = false;
        for (const Tag &tag : tags) {
            u16 own;
            if (tag.code != code || !tag.in(bytes).u16_at(0, own) || own != id)
                continue;
            if (found)
                return false;
            found = true;
            out = tag.in(bytes);
        }
        return found;
    }

    // Direct definitions and every named asset, including imports that have
    // no local definition or class.
    bool highest_character(u16 &highest) const {
        highest = 0;
        for (const Tag &tag : tags) {
            Slice table = tag.in(bytes);
            switch (tag.code) {
            case SYMBOL_CLASS:
            case EXPORT_ASSETS:
                break;
            case IMPORT_ASSETS:
            case IMPORT_ASSETS_2: {
                // A NUL-terminated URL; ImportAssets2 has two reserved bytes
                // between it and the count.
                size_t start;
                if (!table.find_nul(start))
                    return false;
                start += tag.code == IMPORT_ASSETS_2 ? 3 : 1;
                if (start > table.len)
                    return false;
                table = table.from(start);
                break;
            }
            default: {
                bool defines = false;
                for (u16 code : DEFINES_CHARACTER)
                    defines |= code == tag.code;
                u16 id;
                if (defines) {
                    if (!table.u16_at(0, id))
                        return false;
                    highest = max_of(highest, id);
                }
                continue;
            }
            }
            if (!character_names(table, [&](u16 id, Slice) { highest = max_of(highest, id); }))
                return false;
        }
        return true;
    }
};

extern "C" {

uint32_t larp_gfx_names_movie(const uint8_t header[8], size_t len) {
    const u32 length = u32(header[4]) | u32(header[5]) << 8 | u32(header[6]) << 16 |
                       u32(header[7]) << 24;
    return header[0] == 'G' && header[1] == 'F' && header[2] == 'X' && length == len;
}

LarpMovie *larp_gfx_parse(const uint8_t *bytes, size_t len) {
    if (len < 9 || !larp_gfx_names_movie(bytes, len))
        return nullptr;
    auto *movie = new (std::nothrow) LarpMovie;
    if (!movie)
        std::abort();
    movie->bytes = {bytes, len};
    // The frame rectangle: a 5-bit field width, then four fields; the frame
    // rate and the frame count follow it.
    const size_t field = bytes[8] >> 3;
    movie->first = 8 + (5 + 4 * field + 7) / 8 + 4;
    if (!read_tags(movie->bytes, movie->first, movie->tags)) {
        delete movie;
        return nullptr;
    }
    u32 *by_id = nullptr;
    for (const Tag &tag : movie->tags) {
        u16 id;
        if (tag.code != DEFINE_SHAPE_3 || !tag.in(movie->bytes).u16_at(0, id))
            continue;
        if (!by_id && !(by_id = static_cast<u32 *>(std::calloc(65536, sizeof(u32)))))
            std::abort();
        ++by_id[id];
    }
    for (u32 id = 0; by_id && id < 65536; ++id)
        if (by_id[id])
            movie->counts.push({id, by_id[id]});
    std::free(by_id);
    return movie;
}

void larp_gfx_free(LarpMovie *movie) { delete movie; }

void larp_gfx_shape_counts(const LarpMovie *movie, LarpBuf *out) {
    Vec<LarpShapeCount> copy;
    copy.extend(movie->counts.data(), movie->counts.size());
    *out = copy.release();
}

uint32_t larp_gfx_shape_look(const LarpMovie *movie, uint32_t id, LarpLook *out) {
    Slice body;
    return movie->count_of(id) == 1 && movie->defined(DEFINE_SHAPE_3, u16(id), body) &&
           read_look(body.from(2), *out);
}

uint32_t larp_gfx_defines_buttons(const LarpMovie *movie) {
    for (const Tag &tag : movie->tags)
        if (tag.code == DEFINE_BUTTON || tag.code == DEFINE_BUTTON_2)
            return 1;
    return 0;
}

uint32_t larp_gfx_timeline(const LarpMovie *movie, LarpBuf *out) {
    Vec<LarpPlacement> found;
    if (!read_placements(movie->bytes, movie->tags, found))
        return 0;
    *out = found.release();
    return 1;
}

uint32_t larp_gfx_sprites(const LarpMovie *movie, LarpBuf *sprites, LarpBuf *placements) {
    Vec<LarpSprite> found;
    Vec<LarpPlacement> all;
    for (const Tag &tag : movie->tags) {
        if (tag.code != DEFINE_SPRITE)
            continue;
        // An id, a frame count, then tags of its own.
        const Slice body = tag.in(movie->bytes);
        const size_t before = all.size();
        Vec<Tag> own;
        u16 id;
        if (!read_tags(body, 4, own) || !body.u16_at(0, id) || !read_placements(body, own, all))
            return 0;
        found.push({id, u32(all.size() - before)});
    }
    *sprites = found.release();
    *placements = all.release();
    return 1;
}

uint32_t larp_gfx_classes(const LarpMovie *movie, LarpBuf *out) {
    Vec<LarpClass> found;
    for (const Tag &tag : movie->tags) {
        if (tag.code != SYMBOL_CLASS)
            continue;
        const bool whole = character_names(tag.in(movie->bytes), [&](u16 id, Slice name) {
            found.push({size_t(name.p - movie->bytes.p), name.len, id});
        });
        if (!whole)
            return 0;
    }
    *out = found.release();
    return 1;
}

uint32_t larp_gfx_replace_shapes(const LarpMovie *movie, const LarpShapeBody *bodies, size_t count,
                                 LarpBuf *result) {
    for (size_t i = 0; i < count; ++i) {
        if (movie->count_of(bodies[i].id) != 1 || bodies[i].len > UINT32_MAX)
            return 0;
        for (size_t k = 0; k < i; ++k)
            if (bodies[k].id == bodies[i].id)
                return 0;
    }
    Bytes out;
    out.reserve(movie->bytes.len);
    out.extend(movie->bytes.p, movie->first);
    for (const Tag &tag : movie->tags) {
        const LarpShapeBody *body = nullptr;
        u16 id;
        if (tag.code == DEFINE_SHAPE_3 && tag.in(movie->bytes).u16_at(0, id))
            for (size_t i = 0; i < count && !body; ++i)
                if (bodies[i].id == id)
                    body = &bodies[i];
        if (body) {
            put16(out, u32(DEFINE_SHAPE_3) << 6 | LONG_TAG);
            put32(out, u32(body->len));
            out.extend(body->bytes, body->len);
        } else {
            out.extend(movie->bytes.p + tag.start, tag.end - tag.start);
        }
    }
    if (!fix_length(out))
        return 0;
    *result = out.release();
    return 1;
}

uint32_t larp_gfx_with_sprite_copies(const LarpMovie *movie, const LarpSpriteCopy *copies,
                                     size_t count, const uint8_t *abc, size_t abc_len,
                                     LarpBuf *result) {
    u16 next;
    if (count > UINT16_MAX || !movie->highest_character(next) || next == UINT16_MAX)
        return 0;
    ++next;
    const auto take = [&](u16 &id) {
        id = next;
        return next != UINT16_MAX && ++next;
    };
    struct Renamed {
        u16 from, to;
    };
    Bytes added, table;
    put16(table, u32(count));
    for (size_t i = 0; i < count; ++i) {
        const LarpSpriteCopy &copy = copies[i];
        Slice body;
        if (!copy.from->defined(DEFINE_SPRITE, u16(copy.sprite), body))
            return 0;
        Bytes sprite;
        sprite.extend(body.p, body.len);
        Vec<Tag> own;
        Vec<Renamed> renamed;
        if (!read_tags(body, 4, own))
            return 0;
        for (const Tag &tag : own) {
            const Slice placed = tag.in(body);
            size_t offset = 0;
            switch (tag.code) {
            case PLACE_OBJECT:
                break;
            case PLACE_OBJECT_2:
                if (placed.len == 0)
                    return 0;
                if (!(placed.p[0] & PLACE_NAMES_CHARACTER))
                    continue;
                offset = 3;
                break;
            case PLACE_OBJECT_3:
            case DEFINE_BUTTON:
            case DEFINE_BUTTON_2:
                return 0;
            default:
                continue;
            }
            u16 shape, to = 0;
            if (!placed.u16_at(offset, shape))
                return 0;
            bool known = false;
            for (const Renamed &r : renamed)
                if (r.from == shape) {
                    to = r.to;
                    known = true;
                }
            if (!known) {
                Slice from;
                if (!copy.from->defined(DEFINE_SHAPE_3, shape, from) || !take(to))
                    return 0;
                Bytes copied;
                copied.extend(from.p, from.len);
                copied[0] = u8(to);
                copied[1] = u8(to >> 8);
                if (!put_tag(added, DEFINE_SHAPE_3, copied.data(), copied.size()))
                    return 0;
                renamed.push({shape, to});
            }
            sprite[tag.body + offset] = u8(to);
            sprite[tag.body + offset + 1] = u8(to >> 8);
        }
        u16 id;
        size_t nul;
        if (!take(id) || Slice{copy.name, copy.name_len}.find_nul(nul))
            return 0;
        sprite[0] = u8(id);
        sprite[1] = u8(id >> 8);
        if (!put_tag(added, DEFINE_SPRITE, sprite.data(), sprite.size()))
            return 0;
        put16(table, id);
        table.extend(copy.name, copy.name_len);
        table.push(0);
    }
    if (!put_tag(added, EXPORT_ASSETS, table.data(), table.size()) ||
        !put_tag(added, DO_ABC, abc, abc_len) ||
        !put_tag(added, SYMBOL_CLASS, table.data(), table.size()))
        return 0;

    // Before the first frame ends; a movie of one frame may not say so.
    const Tag *before = nullptr;
    for (const Tag &tag : movie->tags) {
        if (tag.code == SHOW_FRAME) {
            before = &tag;
            break;
        }
        if (tag.code == END)
            before = &tag;
    }
    if (!before)
        return 0;
    Bytes out;
    out.reserve(movie->bytes.len + added.size());
    out.extend(movie->bytes.p, before->start);
    out.extend(added.data(), added.size());
    out.extend(movie->bytes.p + before->start, movie->bytes.len - before->start);
    if (!fix_length(out))
        return 0;
    *result = out.release();
    return 1;
}

uint32_t larp_gfx_shape(uint32_t id, const uint8_t rgba[4], const LarpContour *contours,
                        size_t count, LarpBuf *out) {
    i32 bounds[4] = {0, 0, 0, 0};
    bool any = false;
    const auto cover = [&](LarpPoint p) {
        if (!any) {
            bounds[0] = bounds[1] = p.x;
            bounds[2] = bounds[3] = p.y;
            any = true;
        }
        bounds[0] = min_of(bounds[0], p.x);
        bounds[1] = max_of(bounds[1], p.x);
        bounds[2] = min_of(bounds[2], p.y);
        bounds[3] = max_of(bounds[3], p.y);
    };
    for (size_t i = 0; i < count; ++i) {
        const LarpContour &c = contours[i];
        if (c.count == 0 || c.edges[c.count - 1].to.x != c.start.x ||
            c.edges[c.count - 1].to.y != c.start.y)
            return 0;
        cover(c.start);
        for (size_t k = 0; k < c.count; ++k) {
            if (c.edges[k].curve)
                cover(c.edges[k].control);
            cover(c.edges[k].to);
        }
    }
    BitWriter bits;
    put16(bits.bytes, id);
    const u32 wide = field_bits(bounds, 4);
    if (wide > WIDEST_FIELD_BITS)
        return 0;
    bits.put(wide, 5);
    for (i32 value : bounds)
        bits.put(u32(value), wide);
    // Byte-aligned from here: one solid fill style, no line styles, then one
    // fill-index bit and no line-index bits.
    bits.free = 0;
    const u8 styles[] = {1, 0, rgba[0], rgba[1], rgba[2], rgba[3], 0, 0x10};
    bits.bytes.extend(styles, sizeof styles);
    for (size_t i = 0; i < count; ++i) {
        const LarpContour &c = contours[i];
        bits.put(0, 1);
        bits.put(i == 0 ? FILL_STYLE_0 | MOVE_TO : MOVE_TO, 5);
        const i32 start[2] = {c.start.x, c.start.y};
        const u32 n = field_bits(start, 2);
        bits.put(n, 5);
        bits.put(u32(start[0]), n);
        bits.put(u32(start[1]), n);
        if (i == 0)
            bits.put(1, 1);
        LarpPoint at = c.start;
        for (size_t k = 0; k < c.count; ++k) {
            const LarpEdge &edge = c.edges[k];
            i32 d[4];
            const size_t fields = edge.curve ? 4 : 2;
            if (edge.curve) {
                if (!delta(at, edge.control, d) || !delta(edge.control, edge.to, d + 2))
                    return 0;
            } else {
                if (!delta(at, edge.to, d))
                    return 0;
                if (d[0] == 0 && d[1] == 0)
                    continue;
            }
            const u32 w = max_of(field_bits(d, fields), 2u);
            if (w > WIDEST_EDGE_BITS)
                return 0;
            // An edge record: straight or curved, the deltas' width less
            // two, and for a straight edge its general form (both deltas).
            bits.put(edge.curve ? 2 : 3, 2);
            bits.put(w - 2, 4);
            if (!edge.curve)
                bits.put(1, 1);
            for (size_t f = 0; f < fields; ++f)
                bits.put(u32(d[f]), w);
            at = edge.to;
        }
    }
    bits.put(0, 6); // the end record: a non-edge record with no flags
    *out = bits.bytes.release();
    return 1;
}

} // extern "C"
