// A small writer of AS3 bytecode (ABC, as a DoABC tag of a UI movie carries
// it): classes with slots, methods and constructors. See ../src/abc.rs.
#include <new>

#include "common.hpp"

using namespace larp;

namespace {

struct Span {
    size_t at, len;
};

struct Name {
    u32 space, name;
};

struct Method {
    u32 parameters, max_stack, locals, init_scope, max_scope;
    Span code;
};

struct Class {
    u32 name, base, constructor, class_init;
    Span ancestry, slots; // in Abc::words
    Span methods;         // in Abc::words, name and method in turn
};

void u30(Bytes &out, u32 value) {
    u8 b[5];
    out.extend(b, larp_abc_put_u30(value, b));
}

} // namespace

struct LarpAbc {
    Bytes text, code;
    Vec<Span> strings;
    Vec<u32> namespaces, words;
    Vec<Name> multinames;
    Vec<Method> methods;
    Vec<Class> classes;

    // Pool entry 0 is implied, so indices start at 1.
    u32 string(const u8 *p, size_t n) {
        for (size_t i = 0; i < strings.size(); ++i)
            if (strings[i].len == n && (n == 0 || !std::memcmp(text.data() + strings[i].at, p, n)))
                return u32(i) + 1;
        strings.push({text.size(), n});
        text.extend(p, n);
        return u32(strings.size());
    }

    u32 space(u32 name) {
        for (size_t i = 0; i < namespaces.size(); ++i)
            if (namespaces[i] == name)
                return u32(i) + 1;
        namespaces.push(name);
        return u32(namespaces.size());
    }

    u32 qname(const u8 *package, size_t package_len, const u8 *name, size_t name_len) {
        const u32 p = string(package, package_len);
        const u32 n = string(name, name_len);
        const u32 s = space(p);
        for (size_t i = 0; i < multinames.size(); ++i)
            if (multinames[i].space == s && multinames[i].name == n)
                return u32(i) + 1;
        multinames.push({s, n});
        return u32(multinames.size());
    }

    u32 method(const LarpAbcBody &b, u32 init_scope, u32 max_scope) {
        const Span at{code.size(), b.code_len};
        code.extend(b.code, b.code_len);
        methods.push({b.parameters, b.max_stack, b.locals, init_scope, max_scope, at});
        return u32(methods.size()) - 1;
    }

    Span keep(const u32 *from, size_t n) {
        const Span at{words.size(), n};
        words.extend(from, n);
        return at;
    }
};

extern "C" {

void larp_buf_free(LarpBuf buf) { std::free(buf.data); }

size_t larp_abc_put_u30(uint32_t value, uint8_t out[5]) {
    size_t n = 0;
    for (; value > 0x7F; value >>= 7)
        out[n++] = u8(value) | 0x80;
    out[n++] = u8(value);
    return n;
}

LarpAbc *larp_abc_new(void) {
    auto *abc = new (std::nothrow) LarpAbc;
    if (!abc)
        std::abort();
    return abc;
}

void larp_abc_free(LarpAbc *abc) { delete abc; }

uint32_t larp_abc_string(LarpAbc *abc, const uint8_t *text, size_t len) {
    return abc->string(text, len);
}

uint32_t larp_abc_qname(LarpAbc *abc, const uint8_t *package, size_t package_len,
                        const uint8_t *name, size_t name_len) {
    return abc->qname(package, package_len, name, name_len);
}

uint32_t larp_abc_class_name(LarpAbc *abc, const uint8_t *full, size_t len) {
    for (size_t dot = len; dot-- > 0;)
        if (full[dot] == '.')
            return abc->qname(full, dot, full + dot + 1, len - dot - 1);
    return 0;
}

uint32_t larp_abc_class(LarpAbc *abc, uint32_t name, const uint32_t *ancestry, size_t ancestors,
                        const LarpAbcBody *constructor, const uint32_t *slots, size_t slot_count,
                        const LarpAbcMethod *methods, size_t method_count) {
    if (ancestors == 0)
        return 0;
    const u32 depth = u32(ancestors);
    Class c{};
    c.name = name;
    c.base = ancestry[ancestors - 1];
    // The class initialiser does nothing: getlocal0, pushscope, returnvoid.
    const u8 nothing[] = {0xD0, 0x30, 0x47};
    c.class_init = abc->method({0, 1, 1, nothing, sizeof nothing}, depth + 2, depth + 3);
    c.constructor = abc->method(*constructor, depth + 3, depth + 4);
    c.ancestry = abc->keep(ancestry, ancestors);
    c.slots = abc->keep(slots, slot_count);
    c.methods = {abc->words.size(), method_count};
    for (size_t i = 0; i < method_count; ++i) {
        abc->words.push(methods[i].name);
        abc->words.push(abc->method(methods[i].body, depth + 3, depth + 4));
    }
    abc->classes.push(c);
    return 1;
}

void larp_abc_write(LarpAbc *abc, LarpBuf *result) {
    // The scripts are methods too: made before the pool is written.
    const size_t first_script = abc->methods.size();
    for (size_t index = 0; index < abc->classes.size(); ++index) {
        const Class &c = abc->classes[index];
        const u32 *ancestry = abc->words.data() + c.ancestry.at;
        Bytes code;
        code.push(0xD0); // getlocal0
        code.push(0x30); // pushscope
        code.push(0x5D); // findpropstrict
        u30(code, c.name);
        for (size_t i = 0; i < c.ancestry.len; ++i) {
            code.push(0x60); // getlex
            u30(code, ancestry[i]);
            code.push(0x30);
        }
        code.push(0x60);
        u30(code, c.base);
        code.push(0x58); // newclass
        u30(code, u32(index));
        code.fill(0x1D, c.ancestry.len); // popscope
        code.push(0x68);                 // initproperty
        u30(code, c.name);
        code.push(0x47); // returnvoid
        // It pushes the global object and each ancestor.
        abc->method({0, 2, 1, code.data(), code.size()}, 1, u32(c.ancestry.len) + 2);
    }

    Bytes out;
    put32(out, 1); // lazily initialised
    out.push(0);   // unnamed
    put16(out, 16);
    put16(out, 46);
    out.fill(0, 3); // no ints, uints or doubles
    u30(out, u32(abc->strings.size()) + 1);
    for (const Span &s : abc->strings) {
        u30(out, u32(s.len));
        out.extend(abc->text.data() + s.at, s.len);
    }
    u30(out, u32(abc->namespaces.size()) + 1);
    for (u32 name : abc->namespaces) {
        out.push(0x16);
        u30(out, name);
    }
    out.push(0); // no namespace sets
    u30(out, u32(abc->multinames.size()) + 1);
    for (const Name &n : abc->multinames) {
        out.push(0x07);
        u30(out, n.space);
        u30(out, n.name);
    }
    u30(out, u32(abc->methods.size()));
    for (const Method &m : abc->methods) {
        // Untyped parameters and return, no name, no flags.
        u30(out, m.parameters);
        out.push(0);
        out.fill(0, m.parameters);
        out.fill(0, 2);
    }
    out.push(0); // no metadata
    u30(out, u32(abc->classes.size()));
    for (const Class &c : abc->classes) {
        u30(out, c.name);
        u30(out, c.base);
        out.push(1); // sealed
        out.push(0); // no interfaces
        u30(out, c.constructor);
        u30(out, u32(c.slots.len + c.methods.len));
        for (size_t i = 0; i < c.slots.len; ++i) {
            // A slot of no type and no value, numbered by the VM.
            u30(out, abc->words[c.slots.at + i]);
            out.fill(0, 4);
        }
        for (size_t i = 0; i < c.methods.len; ++i) {
            u30(out, abc->words[c.methods.at + 2 * i]);
            out.push(1);
            out.push(0);
            u30(out, abc->words[c.methods.at + 2 * i + 1]);
        }
    }
    for (const Class &c : abc->classes) {
        u30(out, c.class_init);
        out.push(0);
    }
    u30(out, u32(abc->classes.size()));
    for (size_t i = 0; i < abc->classes.size(); ++i) {
        u30(out, u32(first_script + i));
        out.push(1); // one class trait, in slot 1
        u30(out, abc->classes[i].name);
        out.push(4);
        out.push(1);
        u30(out, u32(i));
    }
    u30(out, u32(abc->methods.size()));
    for (size_t i = 0; i < abc->methods.size(); ++i) {
        const Method &m = abc->methods[i];
        u30(out, u32(i));
        u30(out, m.max_stack);
        u30(out, m.locals);
        u30(out, m.init_scope);
        u30(out, m.max_scope);
        u30(out, u32(m.code.len));
        out.extend(abc->code.data() + m.code.at, m.code.len);
        out.fill(0, 2); // no exceptions, no traits
    }
    *result = out.release();
}

} // extern "C"
