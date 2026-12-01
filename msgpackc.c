// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Carlos Tangerino
// Derived from https://github.com/Tangerino/micropython-msgpackc (v1.0.0).
// Buffer-only prototype for the standard Unix x64 port; no stream or extension API.

#include <stdint.h>
#include <string.h>

#include "py/dynruntime.h"
#include "py/objlist.h"
#include "py/objtuple.h"

#if !defined(__x86_64__) || MICROPY_OBJ_REPR != MICROPY_OBJ_REPR_A
#error "This prototype targets MicroPython Unix x64 (object representation A)."
#endif

#define MAX_DEPTH (32)

// The native loader supports global BSS, not initialized writable data.
// These types live in firmware, so the BSS pointers do not need GC roots.
const mp_obj_type_t *codec_int_type, *codec_float_type, *codec_tuple_type;
const mp_obj_type_t *codec_bytes_type, *codec_bytearray_type, *codec_ordered_dict_type;

mp_obj_full_type_t pack_error, unpack_error, unsupported_error, insufficient_error;
mp_obj_full_type_t invalid_string_error, reserved_error, unhashable_error, duplicate_error;

static MP_NORETURN void raise_depth(void) {
    mp_raise_msg(&mp_type_RuntimeError, "maximum recursion depth exceeded");
}

static MP_NORETURN void raise_changed(void) {
    mp_raise_msg(&mp_type_RuntimeError, "container changed size during packing");
}

static MP_NORETURN void raise_insufficient(void) {
    nlr_raise(MP_OBJ_FROM_PTR(&insufficient_error));
}

// Packing -------------------------------------------------------------------

typedef enum {
    PREC_DOUBLE,
    PREC_SINGLE,
    PREC_INVALID,
} precision_t;

typedef struct {
    byte *buf;
    size_t len;
    size_t alloc;
    precision_t precision;
} packer_t;

static void pk_obj(packer_t *p, mp_obj_t o, unsigned depth);

static byte *pk_reserve(packer_t *p, size_t n) {
    if (n > p->alloc - p->len) {
        size_t need = p->len + n;
        p->alloc = MAX(need, MAX(64, p->alloc * 2));
        p->buf = m_realloc(p->buf, p->alloc);
    }
    byte *ptr = p->buf + p->len;
    p->len += n;
    return ptr;
}

static void pk_byte(packer_t *p, byte b) {
    *pk_reserve(p, 1) = b;
}

// Reserve space for a tag, its big-endian argument, and any payload.
static byte *pk_hdr(packer_t *p, byte tag, uint64_t x, size_t n, size_t payload) {
    byte *b = pk_reserve(p, 1 + n + payload);
    b[0] = tag;
    size_t i = n;
    while (i != 0) {
        b[i--] = (byte)x;
        x >>= 8;
    }
    return b + 1 + n;
}

static void pk_uint64(packer_t *p, uint64_t x) {
    if (x < 0x80) {
        pk_byte(p, (byte)x);
    } else if (x <= UINT8_MAX) {
        pk_hdr(p, 0xcc, x, 1, 0);
    } else if (x <= UINT16_MAX) {
        pk_hdr(p, 0xcd, x, 2, 0);
    } else if (x <= UINT32_MAX) {
        pk_hdr(p, 0xce, x, 4, 0);
    } else {
        pk_hdr(p, 0xcf, x, 8, 0);
    }
}

static void pk_int64(packer_t *p, int64_t x) {
    if (x >= 0) {
        pk_uint64(p, x);
    } else if (x >= -32) {
        pk_byte(p, (byte)x);
    } else if (x >= INT8_MIN) {
        pk_hdr(p, 0xd0, x, 1, 0);
    } else if (x >= INT16_MIN) {
        pk_hdr(p, 0xd1, x, 2, 0);
    } else if (x >= INT32_MIN) {
        pk_hdr(p, 0xd2, x, 4, 0);
    } else {
        pk_hdr(p, 0xd3, x, 8, 0);
    }
}

static void pk_bigint(packer_t *p, mp_obj_t o) {
    // Check that truncation to a native word actually round-trips. In
    // particular, negative values below INT64_MIN can have a clear sign bit.
    uint64_t bits = mp_obj_get_int_truncated(o);
    bool negative = mp_binary_op(MP_BINARY_OP_LESS, o, MP_OBJ_NEW_SMALL_INT(0)) == mp_const_true;
    if (negative && bits <= INT64_MAX) {
        mp_raise_msg((mp_obj_type_t *)&unsupported_error, "huge signed int");
    }
    mp_obj_t candidate = negative ? mp_obj_new_int((int64_t)bits) : mp_obj_new_int_from_uint(bits);
    if (mp_binary_op(MP_BINARY_OP_EQUAL, o, candidate) != mp_const_true) {
        mp_raise_msg((mp_obj_type_t *)&unsupported_error, negative ? "huge signed int" : "huge unsigned int");
    }
    if (negative) {
        pk_int64(p, (int64_t)bits);
    } else {
        pk_uint64(p, bits);
    }
}

static void pk_float(packer_t *p, mp_obj_t o) {
    if (p->precision == PREC_DOUBLE) {
        double value = mp_obj_get_float_to_d(o);
        uint64_t bits;
        memcpy(&bits, &value, sizeof bits);
        pk_hdr(p, 0xcb, bits, sizeof bits, 0);
    } else if (p->precision == PREC_SINGLE) {
        float value = mp_obj_get_float_to_f(o);
        uint32_t bits;
        memcpy(&bits, &value, sizeof bits);
        pk_hdr(p, 0xca, bits, sizeof bits, 0);
    } else {
        mp_raise_ValueError("invalid float precision");
    }
}

static void pk_blob(packer_t *p, mp_obj_t o, bool string) {
    mp_buffer_info_t bi;
    mp_get_buffer_raise(o, &bi, MP_BUFFER_READ);
    size_t n = bi.len;
    byte *out;
    if (string && n < 32) {
        out = pk_hdr(p, 0xa0 | n, 0, 0, n);
    } else if (n <= UINT8_MAX) {
        out = pk_hdr(p, string ? 0xd9 : 0xc4, n, 1, n);
    } else if (n <= UINT16_MAX) {
        out = pk_hdr(p, string ? 0xda : 0xc5, n, 2, n);
    } else if (n <= UINT32_MAX) {
        out = pk_hdr(p, string ? 0xdb : 0xc6, n, 4, n);
    } else {
        mp_raise_msg((mp_obj_type_t *)&unsupported_error, string ? "huge string" : "huge binary string");
    }
    if (n != 0) {
        // Growing the output may have run GC finalizers. Reacquire mutable input.
        if (mp_obj_get_type(o) == codec_bytearray_type) {
            mp_get_buffer_raise(o, &bi, MP_BUFFER_READ);
            if (bi.len != n) {
                raise_changed();
            }
        }
        memcpy(out, bi.buf, n);
    }
}

static void pk_container_hdr(packer_t *p, size_t n, byte fix_base, byte tag16, unsigned depth) {
    if (depth >= MAX_DEPTH) {
        raise_depth();
    }
    if (n < 16) {
        pk_byte(p, fix_base | n);
    } else if (n <= UINT16_MAX) {
        pk_hdr(p, tag16, n, 2, 0);
    } else if (n <= UINT32_MAX) {
        pk_hdr(p, tag16 + 1, n, 4, 0);
    } else {
        mp_raise_msg((mp_obj_type_t *)&unsupported_error, "huge array");
    }
}

static void pk_obj(packer_t *p, mp_obj_t o, unsigned depth) {
    if (mp_obj_is_small_int(o)) {
        pk_int64(p, MP_OBJ_SMALL_INT_VALUE(o));
    } else if (o == mp_const_none) {
        pk_byte(p, 0xc0);
    } else if (o == mp_const_false || o == mp_const_true) {
        pk_byte(p, o == mp_const_false ? 0xc2 : 0xc3);
    } else {
        const mp_obj_type_t *type = mp_obj_get_type(o);
        if (type == &mp_type_str) {
            pk_blob(p, o, true);
        } else if (type == codec_bytes_type || type == codec_bytearray_type) {
            pk_blob(p, o, false);
        } else if (type == codec_int_type) {
            pk_bigint(p, o);
        } else if (type == codec_float_type) {
            pk_float(p, o);
        } else if (type == &mp_type_list) {
            const mp_obj_list_t *list = MP_OBJ_TO_PTR(o);
            size_t n = list->len;
            pk_container_hdr(p, n, 0x90, 0xdc, depth);
            for (size_t i = 0; i < n; ++i) {
                if (list->len != n) {
                    raise_changed();
                }
                pk_obj(p, list->items[i], depth + 1);
            }
            if (list->len != n) {
                raise_changed();
            }
        } else if (type == codec_tuple_type) {
            const mp_obj_tuple_t *tuple = MP_OBJ_TO_PTR(o);
            pk_container_hdr(p, tuple->len, 0x90, 0xdc, depth);
            for (size_t i = 0; i < tuple->len; ++i) {
                pk_obj(p, tuple->items[i], depth + 1);
            }
        } else if (type == mp_fun_table.type_dict || type == codec_ordered_dict_type) {
            const mp_obj_dict_t *dict = MP_OBJ_TO_PTR(o);
            const mp_map_t *map = &dict->map;
            size_t n = map->used;
            size_t done = 0;
            pk_container_hdr(p, n, 0x80, 0xde, depth);
            for (size_t i = 0; i < map->alloc; ++i) {
                if (mp_map_slot_is_filled(map, i)) {
                    if (done++ == n) {
                        raise_changed();
                    }
                    mp_map_elem_t entry = map->table[i];
                    pk_obj(p, entry.key, depth + 1);
                    pk_obj(p, entry.value, depth + 1);
                }
            }
            if (done != n || map->used != n) {
                raise_changed();
            }
        } else {
            mp_raise_msg((mp_obj_type_t *)&unsupported_error, "unsupported type");
        }
    }
}

static mp_obj_t msgpackc_dumps(size_t n_args, const mp_obj_t *args, mp_map_t *kw) {
    const mp_arg_t allowed[] = {
        { MP_QSTR_force_float_precision, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
    };
    mp_arg_check_num(n_args, kw->used, 1, 1, true);
    mp_arg_val_t options[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(0, NULL, kw, MP_ARRAY_SIZE(allowed), allowed, options);
    mp_obj_t option = options[0].u_obj;
    // A bad value is only an error if a float is encountered, as upstream.
    precision_t precision = PREC_DOUBLE;
    if (option != MP_OBJ_NULL && mp_binary_op(MP_BINARY_OP_EQUAL, option, MP_OBJ_NEW_QSTR(MP_QSTR_double)) != mp_const_true) {
        precision = mp_binary_op(MP_BINARY_OP_EQUAL, option, MP_OBJ_NEW_QSTR(MP_QSTR_single)) == mp_const_true
            ? PREC_SINGLE : PREC_INVALID;
    }
    packer_t p = {.precision = precision};
    pk_obj(&p, args[0], 0);
    // The native API only exposes a copying bytes constructor.
    mp_obj_t result = mp_obj_new_bytes(p.buf, p.len);
    m_free(p.buf);
    return result;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(msgpackc_dumps_obj, 1, msgpackc_dumps);

// Unpacking -----------------------------------------------------------------

typedef struct {
    const byte *cur;
    size_t remaining;
    bool use_tuple;
    bool use_ordered_dict;
    bool allow_invalid_utf8;
} unpacker_t;

static mp_obj_t up_obj(unpacker_t *u, unsigned depth, bool key);

static const byte *up_read(unpacker_t *u, size_t n) {
    if (n > u->remaining) {
        raise_insufficient();
    }
    const byte *b = u->cur;
    u->cur += n;
    u->remaining -= n;
    return b;
}

static uint64_t up_be(unpacker_t *u, size_t n) {
    const byte *b = up_read(u, n);
    uint64_t x = 0;
    while (n--) {
        x = (x << 8) | *b++;
    }
    return x;
}

// Validate before calling the runtime string constructor so we can expose
// InvalidStringException or return the original bytes, according to options.
static bool valid_utf8(const byte *s, size_t n) {
    const byte *end = s + n;
    while (s < end) {
        byte first = *s++;
        if (first < 0x80) {
            continue;
        }
        if (first < 0xc2 || first > 0xf4) {
            return false;
        }
        size_t count = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if ((size_t)(end - s) < count) {
            return false;
        }
        // Exclude overlong encodings, surrogates, and values above U+10FFFF.
        if ((first == 0xe0 && *s < 0xa0) || (first == 0xed && *s >= 0xa0)
            || (first == 0xf0 && *s < 0x90) || (first == 0xf4 && *s >= 0x90)) {
            return false;
        }
        while (count--) {
            if ((*s++ & 0xc0) != 0x80) {
                return false;
            }
        }
    }
    return true;
}

static mp_obj_t up_str(unpacker_t *u, size_t n) {
    const byte *b = up_read(u, n);
    if (valid_utf8(b, n)) {
        return mp_obj_new_str((const char *)b, n);
    }
    if (u->allow_invalid_utf8) {
        return mp_obj_new_bytes(b, n);
    }
    mp_raise_msg((mp_obj_type_t *)&invalid_string_error, "unpacked string is invalid utf-8");
}

static mp_obj_t up_array(unpacker_t *u, size_t n, unsigned depth, bool key) {
    if (depth >= MAX_DEPTH) {
        raise_depth();
    }
    // Each item consumes at least one byte. Don't allocate an impossible array.
    if (n > u->remaining) {
        raise_insufficient();
    }
    mp_obj_t res;
    mp_obj_t *items;
    if (key || u->use_tuple) {
        res = mp_obj_new_tuple(n, NULL);
        items = ((mp_obj_tuple_t *)MP_OBJ_TO_PTR(res))->items;
    } else {
        res = mp_obj_new_list(n, NULL);
        items = ((mp_obj_list_t *)MP_OBJ_TO_PTR(res))->items;
    }
    for (size_t i = 0; i < n; ++i) {
        items[i] = up_obj(u, depth + 1, key);
    }
    return res;
}

static mp_obj_t up_map(unpacker_t *u, size_t n, unsigned depth, bool key) {
    if (key) {
        mp_raise_msg((mp_obj_type_t *)&unhashable_error, "map used as a key");
    }
    if (depth >= MAX_DEPTH) {
        raise_depth();
    }
    if (n > u->remaining / 2) {
        raise_insufficient();
    }
    mp_obj_t d = u->use_ordered_dict
        ? mp_call_function_n_kw(MP_OBJ_FROM_PTR(codec_ordered_dict_type), 0, 0, NULL)
        : mp_obj_new_dict(n);
    for (size_t i = 0; i < n; ++i) {
        mp_obj_t k = up_obj(u, depth + 1, true);
        if (mp_binary_op(MP_BINARY_OP_IN, k, d) == mp_const_true) {
            mp_raise_msg((mp_obj_type_t *)&duplicate_error, "duplicate map key");
        }
        mp_obj_dict_store(d, k, up_obj(u, depth + 1, false));
    }
    return d;
}

static mp_obj_t up_obj(unpacker_t *u, unsigned depth, bool key) {
    byte tag = up_read(u, 1)[0];
    if (tag <= 0x7f) {
        return MP_OBJ_NEW_SMALL_INT(tag);
    }
    if (tag >= 0xe0) {
        return MP_OBJ_NEW_SMALL_INT((int8_t)tag);
    }
    if (tag <= 0x8f) {
        return up_map(u, tag & 0x0f, depth, key);
    }
    if (tag <= 0x9f) {
        return up_array(u, tag & 0x0f, depth, key);
    }
    if (tag <= 0xbf) {
        return up_str(u, tag & 0x1f);
    }
    switch (tag) {
        case 0xc0: return mp_const_none;
        case 0xc1: mp_raise_msg((mp_obj_type_t *)&reserved_error, "got 0xc1");
        case 0xc2: return mp_const_false;
        case 0xc3: return mp_const_true;
        case 0xc4: case 0xc5: case 0xc6: {
            size_t n = up_be(u, 1u << (tag - 0xc4));
            return mp_obj_new_bytes(up_read(u, n), n);
        }
        case 0xca: {
            uint32_t bits = up_be(u, 4);
            float value;
            memcpy(&value, &bits, sizeof value);
            return mp_obj_new_float_from_f(value);
        }
        case 0xcb: {
            uint64_t bits = up_be(u, 8);
            double value;
            memcpy(&value, &bits, sizeof value);
            return mp_obj_new_float_from_d(value);
        }
        case 0xcc: return MP_OBJ_NEW_SMALL_INT(up_be(u, 1));
        case 0xcd: return MP_OBJ_NEW_SMALL_INT(up_be(u, 2));
        case 0xce: return mp_obj_new_int_from_uint(up_be(u, 4));
        case 0xcf: return mp_obj_new_int_from_uint(up_be(u, 8));
        case 0xd0: return MP_OBJ_NEW_SMALL_INT((int8_t)up_be(u, 1));
        case 0xd1: return MP_OBJ_NEW_SMALL_INT((int16_t)up_be(u, 2));
        case 0xd2: return mp_obj_new_int((int32_t)up_be(u, 4));
        case 0xd3: return mp_obj_new_int((int64_t)up_be(u, 8));
        case 0xd9: case 0xda: case 0xdb: return up_str(u, up_be(u, 1u << (tag - 0xd9)));
        case 0xdc: return up_array(u, up_be(u, 2), depth, key);
        case 0xdd: return up_array(u, up_be(u, 4), depth, key);
        case 0xde: return up_map(u, up_be(u, 2), depth, key);
        case 0xdf: return up_map(u, up_be(u, 4), depth, key);
        default: mp_raise_msg((mp_obj_type_t *)&unsupported_error, "extension types are not supported");
    }
}

static mp_obj_t msgpackc_loads(size_t n_args, const mp_obj_t *args, mp_map_t *kw) {
    const mp_arg_t allowed[] = {
        { MP_QSTR_use_tuple, MP_ARG_KW_ONLY | MP_ARG_BOOL, {.u_bool = false} },
        { MP_QSTR_use_ordered_dict, MP_ARG_KW_ONLY | MP_ARG_BOOL, {.u_bool = false} },
        { MP_QSTR_allow_invalid_utf8, MP_ARG_KW_ONLY | MP_ARG_BOOL, {.u_bool = false} },
    };
    mp_arg_check_num(n_args, kw->used, 1, 1, true);
    mp_arg_val_t options[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(0, NULL, kw, MP_ARRAY_SIZE(allowed), allowed, options);
    mp_obj_t src = args[0];
    const mp_obj_type_t *type = mp_obj_get_type(src);
    mp_buffer_info_t bi;
    if (type == &mp_type_str || !mp_get_buffer(src, &bi, MP_BUFFER_READ)) {
        mp_raise_TypeError("Need 'bytes' or 'bytearray'");
    }
    if (bi.len == 0) {
        raise_insufficient();
    }
    // Allocations during parsing may run finalizers. Borrow immutable bytes;
    // take a stable snapshot of other buffers before retaining interior pointers.
    byte *snapshot = NULL;
    if (type != codec_bytes_type) {
        size_t n = bi.len;
        snapshot = m_malloc(n);
        mp_get_buffer_raise(src, &bi, MP_BUFFER_READ);
        if (bi.len != n) {
            mp_raise_msg(&mp_type_RuntimeError, "buffer changed size during unpacking");
        }
        memcpy(snapshot, bi.buf, n);
    }
    unpacker_t u = {
        .cur = snapshot == NULL ? bi.buf : snapshot,
        .remaining = bi.len,
        .use_tuple = options[0].u_bool,
        .use_ordered_dict = options[1].u_bool,
        .allow_invalid_utf8 = options[2].u_bool,
    };
    // Like the firmware module, read the first object and ignore trailing bytes.
    mp_obj_t result = up_obj(&u, 0, false);
    if (snapshot != NULL) {
        m_free(snapshot);
    }
    return result;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(msgpackc_loads_obj, 1, msgpackc_loads);

static void register_exception(qstr name, mp_obj_full_type_t *type, const mp_obj_type_t *base) {
    mp_obj_exception_init(type, name, base);
    mp_store_global(name, MP_OBJ_FROM_PTR(type));
}

mp_obj_t mpy_init(mp_obj_fun_bc_t *self, size_t n_args, size_t n_kw, mp_obj_t *args) {
    MP_DYNRUNTIME_INIT_ENTRY

    codec_int_type = MP_OBJ_TO_PTR(mp_load_global(MP_QSTR_int));
    codec_float_type = MP_OBJ_TO_PTR(mp_load_global(MP_QSTR_float));
    codec_tuple_type = MP_OBJ_TO_PTR(mp_load_global(MP_QSTR_tuple));
    codec_bytes_type = MP_OBJ_TO_PTR(mp_load_global(MP_QSTR_bytes));
    codec_bytearray_type = MP_OBJ_TO_PTR(mp_load_global(MP_QSTR_bytearray));
    mp_obj_t collections = mp_import_name(MP_QSTR_collections, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
    codec_ordered_dict_type = MP_OBJ_TO_PTR(mp_load_attr(collections, MP_QSTR_OrderedDict));

    register_exception(MP_QSTR_PackException, &pack_error, &mp_type_Exception);
    register_exception(MP_QSTR_UnpackException, &unpack_error, &mp_type_Exception);
    register_exception(MP_QSTR_UnsupportedTypeException, &unsupported_error, (mp_obj_type_t *)&pack_error);
    register_exception(MP_QSTR_InsufficientDataException, &insufficient_error, (mp_obj_type_t *)&unpack_error);
    register_exception(MP_QSTR_InvalidStringException, &invalid_string_error, (mp_obj_type_t *)&unpack_error);
    register_exception(MP_QSTR_ReservedCodeException, &reserved_error, (mp_obj_type_t *)&unpack_error);
    register_exception(MP_QSTR_UnhashableKeyException, &unhashable_error, (mp_obj_type_t *)&unpack_error);
    register_exception(MP_QSTR_DuplicateKeyException, &duplicate_error, (mp_obj_type_t *)&unpack_error);
    mp_store_global(MP_QSTR_dumps, MP_OBJ_FROM_PTR(&msgpackc_dumps_obj));
    mp_store_global(MP_QSTR_loads, MP_OBJ_FROM_PTR(&msgpackc_loads_obj));
    mp_store_global(MP_QSTR_float_precision, MP_OBJ_NEW_QSTR(MP_QSTR_double));

    MP_DYNRUNTIME_INIT_EXIT
}
