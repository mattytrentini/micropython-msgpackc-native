/*
 * This file is part of msgpackc, a MessagePack module for MicroPython.
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 Carlos Tangerino
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

// msgpackc: MessagePack (https://msgpack.org) for MicroPython, written in C.
//
// The Python API and its behaviour follow Peter Hinch's pure-Python umsgpack
// (https://github.com/peterhinch/micropython-msgpack), itself a port of Vanya
// Sergeev's u-msgpack-python. Same functions, options, exceptions and
// ext_serializable decorator, and byte-for-byte identical output, so one can
// replace the other. The encoder started as the msgpack accelerator of the
// coIoTe firmware.
// Ported from Tangerino/micropython-msgpackc v1.0.0 to the native .mpy ABI.
//
// Design notes:
// - The encoder writes into a single growable buffer. The native API needs a
//   copy to return bytes, but native streams can be written from that buffer.
// - The decoder borrows immutable input, or reads a stream exactly as needed.
//   Writable payloads are copied before constructing a Python object.
// - The extension registry lives in sys.modules and is discarded at soft reset.
// - Every length taken from the input is checked against the data really
//   available before it is used, so corrupt or hostile input raises an
//   exception instead of reading out of bounds or allocating huge buffers.

#include <stdint.h>
#include <string.h>

#include "native_runtime.h"

void msgpackc_register_unpacker(void);

// Maximum nesting of arrays and maps, for both packing and unpacking.
// The native API does not export the firmware's C stack check.
#ifndef MSGPACKC_MAX_DEPTH
#define MSGPACKC_MAX_DEPTH (32)
#endif

/******************************************************************************/
// Exceptions: the same hierarchy as umsgpack.

mp_obj_full_type_t msgpackc_pack_exception, msgpackc_unpack_exception;
mp_obj_full_type_t msgpackc_unsupported_exception, msgpackc_insufficient_exception;
mp_obj_full_type_t msgpackc_invalid_string_exception, msgpackc_reserved_exception;
mp_obj_full_type_t msgpackc_unhashable_exception, msgpackc_duplicate_exception;

#define mp_type_msgpackc_PackException (*(mp_obj_type_t *)&msgpackc_pack_exception)
#define mp_type_msgpackc_UnpackException (*(mp_obj_type_t *)&msgpackc_unpack_exception)
#define mp_type_msgpackc_UnsupportedTypeException (*(mp_obj_type_t *)&msgpackc_unsupported_exception)
#define mp_type_msgpackc_InsufficientDataException (*(mp_obj_type_t *)&msgpackc_insufficient_exception)
#define mp_type_msgpackc_InvalidStringException (*(mp_obj_type_t *)&msgpackc_invalid_string_exception)
#define mp_type_msgpackc_ReservedCodeException (*(mp_obj_type_t *)&msgpackc_reserved_exception)
#define mp_type_msgpackc_UnhashableKeyException (*(mp_obj_type_t *)&msgpackc_unhashable_exception)
#define mp_type_msgpackc_DuplicateKeyException (*(mp_obj_type_t *)&msgpackc_duplicate_exception)

static MP_NORETURN void raise_insufficient(void) {
    nlr_raise(MP_OBJ_FROM_PTR(&mp_type_msgpackc_InsufficientDataException));
}

MP_NORETURN void msgpackc_raise_reserved(void) {
    mp_raise_msg(&mp_type_msgpackc_ReservedCodeException, MP_ERROR_TEXT("got 0xc1"));
}

static MP_NORETURN void raise_depth(void) {
    mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("maximum recursion depth exceeded"));
}

static MP_NORETURN void raise_changed(void) {
    mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("container changed size during packing"));
}

// Raise exc_type with the message: prefix + str(obj) + suffix, the
// equivalent of an f-string in umsgpack.
static MP_NORETURN void raise_with_obj(const mp_obj_type_t *exc_type, const char *prefix,
    mp_obj_t obj, mp_print_kind_t kind, const char *suffix) {
    vstr_t vstr;
    mp_print_t print;
    vstr_init_print(&vstr, 32, &print);
    mp_print_str(&print, prefix);
    mp_obj_print_helper(&print, obj, kind);
    mp_print_str(&print, suffix);
    nlr_raise(mp_obj_new_exception_arg1(exc_type, mp_obj_new_str_from_vstr(&vstr)));
}

static MP_NORETURN void raise_unsupported_type(mp_obj_t obj) {
    raise_with_obj(&mp_type_msgpackc_UnsupportedTypeException, "",
        MP_OBJ_FROM_PTR(mp_obj_get_type(obj)), PRINT_STR, "");
}

static MP_NORETURN void raise_unsupported_msg(mp_rom_error_text_t msg) {
    mp_raise_msg(&mp_type_msgpackc_UnsupportedTypeException, msg);
}

// Lengths above 32 bits cannot be encoded. Only possible where size_t is
// wider than 32 bits; elsewhere the test would be "always false" (a warning).
static inline bool len_exceeds_u32(size_t n) {
    #if SIZE_MAX > 0xffffffff
    return n > 0xffffffff;
    #else
    (void)n;
    return false;
    #endif
}

/******************************************************************************/
// Ext type registry (the ext_serializable decorator).
//
// umsgpack keeps three dicts: custom {user class: ext_type},
// builtins {type: (packer class, ext_type)} and packers {ext_type: class}.
// They are kept here as attributes of a heap module "_msgpackc_ext" stored in
// sys.modules: no root pointers are needed, and a soft reset (which empties
// sys.modules) drops them together with the classes they refer to.

// Borrowed from the VM, which owns this dict for the lifetime of the module.
mp_obj_t msgpackc_sys_modules;

static bool dict_contains(mp_obj_t d, mp_obj_t key) {
    return mp_binary_op(MP_BINARY_OP_IN, key, d) == mp_const_true;
}

static mp_obj_t dict_lookup(mp_obj_t d, mp_obj_t key) {
    return dict_contains(d, key) ? mp_obj_subscr(d, key, MP_OBJ_SENTINEL) : MP_OBJ_NULL;
}

static mp_obj_t ext_registry(bool create) {
    mp_obj_t key = MP_OBJ_NEW_QSTR(MP_QSTR__msgpackc_ext);
    mp_obj_t mod = dict_lookup(msgpackc_sys_modules, key);
    if (mod != MP_OBJ_NULL && mp_obj_is_type(mod, &mp_type_module)) {
        return mod;
    }
    if (!create) {
        return MP_OBJ_NULL;
    }
    mp_obj_module_t *registry = mp_obj_malloc(mp_obj_module_t, &mp_type_module);
    mp_obj_t globals = mp_obj_new_dict(4);
    registry->globals = MP_OBJ_TO_PTR(globals);
    mp_obj_dict_store(globals, MP_OBJ_NEW_QSTR(MP_QSTR___name__), key);
    mp_obj_dict_store(globals, MP_OBJ_NEW_QSTR(MP_QSTR_custom), mp_obj_new_dict(0));
    mp_obj_dict_store(globals, MP_OBJ_NEW_QSTR(MP_QSTR_builtins), mp_obj_new_dict(0));
    mp_obj_dict_store(globals, MP_OBJ_NEW_QSTR(MP_QSTR_packers), mp_obj_new_dict(0));
    mod = MP_OBJ_FROM_PTR(registry);
    mp_obj_dict_store(msgpackc_sys_modules, key, mod);
    return mod;
}

static mp_obj_t ext_dict(mp_obj_t reg, qstr name) {
    mp_obj_module_t *registry = MP_OBJ_TO_PTR(reg);
    mp_obj_t d = mp_obj_subscr(MP_OBJ_FROM_PTR(registry->globals), MP_OBJ_NEW_QSTR(name), MP_OBJ_SENTINEL);
    if (!mp_obj_is_dict_or_ordereddict(d)) {
        mp_raise_TypeError(MP_ERROR_TEXT("_msgpackc_ext registry damaged"));
    }
    return d;
}

// Keep the dict object (not just a pointer to its map) rooted during callbacks.
static mp_obj_t ext_nonempty_dict(mp_obj_t reg, qstr name) {
    if (reg == MP_OBJ_NULL) {
        return MP_OBJ_NULL;
    }
    mp_obj_t d = ext_dict(reg, name);
    return mp_obj_dict_get_map(d)->used ? d : MP_OBJ_NULL;
}

// The dicts built from **options, handed to the ext packb/unpackb methods.
static mp_obj_t options_dict(mp_obj_t *options, mp_map_t *kw) {
    if (*options == MP_OBJ_NULL) {
        *options = mp_obj_new_dict(kw == NULL ? 0 : kw->used);
        if (kw != NULL) {
            for (size_t i = 0; i < kw->alloc; i++) {
                if (mp_map_slot_is_filled(kw, i)) {
                    mp_obj_dict_store(*options, kw->table[i].key, kw->table[i].value);
                }
            }
        }
    }
    return *options;
}

static mp_obj_t kw_get(mp_map_t *kw, qstr name) {
    if (kw == NULL || kw->used == 0) {
        return MP_OBJ_NULL;
    }
    mp_obj_t key = MP_OBJ_NEW_QSTR(name);
    for (size_t i = 0; i < kw->alloc; ++i) {
        if (mp_map_slot_is_filled(kw, i) && mp_obj_equal(kw->table[i].key, key)) {
            return kw->table[i].value;
        }
    }
    return MP_OBJ_NULL;
}

static bool kw_flag(mp_map_t *kw, qstr name) {
    mp_obj_t v = kw_get(kw, name);
    return v != MP_OBJ_NULL && mp_obj_is_true(v);
}

/******************************************************************************/
// Packing

enum {
    FPREC_SINGLE,
    FPREC_DOUBLE,
    FPREC_INVALID,
};

#if MICROPY_FLOAT_IMPL == MICROPY_FLOAT_IMPL_DOUBLE
#define FPREC_NATIVE FPREC_DOUBLE
#define MSGPACKC_FLOAT_PRECISION MP_QSTR_double
#else
#define FPREC_NATIVE FPREC_SINGLE
#define MSGPACKC_FLOAT_PRECISION MP_QSTR_single
#endif

typedef struct _packer_t {
    vstr_t vstr;
    mp_map_t *kw;         // **options of dumps/dump
    mp_obj_t options;     // the same as a dict, built on first use
    mp_obj_t builtins;    // registered built-in ext types, MP_OBJ_NULL if none
    mp_obj_t custom;      // registered user classes, MP_OBJ_NULL if none
    uint16_t depth;
    uint8_t fprec;
} packer_t;

static void pk_obj(packer_t *p, mp_obj_t o);

// The output buffer at least doubles when it grows, so packing is linear in
// the output size (vstr itself grows by a constant amount).
static MP_NOINLINE void pk_grow(vstr_t *vstr, size_t n) {
    size_t need = vstr->len + n;
    size_t alloc = vstr->alloc * 2;
    if (alloc < need) {
        alloc = need;
    }
    vstr->buf = m_renew(char, vstr->buf, vstr->alloc, alloc);
    vstr->alloc = alloc;
}

static inline byte *pk_reserve(packer_t *p, size_t n) {
    vstr_t *vstr = &p->vstr;
    if (vstr->alloc - vstr->len < n) {
        pk_grow(vstr, n);
    }
    byte *b = (byte *)vstr->buf + vstr->len;
    vstr->len += n;
    return b;
}

static inline void pk_byte(packer_t *p, byte b) {
    *pk_reserve(p, 1) = b;
}

static inline void put_be32(byte *b, uint32_t x, size_t n) {
    while (n--) {
        b[n] = (byte)x;
        x >>= 8;
    }
}

static void put_be64(byte *b, uint64_t x) {
    put_be32(b, (uint32_t)(x >> 32), 4);
    put_be32(b + 4, (uint32_t)x, 4);
}

// tag followed by n big-endian bytes of x, and room for extra payload bytes.
static byte *pk_hdr(packer_t *p, byte tag, uint32_t x, size_t n, size_t extra) {
    byte *b = pk_reserve(p, 1 + n + extra);
    b[0] = tag;
    put_be32(b + 1, x, n);
    return b + 1 + n;
}

static void pk_hdr64(packer_t *p, byte tag, uint64_t x) {
    byte *b = pk_reserve(p, 9);
    b[0] = tag;
    put_be64(b + 1, x);
}

static void pk_int64(packer_t *p, int64_t x) {
    if (x >= 0) {
        if (x < 0x80) {
            pk_byte(p, (byte)x);
        } else if (x < 0x100) {
            pk_hdr(p, 0xcc, (uint32_t)x, 1, 0);
        } else if (x < 0x10000) {
            pk_hdr(p, 0xcd, (uint32_t)x, 2, 0);
        } else if (x <= 0xffffffff) {
            pk_hdr(p, 0xce, (uint32_t)x, 4, 0);
        } else {
            pk_hdr64(p, 0xcf, (uint64_t)x);
        }
    } else {
        if (x >= -32) {
            pk_byte(p, (byte)x);
        } else if (x >= -128) {
            pk_hdr(p, 0xd0, (uint32_t)x, 1, 0);
        } else if (x >= -32768) {
            pk_hdr(p, 0xd1, (uint32_t)x, 2, 0);
        } else if (x >= -2147483647 - 1) {
            pk_hdr(p, 0xd2, (uint32_t)x, 4, 0);
        } else {
            pk_hdr64(p, 0xd3, (uint64_t)x);
        }
    }
}

// An int object that is not a small int.
static void pk_bigint(packer_t *p, mp_obj_t o) {
    // The native ABI exposes word-sized, truncating conversion, not MPZ.
    // Reconstruct the input and compare before encoding to reject overflow.
    uint64_t bits = mp_obj_get_int_truncated(o);
    bool negative = mp_binary_op(MP_BINARY_OP_LESS, o, MP_OBJ_NEW_SMALL_INT(0)) == mp_const_true;
    if (negative && bits <= INT64_MAX) {
        raise_unsupported_msg(MP_ERROR_TEXT("huge signed int"));
    }
    mp_obj_t candidate = negative ? mp_obj_new_int((int64_t)bits) : mp_obj_new_int_from_uint(bits);
    if (!mp_obj_equal(o, candidate)) {
        raise_unsupported_msg(negative ? MP_ERROR_TEXT("huge signed int") : MP_ERROR_TEXT("huge unsigned int"));
    }
    if (negative || bits <= INT64_MAX) {
        pk_int64(p, (int64_t)bits);
    } else {
        pk_hdr64(p, 0xcf, bits);
    }
}

static void pk_float(packer_t *p, mp_float_t f) {
    if (p->fprec == FPREC_DOUBLE) {
        double d = (double)f;
        uint64_t u;
        memcpy(&u, &d, sizeof(u));
        pk_hdr64(p, 0xcb, u);
    } else if (p->fprec == FPREC_SINGLE) {
        float s = (float)f;
        uint32_t u;
        memcpy(&u, &s, sizeof(u));
        pk_hdr(p, 0xca, u, 4, 0);
    } else {
        mp_raise_ValueError(MP_ERROR_TEXT("invalid float precision"));
    }
}

static void pk_str(packer_t *p, const byte *s, size_t len) {
    byte *b;
    if (len < 32) {
        b = pk_reserve(p, 1 + len);
        *b++ = 0xa0 | (byte)len;
    } else if (len < 0x100) {
        b = pk_hdr(p, 0xd9, len, 1, len);
    } else if (len < 0x10000) {
        b = pk_hdr(p, 0xda, len, 2, len);
    } else if (!len_exceeds_u32(len)) {
        b = pk_hdr(p, 0xdb, len, 4, len);
    } else {
        raise_unsupported_msg(MP_ERROR_TEXT("huge string"));
    }
    memcpy(b, s, len);
}

static void pk_bin(packer_t *p, mp_obj_t o) {
    mp_buffer_info_t bi;
    mp_get_buffer_raise(o, &bi, MP_BUFFER_READ);
    byte *b;
    if (bi.len < 0x100) {
        b = pk_hdr(p, 0xc4, bi.len, 1, bi.len);
    } else if (bi.len < 0x10000) {
        b = pk_hdr(p, 0xc5, bi.len, 2, bi.len);
    } else if (!len_exceeds_u32(bi.len)) {
        b = pk_hdr(p, 0xc6, bi.len, 4, bi.len);
    } else {
        raise_unsupported_msg(MP_ERROR_TEXT("huge binary string"));
    }
    size_t len = bi.len;
    if (len != 0) {
        // Output growth can collect garbage and execute Python finalizers.
        if (mp_obj_is_type(o, &mp_type_bytearray)) {
            mp_get_buffer_raise(o, &bi, MP_BUFFER_READ);
            if (bi.len != len) {
                raise_changed();
            }
        }
        memcpy(b, bi.buf, len);
    }
}

// Array (fix_base 0x90) and map (0x80) headers. umsgpack says "huge array"
// for both, and so do we.
static void pk_container_hdr(packer_t *p, size_t len, byte fix_base, byte tag16) {
    if (len < 16) {
        pk_byte(p, fix_base | (byte)len);
    } else if (len < 0x10000) {
        pk_hdr(p, tag16, len, 2, 0);
    } else if (!len_exceeds_u32(len)) {
        pk_hdr(p, tag16 + 1, len, 4, 0);
    } else {
        raise_unsupported_msg(MP_ERROR_TEXT("huge array"));
    }
}

static void pk_enter(packer_t *p) {
    if (++p->depth > MSGPACKC_MAX_DEPTH) {
        raise_depth();
    }
}

static void pk_tuple(packer_t *p, mp_obj_tuple_t *t) {
    pk_container_hdr(p, t->len, 0x90, 0xdc);
    pk_enter(p);
    for (size_t i = 0; i < t->len; i++) {
        pk_obj(p, t->items[i]);
    }
    p->depth--;
}

// The list may change under us only if an ext packer (Python code) changes it.
// Items are re-read on every iteration and a size change is an error: the
// header already written would no longer match.
static void pk_list(packer_t *p, mp_obj_list_t *l) {
    size_t n = l->len;
    pk_container_hdr(p, n, 0x90, 0xdc);
    pk_enter(p);
    for (size_t i = 0; i < n; i++) {
        if (l->len != n) {
            raise_changed();
        }
        pk_obj(p, l->items[i]);
    }
    if (l->len != n) {
        raise_changed();
    }
    p->depth--;
}

// Same order as `for k, v in d.items()`: the slots of the table in order.
static void pk_map(packer_t *p, mp_obj_t d) {
    mp_map_t *map = mp_obj_dict_get_map(d);
    size_t n = map->used;
    pk_container_hdr(p, n, 0x80, 0xde);
    pk_enter(p);
    size_t done = 0;
    for (size_t i = 0; i < map->alloc; i++) {
        if (mp_map_slot_is_filled(map, i)) {
            if (done++ == n) {
                raise_changed();
            }
            mp_obj_t value = map->table[i].value;
            pk_obj(p, map->table[i].key);
            pk_obj(p, value);
        }
    }
    if (done != n || map->used != n) {
        raise_changed();
    }
    p->depth--;
}

// Ext header followed by the bytes returned by a packb() method.
static void pk_ext(packer_t *p, mp_obj_t ext_type, mp_obj_t data) {
    byte type = (byte)mp_obj_get_int(ext_type);
    mp_buffer_info_t bi;
    mp_get_buffer_raise(data, &bi, MP_BUFFER_READ);
    size_t len = bi.len;
    byte *b;
    if (len == 1 || len == 2 || len == 4 || len == 8 || len == 16) {
        static const byte fixext[17] = {
            [1] = 0xd4, [2] = 0xd5, [4] = 0xd6, [8] = 0xd7, [16] = 0xd8,
        };
        b = pk_reserve(p, 2 + len);
        b[0] = fixext[len];
        b[1] = type;
        b += 2;
    } else if (len < 0x100) {
        b = pk_hdr(p, 0xc7, len, 1, 1 + len);
        *b++ = type;
    } else if (len < 0x10000) {
        b = pk_hdr(p, 0xc8, len, 2, 1 + len);
        *b++ = type;
    } else if (!len_exceeds_u32(len)) {
        b = pk_hdr(p, 0xc9, len, 4, 1 + len);
        *b++ = type;
    } else {
        raise_unsupported_msg(MP_ERROR_TEXT("huge ext data"));
    }
    if (len != 0) {
        if (!mp_obj_is_type(data, &mp_type_bytes)) {
            mp_get_buffer_raise(data, &bi, MP_BUFFER_READ);
            if (bi.len != len) {
                raise_changed();
            }
        }
        memcpy(b, bi.buf, len);
    }
}

static inline bool is_instance(mp_obj_t o, mp_obj_t type) {
    return mp_obj_is_subclass_fast(MP_OBJ_FROM_PTR(mp_obj_get_type(o)), type);
}

// A registered built-in type (e.g. complex, set, tuple) has priority over the
// native encodings, as in umsgpack. Returns false if o has no ext packer.
static bool pk_builtin_ext(packer_t *p, mp_obj_t o) {
    mp_map_t *map = mp_obj_dict_get_map(p->builtins);
    for (size_t i = 0; i < map->alloc; i++) {
        if (!mp_map_slot_is_filled(map, i) || !is_instance(o, map->table[i].key)) {
            continue;
        }
        // value is (packer class, ext_type)
        size_t n;
        mp_obj_t *pair;
        mp_obj_get_array(map->table[i].value, &n, &pair);
        if (n != 2) {
            mp_raise_TypeError(MP_ERROR_TEXT("_msgpackc_ext registry damaged"));
        }
        mp_obj_t ext_type = pair[1];
        mp_obj_t dest[4];
        mp_load_method_maybe(pair[0], MP_QSTR_packb, dest);
        if (dest[0] == MP_OBJ_NULL) {
            raise_with_obj(&mp_type_NotImplementedError, "Class ",
                MP_OBJ_FROM_PTR(mp_obj_get_type(o)), PRINT_REPR, " invalid packb()");
        }
        dest[2] = o;
        dest[3] = options_dict(&p->options, p->kw);
        pk_ext(p, ext_type, mp_call_method_n_kw(2, 0, dest));
        return true;
    }
    return false;
}

// Last chance: an instance of a class registered with @ext_serializable(n).
static void pk_custom_ext(packer_t *p, mp_obj_t o) {
    if (p->custom == MP_OBJ_NULL) {
        raise_unsupported_type(o);
    }
    mp_map_t *map = mp_obj_dict_get_map(p->custom);
    for (size_t i = 0; i < map->alloc; i++) {
        if (!mp_map_slot_is_filled(map, i) || !is_instance(o, map->table[i].key)) {
            continue;
        }
        mp_obj_t ext_type = map->table[i].value;
        mp_obj_t dest[2];
        mp_load_method_maybe(o, MP_QSTR_packb, dest);
        if (dest[0] == MP_OBJ_NULL) {
            break;
        }
        pk_ext(p, ext_type, mp_call_method_n_kw(0, 0, dest));
        return;
    }
    raise_unsupported_type(o);
}

// Instances of subclasses of the native types (and native subtypes such as
// namedtuple), in the order umsgpack tests them with isinstance().
static void pk_subclass(packer_t *p, mp_obj_t o, const mp_obj_type_t *type) {
    const mp_obj_type_t *const natives[] = {
        &mp_type_int,
        &mp_type_float,
        &mp_type_str, &mp_type_bytes,
        &mp_type_bytearray,
        &mp_type_list, &mp_type_tuple, &mp_type_dict,
    };
    for (size_t i = 0; i < MP_ARRAY_SIZE(natives); i++) {
        if (!mp_obj_is_subclass_fast(MP_OBJ_FROM_PTR(type), MP_OBJ_FROM_PTR(natives[i]))) {
            continue;
        }
        if (mp_obj_is_instance_type(type)) {
            // A Python subclass: pack the native object it wraps.
            mp_obj_t base = mp_obj_cast_to_native_base(o, MP_OBJ_FROM_PTR(natives[i]));
            if (base == MP_OBJ_NULL) {
                raise_unsupported_type(o);
            }
            pk_obj(p, base);
            return;
        }
        if (natives[i] == &mp_type_tuple) {
            // A native subtype with the tuple layout (namedtuple).
            pk_tuple(p, MP_OBJ_TO_PTR(o));
            return;
        }
        // Other native subtypes have an unknown layout: not packed natively.
        break;
    }
    pk_custom_ext(p, o);
}

static void pk_obj(packer_t *p, mp_obj_t o) {
    if (o == mp_const_none) {
        pk_byte(p, 0xc0);
        return;
    }
    if (p->builtins != MP_OBJ_NULL && pk_builtin_ext(p, o)) {
        return;
    }
    if (mp_obj_is_small_int(o)) {
        pk_int64(p, MP_OBJ_SMALL_INT_VALUE(o));
    } else if (mp_obj_is_qstr(o)) {
        size_t len;
        const byte *s = (const byte *)mp_obj_str_get_data(o, &len);
        pk_str(p, s, len);
    } else if (o == mp_const_false) {
        pk_byte(p, 0xc2);
    } else if (o == mp_const_true) {
        pk_byte(p, 0xc3);
    } else if (mp_obj_is_float(o)) {
        pk_float(p, mp_obj_float_get(o));
    } else {
        const mp_obj_type_t *type = mp_obj_get_type(o);
        if (type == &mp_type_str) {
            size_t len;
            const byte *s = (const byte *)mp_obj_str_get_data(o, &len);
            pk_str(p, s, len);
        } else if (type == &mp_type_dict || type == &mp_type_ordereddict) {
            pk_map(p, o);
        } else if (type == &mp_type_list) {
            pk_list(p, MP_OBJ_TO_PTR(o));
        } else if (type == &mp_type_tuple) {
            pk_tuple(p, MP_OBJ_TO_PTR(o));
        } else if (type == &mp_type_int) {
            pk_bigint(p, o);
        } else if (type == &mp_type_bytes || type == &mp_type_bytearray) {
            pk_bin(p, o);
        } else {
            pk_subclass(p, o, type);
        }
    }
}

static void packer_init(packer_t *p, mp_map_t *kw) {
    vstr_init(&p->vstr, 64);
    p->kw = kw;
    p->options = MP_OBJ_NULL;
    p->depth = 0;
    p->fprec = FPREC_NATIVE;
    mp_obj_t prec = kw_get(kw, MP_QSTR_force_float_precision);
    if (prec != MP_OBJ_NULL) {
        if (mp_obj_equal(prec, MP_OBJ_NEW_QSTR(MP_QSTR_double))) {
            p->fprec = FPREC_DOUBLE;
        } else if (mp_obj_equal(prec, MP_OBJ_NEW_QSTR(MP_QSTR_single))) {
            p->fprec = FPREC_SINGLE;
        } else {
            // Like umsgpack, only an error if a float is actually packed.
            p->fprec = FPREC_INVALID;
        }
    }
    mp_obj_t reg = ext_registry(false);
    p->builtins = ext_nonempty_dict(reg, MP_QSTR_builtins);
    p->custom = ext_nonempty_dict(reg, MP_QSTR_custom);
}

// dumps(obj, **options) -> bytes
static mp_obj_t msgpackc_dumps(size_t n_args, const mp_obj_t *args, mp_map_t *kw) {
    mp_arg_check_num(n_args, kw->used, 1, 1, true);
    packer_t p;
    packer_init(&p, kw);
    pk_obj(&p, args[0]);
    return mp_obj_new_bytes_from_vstr(&p.vstr);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(msgpackc_dumps_obj, 1, msgpackc_dumps);

// Look up fp.<meth> into dest. If it is the generic C stream method, fp is a
// native stream: return its protocol so data can be moved without method
// calls. Otherwise (Python file-like objects) return NULL and use dest.
// The protocol slot alone is not enough: other types use it for other
// protocols (machine.Pin, for instance).
static const mp_stream_p_t *native_stream(mp_obj_t fp, qstr meth, const void *generic, mp_obj_t *dest) {
    mp_load_method(fp, meth, dest);
    if (dest[0] == MP_OBJ_FROM_PTR(generic)) {
        return MP_OBJ_TYPE_GET_SLOT_OR_NULL(mp_obj_get_type(fp), protocol);
    }
    return NULL;
}

// dump(obj, fp, **options): pack, then write everything with a single write.
static mp_obj_t msgpackc_dump(size_t n_args, const mp_obj_t *args, mp_map_t *kw) {
    mp_arg_check_num(n_args, kw->used, 2, 2, true);
    packer_t p;
    packer_init(&p, kw);
    pk_obj(&p, args[0]);
    mp_obj_t fp = args[1];
    mp_obj_t dest[3];
    const mp_stream_p_t *sp = native_stream(fp, MP_QSTR_write, &mp_stream_write_obj, dest);
    if (sp != NULL && sp->write != NULL) {
        int err;
        mp_uint_t n = mp_stream_rw(fp, p.vstr.buf, p.vstr.len, &err, MP_STREAM_RW_WRITE);
        if (err != 0) {
            mp_raise_OSError(err);
        }
        if (n != p.vstr.len) {
            mp_raise_OSError(MP_EIO);
        }
        vstr_clear(&p.vstr);
    } else {
        dest[2] = mp_obj_new_bytes_from_vstr(&p.vstr);
        mp_call_method_n_kw(1, 0, dest);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(msgpackc_dump_obj, 2, msgpackc_dump);

/******************************************************************************/
// Unpacking

typedef struct _unpacker_t {
    // Buffer mode. Keep offsets, not pointers into an allocation that can move.
    size_t offset;
    size_t len;
    // A mutable source must be re-validated after Python callbacks.
    mp_obj_t src;
    const byte *base;
    // Stream mode (load): stream != MP_OBJ_NULL.
    mp_obj_t stream;
    const mp_stream_p_t *sp; // NULL: use the read method instead
    mp_obj_t read_meth[3];
    mp_obj_t packers;        // registered ext types, MP_OBJ_NULL if none
    mp_map_t *kw;            // **options, for the ext unpackb methods
    mp_obj_t options;
    uint16_t depth;
    bool use_tuple;
    bool use_ordered_dict;
    bool allow_invalid_utf8;
    bool copy_payload;
    byte hdr[8];
} unpacker_t;

static mp_obj_t up_obj(unpacker_t *u);
static void up_revalidate(unpacker_t *u);

static void up_stream_read(unpacker_t *u, byte *buf, size_t n) {
    if (u->sp != NULL) {
        int err;
        mp_uint_t got = mp_stream_rw(u->stream, buf, n, &err, MP_STREAM_RW_READ);
        if (err != 0) {
            mp_raise_OSError(err);
        }
        if (got != n) {
            raise_insufficient();
        }
        return;
    }
    // Any object with a read(n) method, called until it has supplied n bytes.
    while (n > 0) {
        u->read_meth[2] = MP_OBJ_NEW_SMALL_INT(n);
        mp_obj_t data = mp_call_method_n_kw(1, 0, u->read_meth);
        if (data == mp_const_none) {
            raise_insufficient();
        }
        mp_buffer_info_t bi;
        mp_get_buffer_raise(data, &bi, MP_BUFFER_READ);
        if (bi.len == 0) {
            raise_insufficient();
        }
        if (bi.len > n) {
            mp_raise_ValueError(MP_ERROR_TEXT("read() returned too much data"));
        }
        memcpy(buf, bi.buf, bi.len);
        buf += bi.len;
        n -= bi.len;
    }
}

// In stream mode this is only used for header reads of at most eight bytes.
static inline const byte *up_read(unpacker_t *u, size_t n) {
    if (u->stream == MP_OBJ_NULL) {
        if (n > u->len - u->offset) {
            raise_insufficient();
        }
        up_revalidate(u);
        const byte *b = u->base + u->offset;
        u->offset += n;
        return b;
    }
    up_stream_read(u, u->hdr, n);
    return u->hdr;
}

static uint32_t up_be(unpacker_t *u, size_t n) {
    const byte *b = up_read(u, n);
    uint32_t x = 0;
    while (n--) {
        x = (x << 8) | *b++;
    }
    return x;
}

static uint64_t up_be64(unpacker_t *u) {
    const byte *b = up_read(u, 8);
    uint64_t x = 0;
    for (size_t i = 0; i < 8; i++) {
        x = (x << 8) | b[i];
    }
    return x;
}

static bool up_owns_payload(const unpacker_t *u, size_t n) {
    return u->stream != MP_OBJ_NULL || (u->copy_payload && n != 0);
}

// Scratch is required for streams and for writable input: the Python
// constructor may allocate and run a GC finalizer that resizes that input.
static const byte *up_payload(unpacker_t *u, size_t n, vstr_t *vstr) {
    if (u->stream == MP_OBJ_NULL) {
        if (!up_owns_payload(u, n)) {
            return up_read(u, n);
        }
        if (n > u->len - u->offset) {
            raise_insufficient();
        }
        vstr_init(vstr, n);
        memcpy(vstr->buf, up_read(u, n), n);
        vstr->len = n;
        return (const byte *)vstr->buf;
    }
    // Only allocate for a chunk at a time as data arrives from the stream.
    vstr_init(vstr, n < 256 ? n : 256);
    while (vstr->len < n) {
        size_t chunk = n - vstr->len;
        size_t limit = vstr->len < 256 ? 256 : vstr->len;
        if (chunk > limit) {
            chunk = limit;
        }
        byte *b = (byte *)vstr_add_len(vstr, chunk);
        up_stream_read(u, b, chunk);
    }
    return (const byte *)vstr->buf;
}

static mp_obj_t up_new_bytes(unpacker_t *u, const byte *b, size_t n, vstr_t *vstr) {
    if (!up_owns_payload(u, n)) {
        return mp_obj_new_bytes(b, n);
    }
    return mp_obj_new_bytes_from_vstr(vstr);
}

static mp_obj_t up_bin(unpacker_t *u, size_t n) {
    vstr_t vstr;
    const byte *b = up_payload(u, n, &vstr);
    return up_new_bytes(u, b, n, &vstr);
}

static mp_obj_t up_str(unpacker_t *u, size_t n) {
    vstr_t vstr;
    const byte *s = up_payload(u, n, &vstr);
    if (!native_valid_utf8(s, n)) {
        if (u->allow_invalid_utf8) {
            return up_new_bytes(u, s, n, &vstr);
        }
        mp_raise_msg(&mp_type_msgpackc_InvalidStringException, MP_ERROR_TEXT("unpacked string is invalid utf-8"));
    }
    if (up_owns_payload(u, n)) {
        return mp_obj_new_str_from_vstr(&vstr);
    }
    return mp_obj_new_str((const char *)s, n);
}

// Python code (an ext unpackb, a __hash__ or __eq__ of a key) has run: if the
// source buffer is mutable it may have been resized or moved.
static void up_revalidate(unpacker_t *u) {
    if (u->src == MP_OBJ_NULL) {
        return;
    }
    mp_buffer_info_t bi;
    mp_get_buffer_raise(u->src, &bi, MP_BUFFER_READ);
    if (bi.len < u->len) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("buffer changed during unpacking"));
    }
    u->base = bi.buf;
}

static mp_obj_t up_ext(unpacker_t *u, size_t n) {
    mp_int_t ext_type = (int8_t)up_read(u, 1)[0];
    mp_obj_t data = up_bin(u, n);
    mp_obj_t cls = u->packers == MP_OBJ_NULL ? MP_OBJ_NULL
        : dict_lookup(u->packers, MP_OBJ_NEW_SMALL_INT(ext_type));
    if (cls == MP_OBJ_NULL) {
        vstr_t vstr;
        mp_print_t print;
        vstr_init_print(&vstr, 24, &print);
        mp_printf(&print, ext_type < 0 ? "ext_type: 0x-%X" : "ext_type: 0x%X",
            (unsigned int)(ext_type < 0 ? -ext_type : ext_type));
        nlr_raise(mp_obj_new_exception_arg1(&mp_type_msgpackc_UnsupportedTypeException,
            mp_obj_new_str_from_vstr(&vstr)));
    }
    mp_obj_t dest[4];
    mp_load_method_maybe(cls, MP_QSTR_unpackb, dest);
    if (dest[0] == MP_OBJ_NULL) {
        raise_with_obj(&mp_type_NotImplementedError, "Ext class ", cls, PRINT_REPR, " lacks unpackb()");
    }
    dest[2] = data;
    dest[3] = options_dict(&u->options, u->kw);
    mp_obj_t obj = mp_call_method_n_kw(2, 0, dest);
    up_revalidate(u);
    return obj;
}

static void up_enter(unpacker_t *u) {
    if (++u->depth > MSGPACKC_MAX_DEPTH) {
        raise_depth();
    }
}

// How many items can be preallocated for a container announcing n of them.
// Each item takes at least one byte, so in buffer mode a larger n cannot be
// genuine: allocate only what the data could hold and fail when it runs out.
static size_t up_prealloc(unpacker_t *u, size_t n) {
    size_t limit = u->stream == MP_OBJ_NULL ? u->len - u->offset : 64;
    return n < limit ? n : limit;
}

static mp_obj_t up_array(unpacker_t *u, size_t n) {
    up_enter(u);
    mp_obj_t res;
    if (up_prealloc(u, n) == n) {
        // The usual case: items go straight into a list or tuple of size n.
        mp_obj_t *items;
        if (u->use_tuple) {
            res = mp_obj_new_tuple(n, NULL);
            items = ((mp_obj_tuple_t *)MP_OBJ_TO_PTR(res))->items;
        } else {
            res = mp_obj_new_list(n, NULL);
            items = ((mp_obj_list_t *)MP_OBJ_TO_PTR(res))->items;
        }
        for (size_t i = 0; i < n; i++) {
            items[i] = up_obj(u);
        }
    } else {
        res = mp_obj_new_list(0, NULL);
        for (size_t i = 0; i < n; i++) {
            mp_obj_list_append(res, up_obj(u));
        }
        if (u->use_tuple) {
            mp_obj_list_t *l = MP_OBJ_TO_PTR(res);
            res = mp_obj_new_tuple(l->len, l->items);
        }
    }
    u->depth--;
    return res;
}

// A list used as a map key becomes a tuple, recursively (umsgpack's
// _deep_list_to_tuple).
static mp_obj_t list_to_tuple(mp_obj_t o, unsigned depth) {
    if (!mp_obj_is_type(o, &mp_type_list)) {
        return o;
    }
    if (depth >= MSGPACKC_MAX_DEPTH) {
        raise_depth();
    }
    mp_obj_list_t *l = MP_OBJ_TO_PTR(o);
    size_t n = l->len;
    mp_obj_tuple_t *t = MP_OBJ_TO_PTR(mp_obj_new_tuple(n, NULL));
    for (size_t i = 0; i < n; i++) {
        if (l->len != n) {
            mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("key changed size during unpacking"));
        }
        t->items[i] = list_to_tuple(l->items[i], depth + 1);
    }
    return MP_OBJ_FROM_PTR(t);
}

static bool key_is_simple(mp_obj_t k) {
    return mp_obj_is_small_int(k) || mp_obj_is_qstr(k) || mp_obj_is_float(k)
           || k == mp_const_none || k == mp_const_true || k == mp_const_false
           || mp_obj_is_exact_type(k, &mp_type_str) || mp_obj_is_exact_type(k, &mp_type_bytes)
           || mp_obj_is_exact_type(k, &mp_type_int);
}

static void up_check_hashable(unpacker_t *u, mp_obj_t k) {
    if (key_is_simple(k)) {
        return;
    }
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_unary_op(MP_UNARY_OP_HASH, k);
        nlr_pop();
    } else {
        raise_with_obj(&mp_type_msgpackc_UnhashableKeyException, "\"", k, PRINT_STR, "\"");
    }
    up_revalidate(u);
}

static mp_obj_t up_map(unpacker_t *u, size_t n) {
    up_enter(u);
    mp_obj_t d = mp_obj_new_dict(up_prealloc(u, n));
    if (u->use_ordered_dict) {
        mp_obj_dict_t *od = MP_OBJ_TO_PTR(d);
        od->base.type = &mp_type_ordereddict;
        od->map.is_ordered = 1;
    }
    for (size_t i = 0; i < n; i++) {
        mp_obj_t k = list_to_tuple(up_obj(u), 0);
        up_check_hashable(u, k);
        bool duplicate = dict_contains(d, k);
        up_revalidate(u);
        if (duplicate) {
            vstr_t vstr;
            mp_print_t print;
            vstr_init_print(&vstr, 32, &print);
            mp_print_str(&print, "\"");
            mp_obj_print_helper(&print, k, PRINT_STR);
            mp_print_str(&print, "\" (");
            mp_obj_print_helper(&print, MP_OBJ_FROM_PTR(mp_obj_get_type(k)), PRINT_STR);
            mp_print_str(&print, ")");
            nlr_raise(mp_obj_new_exception_arg1(&mp_type_msgpackc_DuplicateKeyException,
                mp_obj_new_str_from_vstr(&vstr)));
        }
        mp_obj_dict_store(d, k, up_obj(u));
        up_revalidate(u);
    }
    u->depth--;
    return d;
}

static mp_obj_t up_float32(unpacker_t *u) {
    uint32_t x = up_be(u, 4);
    float f;
    memcpy(&f, &x, sizeof(f));
    return mp_obj_new_float_from_f(f);
}

static mp_obj_t up_float64(unpacker_t *u) {
    uint64_t x = up_be64(u);
    double d;
    memcpy(&d, &x, sizeof(d));
    return mp_obj_new_float_from_d(d);
}

static mp_obj_t up_obj(unpacker_t *u) {
    byte ic = up_read(u, 1)[0];
    if (ic <= 0x7f) {
        return MP_OBJ_NEW_SMALL_INT(ic);
    }
    if (ic >= 0xe0) {
        return MP_OBJ_NEW_SMALL_INT((int8_t)ic);
    }
    if (ic <= 0x8f) {
        return up_map(u, ic & 0x0f);
    }
    if (ic <= 0x9f) {
        return up_array(u, ic & 0x0f);
    }
    if (ic <= 0xbf) {
        return up_str(u, ic & 0x1f);
    }
    switch (ic) {
        case 0xc0:
            return mp_const_none;
        case 0xc1:
            msgpackc_raise_reserved();
        case 0xc2:
            return mp_const_false;
        case 0xc3:
            return mp_const_true;
        case 0xc4:
            return up_bin(u, up_be(u, 1));
        case 0xc5:
            return up_bin(u, up_be(u, 2));
        case 0xc6:
            return up_bin(u, up_be(u, 4));
        case 0xc7:
            return up_ext(u, up_be(u, 1));
        case 0xc8:
            return up_ext(u, up_be(u, 2));
        case 0xc9:
            return up_ext(u, up_be(u, 4));
        case 0xca:
            return up_float32(u);
        case 0xcb:
            return up_float64(u);
        case 0xcc:
            return MP_OBJ_NEW_SMALL_INT(up_be(u, 1));
        case 0xcd:
            return MP_OBJ_NEW_SMALL_INT(up_be(u, 2));
        case 0xce:
            return mp_obj_new_int_from_uint(up_be(u, 4));
        case 0xcf:
            return mp_obj_new_int_from_ull(up_be64(u));
        case 0xd0:
            return MP_OBJ_NEW_SMALL_INT((int8_t)up_be(u, 1));
        case 0xd1:
            return MP_OBJ_NEW_SMALL_INT((int16_t)up_be(u, 2));
        case 0xd2:
            return mp_obj_new_int((int32_t)up_be(u, 4));
        case 0xd3:
            return mp_obj_new_int_from_ll((int64_t)up_be64(u));
        case 0xd4:
            return up_ext(u, 1);
        case 0xd5:
            return up_ext(u, 2);
        case 0xd6:
            return up_ext(u, 4);
        case 0xd7:
            return up_ext(u, 8);
        case 0xd8:
            return up_ext(u, 16);
        case 0xd9:
            return up_str(u, up_be(u, 1));
        case 0xda:
            return up_str(u, up_be(u, 2));
        case 0xdb:
            return up_str(u, up_be(u, 4));
        case 0xdc:
            return up_array(u, up_be(u, 2));
        case 0xdd:
            return up_array(u, up_be(u, 4));
        case 0xde:
            return up_map(u, up_be(u, 2));
        default: // 0xdf
            return up_map(u, up_be(u, 4));
    }
}

static void unpacker_init(unpacker_t *u, mp_map_t *kw) {
    u->src = MP_OBJ_NULL;
    u->copy_payload = false;
    u->stream = MP_OBJ_NULL;
    u->sp = NULL;
    u->kw = kw;
    u->options = MP_OBJ_NULL;
    u->depth = 0;
    u->use_tuple = kw_flag(kw, MP_QSTR_use_tuple);
    u->use_ordered_dict = kw_flag(kw, MP_QSTR_use_ordered_dict);
    u->allow_invalid_utf8 = kw_flag(kw, MP_QSTR_allow_invalid_utf8);
    u->packers = ext_nonempty_dict(ext_registry(false), MP_QSTR_packers);
}

static void unpacker_set_buffer(unpacker_t *u, mp_obj_t src, const byte *buf, size_t len) {
    u->base = buf;
    u->offset = 0;
    u->len = len;
    // bytes are immutable: no need to re-validate the buffer after callbacks.
    u->src = mp_obj_is_type(src, &mp_type_bytes) ? MP_OBJ_NULL : src;
    if (u->src != MP_OBJ_NULL) {
        mp_buffer_info_t writable;
        u->copy_payload = mp_get_buffer(u->src, &writable, MP_BUFFER_WRITE);
    }
}

// loads(data, **options): data is bytes, bytearray or any other read buffer
// except str. Trailing bytes after the first object are ignored (as umsgpack).
static mp_obj_t msgpackc_loads(size_t n_args, const mp_obj_t *args, mp_map_t *kw) {
    mp_arg_check_num(n_args, kw->used, 1, 1, true);
    if (mp_obj_is_str(args[0])) {
        mp_raise_TypeError(MP_ERROR_TEXT("Need 'bytes' or 'bytearray'"));
    }
    unpacker_t u;
    unpacker_init(&u, kw);
    mp_buffer_info_t bi;
    if (!mp_get_buffer(args[0], &bi, MP_BUFFER_READ)) {
        mp_raise_TypeError(MP_ERROR_TEXT("Need 'bytes' or 'bytearray'"));
    }
    unpacker_set_buffer(&u, args[0], bi.buf, bi.len);
    return up_obj(&u);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(msgpackc_loads_obj, 1, msgpackc_loads);

mp_obj_t msgpackc_decode_buffer(const byte *data, size_t n, mp_map_t *kw) {
    unpacker_t u;
    unpacker_init(&u, kw);
    u.base = data;
    u.offset = 0;
    u.len = n;
    return up_obj(&u);
}

// load(fp, **options): reads exactly the bytes of one object from fp.
static mp_obj_t msgpackc_load(size_t n_args, const mp_obj_t *args, mp_map_t *kw) {
    mp_arg_check_num(n_args, kw->used, 1, 1, true);
    unpacker_t u;
    unpacker_init(&u, kw);
    u.stream = args[0];
    u.sp = native_stream(u.stream, MP_QSTR_read, &mp_stream_read_obj, u.read_meth);
    if (u.sp != NULL && u.sp->read == NULL) {
        u.sp = NULL;
    }
    return up_obj(&u);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(msgpackc_load_obj, 1, msgpackc_load);

/******************************************************************************/
// ext_serializable(ext_type, example=None): class decorator.

static mp_obj_t ext_register(size_t n_args, const mp_obj_t *args) {
    // args: ext_type, example (closed over by the decorator), cls
    mp_obj_t ext_type = args[0];
    mp_obj_t example = args[1];
    mp_obj_t cls = args[2];
    if (!mp_obj_is_int(ext_type)) {
        mp_raise_TypeError(MP_ERROR_TEXT("Ext type is not type integer"));
    }
    mp_int_t t = mp_obj_is_small_int(ext_type) ? MP_OBJ_SMALL_INT_VALUE(ext_type) : 1000;
    if (t < -128 || t > 127) {
        raise_with_obj(&mp_type_ValueError, "Ext type value ", ext_type, PRINT_STR,
            " is out of range of -128 to 127");
    }
    mp_obj_t reg = ext_registry(true);
    mp_obj_t packers = ext_dict(reg, MP_QSTR_packers);
    mp_obj_t custom = ext_dict(reg, MP_QSTR_custom);
    mp_obj_t other = dict_lookup(packers, ext_type);
    if (other != MP_OBJ_NULL) {
        vstr_t vstr;
        mp_print_t print;
        vstr_init_print(&vstr, 48, &print);
        mp_printf(&print, "Ext type %d already registered with class ", (int)t);
        mp_obj_print_helper(&print, other, PRINT_REPR);
        nlr_raise(mp_obj_new_exception_arg1(&mp_type_ValueError, mp_obj_new_str_from_vstr(&vstr)));
    }
    if (dict_contains(custom, cls)) {
        vstr_t vstr;
        mp_print_t print;
        vstr_init_print(&vstr, 48, &print);
        mp_print_str(&print, "Class ");
        mp_obj_print_helper(&print, cls, PRINT_REPR);
        mp_printf(&print, " already registered with Ext type %d", (int)t);
        nlr_raise(mp_obj_new_exception_arg1(&mp_type_ValueError, mp_obj_new_str_from_vstr(&vstr)));
    }
    mp_obj_dict_store(packers, ext_type, cls);
    if (example == mp_const_none) {
        mp_obj_dict_store(custom, cls, ext_type);
    } else {
        mp_obj_t pair[2] = { cls, ext_type };
        mp_obj_dict_store(ext_dict(reg, MP_QSTR_builtins), example, mp_obj_new_tuple(2, pair));
    }
    return cls;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ext_register_obj, 3, 3, ext_register);

static mp_obj_t msgpackc_ext_serializable(size_t n_args, const mp_obj_t *args) {
    mp_obj_t closed[2] = { args[0], n_args > 1 ? args[1] : mp_const_none };
    return mp_fun_table.new_closure(MP_OBJ_FROM_PTR(&ext_register_obj), 2, closed);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msgpackc_ext_serializable_obj, 1, 2, msgpackc_ext_serializable);

/******************************************************************************/
// Module

// Look up the live registries, including after sys.modules has been changed.
static mp_obj_t msgpackc___getattr__(mp_obj_t attr) {
    if (mp_obj_equal(attr, MP_OBJ_NEW_QSTR(MP_QSTR_custom))) {
        return ext_dict(ext_registry(true), MP_QSTR_custom);
    }
    if (mp_obj_equal(attr, MP_OBJ_NEW_QSTR(MP_QSTR_builtins))) {
        return ext_dict(ext_registry(true), MP_QSTR_builtins);
    }
    if (mp_obj_equal(attr, MP_OBJ_NEW_QSTR(MP_QSTR_packers))) {
        return ext_dict(ext_registry(true), MP_QSTR_packers);
    }
    return MP_OBJ_NULL;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msgpackc___getattr___obj, msgpackc___getattr__);

static void register_exception(qstr name, mp_obj_full_type_t *type, const mp_obj_type_t *base) {
    mp_obj_exception_init(type, name, base);
    mp_store_global(name, MP_OBJ_FROM_PTR(type));
}

mp_obj_t mpy_init(mp_obj_fun_bc_t *self, size_t n_args, size_t n_kw, mp_obj_t *args) {
    MP_DYNRUNTIME_INIT_ENTRY

    native_runtime_init();
    mp_obj_t sys = mp_import_name(MP_QSTR_sys, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
    msgpackc_sys_modules = mp_load_attr(sys, MP_QSTR_modules);

    register_exception(MP_QSTR_PackException, &msgpackc_pack_exception, &mp_type_Exception);
    register_exception(MP_QSTR_UnpackException, &msgpackc_unpack_exception, &mp_type_Exception);
    register_exception(MP_QSTR_UnsupportedTypeException, &msgpackc_unsupported_exception, &mp_type_msgpackc_PackException);
    register_exception(MP_QSTR_InsufficientDataException, &msgpackc_insufficient_exception, &mp_type_msgpackc_UnpackException);
    register_exception(MP_QSTR_InvalidStringException, &msgpackc_invalid_string_exception, &mp_type_msgpackc_UnpackException);
    register_exception(MP_QSTR_ReservedCodeException, &msgpackc_reserved_exception, &mp_type_msgpackc_UnpackException);
    register_exception(MP_QSTR_UnhashableKeyException, &msgpackc_unhashable_exception, &mp_type_msgpackc_UnpackException);
    register_exception(MP_QSTR_DuplicateKeyException, &msgpackc_duplicate_exception, &mp_type_msgpackc_UnpackException);
    mp_store_global(MP_QSTR___version__, mp_obj_new_str("1.0.0", 5));
    mp_store_global(MP_QSTR___getattr__, MP_OBJ_FROM_PTR(&msgpackc___getattr___obj));
    mp_store_global(MP_QSTR_dumps, MP_OBJ_FROM_PTR(&msgpackc_dumps_obj));
    mp_store_global(MP_QSTR_dump, MP_OBJ_FROM_PTR(&msgpackc_dump_obj));
    mp_store_global(MP_QSTR_loads, MP_OBJ_FROM_PTR(&msgpackc_loads_obj));
    mp_store_global(MP_QSTR_load, MP_OBJ_FROM_PTR(&msgpackc_load_obj));
    mp_store_global(MP_QSTR_float_precision, MP_OBJ_NEW_QSTR(MSGPACKC_FLOAT_PRECISION));
    mp_store_global(MP_QSTR_ext_serializable, MP_OBJ_FROM_PTR(&msgpackc_ext_serializable_obj));
    msgpackc_register_unpacker();

    MP_DYNRUNTIME_INIT_EXIT
}
