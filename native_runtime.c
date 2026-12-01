/*
 * Runtime adapters based on MicroPython v1.29.0.
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2013-2018 Damien P. George
 * Copyright (c) 2014-2018 Paul Sokolovsky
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

#include "native_runtime.h"

#if !MICROPY_NLR_X64 || MICROPY_NLR_OS_WINDOWS || MICROPY_ENABLE_PYSTACK
#error "native_runtime requires the stock Unix x64 NLR ABI"
#endif

MP_STATIC_ASSERT(sizeof(mp_int_t) == sizeof(long long));
MP_STATIC_ASSERT(sizeof(mp_uint_t) == sizeof(unsigned long long));

struct native_runtime_types native_types;

static const mp_obj_type_t *load_native_type(mp_obj_t module, qstr name) {
    mp_obj_t obj = mp_load_attr(module, name);
    if (mp_obj_is_exact_type(obj, &mp_type_type)) {
        const mp_obj_type_t *type = MP_OBJ_TO_PTR(obj);
        if (mp_obj_is_native_type(type) && type->name == name) {
            return type;
        }
    }
    mp_raise_msg(&mp_type_Exception, MP_ERROR_TEXT("expected a stock MicroPython type"));
}

void native_runtime_init(void) {
    const mp_obj_t level = MP_OBJ_NEW_SMALL_INT(0);
    mp_obj_t builtins = mp_import_name(MP_QSTR_builtins, mp_const_none, level);
    const mp_obj_type_t *module_type = mp_obj_get_type(builtins);
    if (!mp_obj_is_native_type(module_type) || module_type->name != MP_QSTR_module) {
        mp_raise_msg(&mp_type_Exception, MP_ERROR_TEXT("expected the builtins module"));
    }
    // The u-prefixed alias selects the firmware module even if collections.py
    // exists on sys.path. Don't cache a Python class from a replacement module.
    mp_obj_t collections = mp_import_name(MP_QSTR_ucollections, mp_const_none, level);
    native_types = (struct native_runtime_types) {
        .ordereddict = load_native_type(collections, MP_QSTR_OrderedDict),
        .int_type = mp_obj_get_type(MP_OBJ_NEW_SMALL_INT(0)),
        .bytes = load_native_type(builtins, MP_QSTR_bytes),
        .bytearray = load_native_type(builtins, MP_QSTR_bytearray),
        .float_type = load_native_type(builtins, MP_QSTR_float),
        .tuple = mp_obj_get_type(mp_const_empty_tuple),
        .module = module_type,
        .runtime_error = load_native_type(builtins, MP_QSTR_RuntimeError),
        .type_error = load_native_type(builtins, MP_QSTR_TypeError),
        .value_error = load_native_type(builtins, MP_QSTR_ValueError),
        .not_implemented_error = load_native_type(builtins, MP_QSTR_NotImplementedError),
    };
}

void native_vstr_init(vstr_t *vstr, size_t alloc) {
    size_t capacity = MAX(alloc, 1);
    *vstr = (vstr_t) {
        .alloc = capacity,
        .buf = m_malloc(capacity),
    };
}

char *native_vstr_add_len(vstr_t *vstr, size_t len) {
    if (len > vstr->alloc - vstr->len) {
        if (vstr->fixed_buf) {
            mp_raise_msg(&mp_type_RuntimeError, NULL);
        }
        if (len > SIZE_MAX - vstr->len) {
            m_malloc_fail(len);
        }
        // Amortize growth for repeated feeds and printing short fragments.
        size_t need = vstr->len + len;
        size_t alloc = vstr->alloc <= SIZE_MAX / 2 ? MAX(vstr->alloc * 2, need) : need;
        vstr->buf = m_realloc(vstr->buf, alloc);
        vstr->alloc = alloc;
    }
    char *out = vstr->buf + vstr->len;
    vstr->len += len;
    return out;
}

void native_vstr_add_strn(vstr_t *vstr, const char *str, size_t len) {
    if (len != 0) {
        char *out = native_vstr_add_len(vstr, len);
        mp_fun_table.memmove_(out, str, len);
    }
}

void native_vstr_clear(vstr_t *vstr) {
    if (!vstr->fixed_buf) {
        m_free(vstr->buf);
    }
    vstr->buf = NULL;
}

static void vstr_print_strn(void *data, const char *str, size_t len) {
    native_vstr_add_strn(data, str, len);
}

void native_vstr_init_print(vstr_t *vstr, size_t alloc, mp_print_t *print) {
    native_vstr_init(vstr, alloc);
    print->data = vstr;
    print->print_strn = vstr_print_strn;
}

mp_obj_t native_new_bytes_from_vstr(vstr_t *vstr) {
    mp_obj_t obj = mp_obj_new_bytes((const byte *)vstr->buf, vstr->len);
    native_vstr_clear(vstr);
    vstr->alloc = 0;
    return obj;
}

mp_obj_t native_new_str_from_vstr(vstr_t *vstr) {
    mp_obj_t obj = mp_obj_new_str(vstr->buf, vstr->len);
    native_vstr_clear(vstr);
    vstr->alloc = 0;
    return obj;
}

void native_obj_print_helper(const mp_print_t *print, mp_obj_t obj, mp_print_kind_t kind) {
    const mp_obj_type_t *type = mp_obj_get_type(obj);
    mp_print_fun_t print_obj = MP_OBJ_TYPE_GET_SLOT_OR_NULL(type, print);
    if (print_obj != NULL) {
        print_obj(print, obj, kind);
    } else {
        mp_printf(print, "<%q>", (qstr)type->name);
    }
}

bool native_obj_is_dict_or_ordereddict(mp_obj_t obj) {
    return mp_obj_is_obj(obj)
           && MP_OBJ_TYPE_GET_SLOT_OR_NULL(((mp_obj_base_t *)MP_OBJ_TO_PTR(obj))->type, make_new)
           == MP_OBJ_TYPE_GET_SLOT(&mp_type_dict, make_new);
}

bool native_obj_is_subclass_fast(mp_const_obj_t object, mp_const_obj_t classinfo) {
    while (object != classinfo) {
        if (!mp_obj_is_exact_type(object, &mp_type_type)) {
            return false;
        }
        const mp_obj_type_t *type = MP_OBJ_TO_PTR(object);
        const mp_obj_base_t *parent = MP_OBJ_TYPE_GET_SLOT_OR_NULL(type, parent);
        if (parent == NULL) {
            return false;
        }
        if (parent->type == &mp_type_tuple) {
            const mp_obj_tuple_t *bases = (const mp_obj_tuple_t *)parent;
            size_t last = bases->len - 1;
            for (size_t i = 0; i < last; ++i) {
                if (native_obj_is_subclass_fast(bases->items[i], classinfo)) {
                    return true;
                }
            }
            object = bases->items[last];
        } else {
            object = MP_OBJ_FROM_PTR(parent);
        }
    }
    return true;
}

mp_obj_t native_obj_cast_to_native_base(mp_obj_t obj, mp_const_obj_t native_type) {
    mp_const_obj_t type = MP_OBJ_FROM_PTR(mp_obj_get_type(obj));
    if (type == native_type) {
        return obj;
    }
    if (!native_obj_is_subclass_fast(type, native_type)) {
        return MP_OBJ_NULL;
    }
    return ((const mp_obj_instance_t *)MP_OBJ_TO_PTR(obj))->subobj[0];
}

// Tail-jump with the original return address on the stack. Firmware nlr_push
// must save the caller's context, not a C wrapper's already returned frame.
__attribute__((naked)) unsigned int native_nlr_push(nlr_buf_t *buf, unsigned int (*push)(nlr_buf_t *)) {
    __asm__ volatile ("jmp *%rsi");
}

mp_uint_t native_stream_rw(mp_obj_t stream, void *buf, mp_uint_t size, int *errcode, byte flags) {
    const mp_stream_p_t *protocol = mp_get_stream(stream);
    byte *cursor = buf;
    mp_uint_t done = 0;
    *errcode = 0;
    while (size > 0) {
        mp_uint_t n = (flags & MP_STREAM_RW_WRITE) ? protocol->write(stream, cursor, size, errcode)
                      : protocol->read(stream, cursor, size, errcode);
        if (n == 0) {
            return done;
        }
        if (n == MP_STREAM_ERROR) {
            // Stock Unix enables non-blocking streams even when the dynamic
            // module's generated configuration does not set that flag.
            if (done != 0 && (*errcode == MP_EAGAIN || *errcode == MP_EWOULDBLOCK)) {
                *errcode = 0;
            }
            return done;
        }
        if (flags & MP_STREAM_RW_ONCE) {
            return n;
        }
        cursor += n;
        size -= n;
        done += n;
    }
    return done;
}

bool native_valid_utf8(const byte *data, size_t len) {
    // Match unicode_encoding_check(MP_ENCODING_UTF8), which checks byte
    // structure, not Unicode scalar ranges or shortest encodings.
    unsigned int need = 0;
    for (size_t i = 0; i < len; ++i) {
        byte c = data[i];
        if (need != 0) {
            if ((c & 0xc0) != 0x80) {
                return false;
            }
            --need;
        } else if (c >= 0x80) {
            if (c < 0xc0 || c >= 0xf8) {
                return false;
            }
            need = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        }
    }
    return need == 0;
}
