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

#include <stdint.h>
#include <string.h>

#include "native_runtime.h"

mp_obj_t msgpackc_decode_buffer(const byte *data, size_t n, mp_map_t *kw);
MP_NORETURN void msgpackc_raise_reserved(void);

// Size of the first complete object in buf, or 0 if more data is needed.
// Iterative and allocation free: it only walks the headers, counting the
// items still expected, so deep nesting costs no stack. Returns SIZE_MAX for
// the reserved code 0xc1.
static size_t msgpack_measure(const byte *buf, size_t len) {
    const byte *p = buf;
    const byte *end = buf + len;
    uint64_t pending = 1;
    while (pending > 0) {
        if (p == end) {
            return 0;
        }
        byte ic = *p++;
        pending--;
        size_t hdr = 0;           // bytes of the length field
        uint64_t payload = 0;     // bytes after it
        uint64_t items = 0;       // children still to read
        size_t fixed = 0;         // fixed-size payload
        if (ic <= 0x7f || ic >= 0xe0) {
            continue;
        } else if (ic <= 0x8f) {
            items = 2 * (ic & 0x0f);
        } else if (ic <= 0x9f) {
            items = ic & 0x0f;
        } else if (ic <= 0xbf) {
            fixed = ic & 0x1f;
        } else {
            switch (ic) {
                case 0xc1:
                    return SIZE_MAX;
                case 0xc4:
                case 0xd9:
                    hdr = 1;
                    break;
                case 0xc5:
                case 0xda:
                    hdr = 2;
                    break;
                case 0xc6:
                case 0xdb:
                    hdr = 4;
                    break;
                case 0xc7:
                    hdr = 1;
                    fixed = 1;
                    break;
                case 0xc8:
                    hdr = 2;
                    fixed = 1;
                    break;
                case 0xc9:
                    hdr = 4;
                    fixed = 1;
                    break;
                case 0xca:
                case 0xce:
                case 0xd2:
                    fixed = 4;
                    break;
                case 0xcb:
                case 0xcf:
                case 0xd3:
                    fixed = 8;
                    break;
                case 0xcc:
                case 0xd0:
                    fixed = 1;
                    break;
                case 0xcd:
                case 0xd1:
                    fixed = 2;
                    break;
                case 0xd4:
                case 0xd5:
                case 0xd6:
                case 0xd7:
                case 0xd8:
                    fixed = 1 + ((size_t)1 << (ic - 0xd4));
                    break;
                case 0xdc:
                case 0xde:
                    hdr = 2;
                    break;
                case 0xdd:
                case 0xdf:
                    hdr = 4;
                    break;
                default: // 0xc0, 0xc2, 0xc3
                    break;
            }
        }
        if (hdr > 0) {
            if ((size_t)(end - p) < hdr) {
                return 0;
            }
            uint32_t n = 0;
            for (size_t i = 0; i < hdr; i++) {
                n = (n << 8) | *p++;
            }
            if (ic == 0xdc || ic == 0xdd) {
                items = n;
            } else if (ic == 0xde || ic == 0xdf) {
                items = 2 * (uint64_t)n;
            } else {
                payload = n;
            }
        }
        payload += fixed;
        if ((uint64_t)(end - p) < payload) {
            return 0;
        }
        p += payload;
        pending += items;
    }
    return p - buf;
}

typedef struct _mp_obj_unpacker_t {
    mp_obj_base_t base;
    vstr_t buf;             // fed data; [pos, buf.len) not consumed yet
    size_t pos;
    size_t max_buffer_size; // 0: unlimited
    size_t checked_len;     // pending bytes at the last incomplete measure
    mp_obj_t kw_dict;       // the load options (a dict)
    bool busy;              // callbacks must not change the buffer or position
} mp_obj_unpacker_t;

static mp_obj_t unpacker_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args) {
    mp_arg_check_num(n_args, n_kw, 0, 0, true);
    mp_obj_unpacker_t *self = mp_obj_malloc(mp_obj_unpacker_t, type);
    vstr_init(&self->buf, 64);
    self->pos = 0;
    self->max_buffer_size = 0;
    self->checked_len = SIZE_MAX;
    self->busy = false;
    // Keep the options as a dict: the map in args is only valid for this call.
    self->kw_dict = mp_obj_new_dict(n_kw);
    for (size_t i = 0; i < n_kw; i++) {
        mp_obj_t key = args[n_args + 2 * i];
        mp_obj_t value = args[n_args + 2 * i + 1];
        if (mp_binary_op(MP_BINARY_OP_EQUAL, key, MP_OBJ_NEW_QSTR(MP_QSTR_max_buffer_size)) == mp_const_true) {
            mp_int_t max = mp_obj_get_int(value);
            // Unlike the stock checked conversion, dynruntime truncates heap integers.
            if (!mp_obj_is_small_int(value) && mp_obj_is_int(value)
                && mp_binary_op(MP_BINARY_OP_EQUAL, value, mp_obj_new_int(max)) != mp_const_true) {
                mp_raise_msg(MP_OBJ_TO_PTR(mp_load_global(MP_QSTR_OverflowError)),
                    MP_ERROR_TEXT("overflow converting long int to machine word"));
            }
            self->max_buffer_size = max;
        } else {
            mp_obj_dict_store(self->kw_dict, key, value);
        }
    }
    return MP_OBJ_FROM_PTR(self);
}

static void unpacker_check_idle(mp_obj_unpacker_t *self) {
    if (self->busy) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("Unpacker is busy"));
    }
}

// feed(data): append bytes to the internal buffer. Buffer access and growth
// can invoke callbacks or finalizers, so no other operation may mutate self.
static mp_obj_t unpacker_feed(mp_obj_t self_in, mp_obj_t data) {
    mp_obj_unpacker_t *self = MP_OBJ_TO_PTR(self_in);
    unpacker_check_idle(self);
    self->busy = true;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_buffer_info_t bi;
        mp_get_buffer_raise(data, &bi, MP_BUFFER_READ);
        size_t pending = self->buf.len - self->pos;
        if (self->max_buffer_size != 0 && bi.len > self->max_buffer_size - pending) {
            mp_raise_ValueError(MP_ERROR_TEXT("Unpacker buffer full"));
        }
        if (self->pos > 0) {
            memmove(self->buf.buf, self->buf.buf + self->pos, pending);
            self->buf.len = pending;
            self->pos = 0;
        }
        vstr_add_strn(&self->buf, bi.buf, bi.len);
        nlr_pop();
        self->busy = false;
        return mp_const_none;
    }
    self->busy = false;
    nlr_jump(nlr.ret_val);
}
static MP_DEFINE_CONST_FUN_OBJ_2(unpacker_feed_obj, unpacker_feed);

// Size of the next complete object, 0 if there is none yet.
static size_t unpacker_next_size(mp_obj_unpacker_t *self) {
    size_t pending = self->buf.len - self->pos;
    if (pending == self->checked_len) {
        return 0; // nothing new since the last incomplete check
    }
    size_t n = msgpack_measure((const byte *)self->buf.buf + self->pos, pending);
    if (n == SIZE_MAX) {
        // Skip a byte so the stream can resynchronise.
        self->pos += 1;
        self->checked_len = SIZE_MAX;
        msgpackc_raise_reserved();
    }
    self->checked_len = n == 0 ? pending : SIZE_MAX;
    return n;
}

static mp_obj_t unpacker_next(mp_obj_t self_in, bool raw) {
    mp_obj_unpacker_t *self = MP_OBJ_TO_PTR(self_in);
    unpacker_check_idle(self);
    size_t n = unpacker_next_size(self);
    if (n == 0) {
        return raw ? mp_const_none : MP_OBJ_STOP_ITERATION;
    }
    const byte *start = (const byte *)self->buf.buf + self->pos;
    // Neither decoder callbacks nor finalizers may move the buffer while
    // we're reading from it, including during allocation of the raw bytes.
    self->busy = true;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_obj_t obj;
        if (raw) {
            obj = mp_obj_new_bytes(start, n);
            self->pos += n;
        } else {
            // Consume the object first: if decoding raises, the stream moves on.
            self->pos += n;
            obj = msgpackc_decode_buffer(start, n, mp_obj_dict_get_map(self->kw_dict));
        }
        nlr_pop();
        self->busy = false;
        return obj;
    }
    self->busy = false;
    nlr_jump(nlr.ret_val);
}

static mp_obj_t unpacker_iternext(mp_obj_t self_in) {
    return unpacker_next(self_in, false);
}

// next_raw(): the bytes of the next complete object, or None if incomplete.
static mp_obj_t unpacker_next_raw(mp_obj_t self_in) {
    return unpacker_next(self_in, true);
}
static MP_DEFINE_CONST_FUN_OBJ_1(unpacker_next_raw_obj, unpacker_next_raw);

static mp_obj_t unpacker_reset(mp_obj_t self_in) {
    mp_obj_unpacker_t *self = MP_OBJ_TO_PTR(self_in);
    unpacker_check_idle(self);
    self->buf.len = 0;
    self->pos = 0;
    self->checked_len = SIZE_MAX;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(unpacker_reset_obj, unpacker_reset);

static mp_obj_t unpacker_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    mp_obj_unpacker_t *self = MP_OBJ_TO_PTR(self_in);
    switch (op) {
        case MP_UNARY_OP_LEN:
            return MP_OBJ_NEW_SMALL_INT(self->buf.len - self->pos);
        case MP_UNARY_OP_BOOL:
            return mp_obj_new_bool(self->buf.len != self->pos);
        case MP_UNARY_OP_HASH:
            // As for any object without __hash__: its identity.
            return MP_OBJ_NEW_SMALL_INT((mp_uint_t)self_in);
        default:
            return MP_OBJ_NULL;
    }
}

mp_map_elem_t unpacker_locals_dict_table[3];
// The native linker relocates this constant reference to the firmware type.
#undef mp_type_dict
static MP_DEFINE_CONST_DICT(unpacker_locals_dict, unpacker_locals_dict_table);
mp_obj_full_type_t msgpackc_unpacker_type;

void msgpackc_register_unpacker(void) {
    unpacker_locals_dict_table[0] = (mp_map_elem_t) { MP_OBJ_NEW_QSTR(MP_QSTR_feed), MP_OBJ_FROM_PTR(&unpacker_feed_obj) };
    unpacker_locals_dict_table[1] = (mp_map_elem_t) { MP_OBJ_NEW_QSTR(MP_QSTR_next_raw), MP_OBJ_FROM_PTR(&unpacker_next_raw_obj) };
    unpacker_locals_dict_table[2] = (mp_map_elem_t) { MP_OBJ_NEW_QSTR(MP_QSTR_reset), MP_OBJ_FROM_PTR(&unpacker_reset_obj) };

    msgpackc_unpacker_type.base.type = &mp_type_type;
    msgpackc_unpacker_type.flags = MP_TYPE_FLAG_ITER_IS_ITERNEXT;
    msgpackc_unpacker_type.name = MP_QSTR_Unpacker;
    MP_OBJ_TYPE_SET_SLOT(&msgpackc_unpacker_type, make_new, unpacker_make_new, 0);
    MP_OBJ_TYPE_SET_SLOT(&msgpackc_unpacker_type, iter, unpacker_iternext, 1);
    MP_OBJ_TYPE_SET_SLOT(&msgpackc_unpacker_type, unary_op, unpacker_unary_op, 2);
    MP_OBJ_TYPE_SET_SLOT(&msgpackc_unpacker_type, locals_dict, &unpacker_locals_dict, 3);
    mp_store_global(MP_QSTR_Unpacker, MP_OBJ_FROM_PTR(&msgpackc_unpacker_type));
}
