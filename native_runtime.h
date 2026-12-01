#ifndef MSGPACKC_NATIVE_RUNTIME_H
#define MSGPACKC_NATIVE_RUNTIME_H

#include "py/runtime.h"
#include "py/objlist.h"
#include "py/objtuple.h"
#include "py/dynruntime.h"

// Only firmware type pointers live in native module storage.
extern struct native_runtime_types {
    const mp_obj_type_t *ordereddict;
    const mp_obj_type_t *int_type;
    const mp_obj_type_t *bytes;
    const mp_obj_type_t *bytearray;
    const mp_obj_type_t *float_type;
    const mp_obj_type_t *tuple;
    const mp_obj_type_t *module;
    const mp_obj_type_t *runtime_error;
    const mp_obj_type_t *type_error;
    const mp_obj_type_t *value_error;
    const mp_obj_type_t *not_implemented_error;
} native_types;

void native_runtime_init(void);

#undef mp_type_int
#undef mp_type_bytes
#undef mp_type_bytearray
#undef mp_type_tuple
#undef mp_type_RuntimeError
#undef mp_type_TypeError
#undef mp_type_ValueError
#undef mp_type_NotImplementedError
#define mp_type_dict (*mp_fun_table.type_dict)
#define mp_type_ordereddict (*native_types.ordereddict)
#define mp_type_int (*native_types.int_type)
#define mp_type_bytes (*native_types.bytes)
#define mp_type_bytearray (*native_types.bytearray)
#define mp_type_float (*native_types.float_type)
#define mp_type_tuple (*native_types.tuple)
#define mp_type_module (*native_types.module)
#define mp_type_RuntimeError (*native_types.runtime_error)
#define mp_type_TypeError (*native_types.type_error)
#define mp_type_ValueError (*native_types.value_error)
#define mp_type_NotImplementedError (*native_types.not_implemented_error)

void native_vstr_init(vstr_t *vstr, size_t alloc);
char *native_vstr_add_len(vstr_t *vstr, size_t len);
void native_vstr_add_strn(vstr_t *vstr, const char *str, size_t len);
void native_vstr_clear(vstr_t *vstr);
void native_vstr_init_print(vstr_t *vstr, size_t alloc, mp_print_t *print);
mp_obj_t native_new_bytes_from_vstr(vstr_t *vstr);
mp_obj_t native_new_str_from_vstr(vstr_t *vstr);

#define vstr_init native_vstr_init
#define vstr_add_len native_vstr_add_len
#define vstr_add_strn native_vstr_add_strn
#define vstr_clear native_vstr_clear
#define vstr_init_print native_vstr_init_print
#define mp_obj_new_bytes_from_vstr native_new_bytes_from_vstr
#define mp_obj_new_str_from_vstr native_new_str_from_vstr

void native_obj_print_helper(const mp_print_t *print, mp_obj_t obj, mp_print_kind_t kind);
#define mp_obj_print_helper native_obj_print_helper
#define mp_print_str(print, str) mp_printf((print), "%s", (str))
#define mp_call_method_n_kw(n_args, n_kw, args) (mp_fun_table.call_method_n_kw((n_args), (n_kw), (args)))

static inline bool native_obj_equal(mp_obj_t lhs, mp_obj_t rhs) {
    if (lhs == rhs && (mp_obj_is_small_int(lhs) || mp_obj_is_qstr(lhs)
                      || !(mp_obj_get_type(lhs)->flags & MP_TYPE_FLAG_EQ_NOT_REFLEXIVE))) {
        return true;
    }
    return mp_fun_table.obj_is_true(mp_binary_op(MP_BINARY_OP_EQUAL, lhs, rhs));
}

#define mp_obj_equal native_obj_equal
// mp_obj_dict_get_map is already inline in obj.h.
bool native_obj_is_dict_or_ordereddict(mp_obj_t obj);
bool native_obj_is_subclass_fast(mp_const_obj_t object, mp_const_obj_t classinfo);
mp_obj_t native_obj_cast_to_native_base(mp_obj_t obj, mp_const_obj_t native_type);
#define mp_obj_is_dict_or_ordereddict native_obj_is_dict_or_ordereddict
#define mp_obj_is_subclass_fast native_obj_is_subclass_fast
#undef mp_obj_cast_to_native_base
#define mp_obj_cast_to_native_base native_obj_cast_to_native_base

#define mp_obj_float_get(obj) mp_obj_get_float(obj)
#define mp_obj_new_int_from_ll(val) mp_obj_new_int((mp_int_t)(val))
#define mp_obj_new_int_from_ull(val) mp_obj_new_int_from_uint((mp_uint_t)(val))

__attribute__((returns_twice)) unsigned int native_nlr_push(nlr_buf_t *buf, unsigned int (*push)(nlr_buf_t *));
#undef nlr_push
#define nlr_push(buf) native_nlr_push((buf), mp_fun_table.nlr_push)
#define nlr_pop() (mp_fun_table.nlr_pop())
// Stock Unix NLR only jumps to report a concrete exception.
#define nlr_jump(val) nlr_raise(MP_OBJ_FROM_PTR(val))

mp_uint_t native_stream_rw(mp_obj_t stream, void *buf, mp_uint_t size, int *errcode, byte flags);
#define mp_stream_rw native_stream_rw

bool native_valid_utf8(const byte *data, size_t len);

#endif // MSGPACKC_NATIVE_RUNTIME_H
