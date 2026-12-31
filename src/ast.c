#include "ast.h"

#include <string.h>

QudsType quds_type_primitive(QudsTypeKind kind) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    return t;
}

QudsType quds_type_vclass(QudsValueClassDecl *vc) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_VALUE_CLASS;
    t.vclass = vc;
    return t;
}

QudsType quds_type_class(QudsClassDecl *cls) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_CLASS;
    t.cls = cls;
    return t;
}

QudsType quds_type_weak(QudsClassDecl *cls) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_WEAK;
    t.cls = cls;
    return t;
}

QudsType quds_type_interface(QudsInterfaceDecl *iface) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_INTERFACE;
    t.iface = iface;
    return t;
}

QudsType quds_type_sealed(QudsSealedDecl *sd) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_SEALED;
    t.sealed = sd;
    return t;
}

QudsType quds_type_ptr(QudsArena *arena, QudsType elem) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_PTR;
    t.elem = QUDS_ARENA_NEW(arena, QudsType);
    *t.elem = elem;
    return t;
}

QudsType quds_type_func(QudsArena *arena, const QudsType *params, size_t count, QudsType ret) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_FUNC;
    t.fn_type = QUDS_ARENA_NEW(arena, QudsFuncType);
    t.fn_type->param_count = count;
    if (count > 0) {
        t.fn_type->param_types = QUDS_ARENA_NEW_ARRAY(arena, QudsType, count);
        memcpy(t.fn_type->param_types, params, sizeof(QudsType) * count);
    }
    t.fn_type->ret_type = QUDS_ARENA_NEW(arena, QudsType);
    *t.fn_type->ret_type = ret;
    return t;
}

QudsType quds_type_cfn(QudsArena *arena, const QudsType *params, size_t count, QudsType ret, QudsCallConv cc) {
    QudsType t = quds_type_func(arena, params, count, ret);
    t.kind = TY_CFN;
    t.fn_type->callconv = cc;
    return t;
}

QudsType quds_type_array(QudsArena *arena, QudsType elem, int64_t len) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_ARRAY;
    t.elem = QUDS_ARENA_NEW(arena, QudsType);
    *t.elem = elem;
    t.array_len = len;
    return t;
}

QudsType quds_type_slice(QudsArena *arena, QudsType elem) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_SLICE;
    t.elem = QUDS_ARENA_NEW(arena, QudsType);
    *t.elem = elem;
    return t;
}

QudsType quds_type_list(QudsArena *arena, QudsType elem) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_LIST;
    t.elem = QUDS_ARENA_NEW(arena, QudsType);
    *t.elem = elem;
    return t;
}

QudsType quds_type_map(QudsArena *arena, QudsType key, QudsType val) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_MAP;
    t.key = QUDS_ARENA_NEW(arena, QudsType);
    t.val = QUDS_ARENA_NEW(arena, QudsType);
    *t.key = key;
    *t.val = val;
    return t;
}

QudsType quds_type_optional(QudsArena *arena, QudsType elem) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_OPTIONAL;
    t.elem = QUDS_ARENA_NEW(arena, QudsType);
    *t.elem = elem;
    return t;
}

QudsType quds_type_result(QudsArena *arena, QudsType ok, QudsType err) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_RESULT;
    t.ok = QUDS_ARENA_NEW(arena, QudsType);
    t.err = QUDS_ARENA_NEW(arena, QudsType);
    *t.ok = ok;
    *t.err = err;
    return t;
}

QudsType quds_type_future(QudsArena *arena, QudsType elem) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_FUTURE;
    t.elem = QUDS_ARENA_NEW(arena, QudsType);
    *t.elem = elem;
    return t;
}

QudsType quds_type_channel(QudsArena *arena, QudsType elem) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_CHANNEL;
    t.elem = QUDS_ARENA_NEW(arena, QudsType);
    *t.elem = elem;
    return t;
}

QudsType quds_type_generic_param(QudsStrView name) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_GENERIC_PARAM;
    t.generic_name = name;
    return t;
}

bool quds_type_is_signed_int(QudsType t) {
    return t.kind == TY_I8 || t.kind == TY_I16 || t.kind == TY_I32 ||
           t.kind == TY_I64 || t.kind == TY_ISIZE ||
           t.kind == TY_C_INT || t.kind == TY_C_LONG;
}

bool quds_type_is_unsigned_int(QudsType t) {
    return t.kind == TY_U8 || t.kind == TY_U16 || t.kind == TY_U32 ||
           t.kind == TY_U64 || t.kind == TY_USIZE ||
           t.kind == TY_C_UINT || t.kind == TY_C_ULONG;
}

bool quds_type_is_int(QudsType t) {
    return quds_type_is_signed_int(t) || quds_type_is_unsigned_int(t);
}

bool quds_type_is_float(QudsType t) {
    return t.kind == TY_F32 || t.kind == TY_F64;
}

bool quds_type_is_numeric(QudsType t) {
    return quds_type_is_int(t) || quds_type_is_float(t);
}

bool quds_type_needs_drop(QudsType t) {
    switch (t.kind) {
        case TY_STRING:
        case TY_LIST:
        case TY_MAP:
        case TY_ARENA:
        case TY_CLASS:
        case TY_WEAK:
        case TY_INTERFACE:
        case TY_FUNC:
        case TY_FUTURE:
        case TY_MUTEX:
        case TY_CHANNEL:
        case TY_TASK:
        case TY_TASK_GROUP:
            return true;
        case TY_ARRAY:
            return t.elem && quds_type_needs_drop(*t.elem);
        case TY_OPTIONAL:
            return t.elem && quds_type_needs_drop(*t.elem);
        case TY_RESULT:
            return (t.ok && quds_type_needs_drop(*t.ok)) ||
                   (t.err && quds_type_needs_drop(*t.err));
        case TY_VALUE_CLASS:
            if (!t.vclass) return false;
            for (size_t i = 0; i < t.vclass->field_count; i++) {
                if (quds_type_needs_drop(t.vclass->fields[i].type_ref.resolved)) return true;
            }
            return false;
        case TY_SEALED:
            if (!t.sealed) return false;
            for (size_t v = 0; v < t.sealed->variant_count; v++) {
                for (size_t f = 0; f < t.sealed->variants[v].field_count; f++) {
                    if (quds_type_needs_drop(t.sealed->variants[v].fields[f].type_ref.resolved)) {
                        return true;
                    }
                }
            }
            return false;
        default:
            return false;
    }
}

bool quds_type_eq(QudsType a, QudsType b) {
    if (a.kind != b.kind) return false;
    switch (a.kind) {
        case TY_VALUE_CLASS: return a.vclass == b.vclass;
        case TY_CLASS:
        case TY_WEAK: return a.cls == b.cls;
        case TY_INTERFACE: return a.iface == b.iface;
        case TY_SEALED: return a.sealed == b.sealed;
        case TY_ARRAY:
            return a.array_len == b.array_len && a.elem && b.elem && quds_type_eq(*a.elem, *b.elem);
        case TY_PTR:
        case TY_SLICE:
        case TY_LIST:
        case TY_OPTIONAL:
        case TY_FUTURE:
            return a.elem && b.elem && quds_type_eq(*a.elem, *b.elem);
        case TY_CHANNEL: {
            QudsTypeKind ak = a.elem ? a.elem->kind : TY_I64;
            QudsTypeKind bk = b.elem ? b.elem->kind : TY_I64;
            if (ak == TY_I64 && bk == TY_I64) return true;
            return a.elem && b.elem && quds_type_eq(*a.elem, *b.elem);
        }
        case TY_MAP:
            return a.key && b.key && a.val && b.val &&
                   quds_type_eq(*a.key, *b.key) && quds_type_eq(*a.val, *b.val);
        case TY_RESULT:
            return a.ok && b.ok && a.err && b.err &&
                   quds_type_eq(*a.ok, *b.ok) && quds_type_eq(*a.err, *b.err);
        case TY_FUNC:
        case TY_CFN:
            if (!a.fn_type || !b.fn_type || a.fn_type->param_count != b.fn_type->param_count) return false;
            if (a.kind == TY_CFN && a.fn_type->callconv != b.fn_type->callconv) return false;
            if (!quds_type_eq(*a.fn_type->ret_type, *b.fn_type->ret_type)) return false;
            for (size_t i = 0; i < a.fn_type->param_count; i++) {
                if (!quds_type_eq(a.fn_type->param_types[i], b.fn_type->param_types[i])) return false;
            }
            return true;
        case TY_GENERIC_PARAM:
            return quds_sv_eq(a.generic_name, b.generic_name);
        default:
            return true;
    }
}

const char *quds_type_name(QudsType t) {
    switch (t.kind) {
        case TY_UNKNOWN: return "<unknown>";
        case TY_ERROR: return "<error>";
        case TY_VOID: return "void";
        case TY_BOOL: return "bool";
        case TY_I8: return "i8";
        case TY_I16: return "i16";
        case TY_I32: return "i32";
        case TY_I64: return "int";
        case TY_U8: return "u8";
        case TY_U16: return "u16";
        case TY_U32: return "u32";
        case TY_U64: return "u64";
        case TY_ISIZE: return "isize";
        case TY_USIZE: return "usize";
        case TY_C_INT: return "c_int";
        case TY_C_UINT: return "c_uint";
        case TY_C_LONG: return "c_long";
        case TY_C_ULONG: return "c_ulong";
        case TY_F32: return "f32";
        case TY_F64: return "double";
        case TY_STRING: return "String";
        case TY_ARENA: return "Arena";
        case TY_FUTURE: return "Future<...>";
        case TY_MUTEX: return "Mutex";
        case TY_CHANNEL: return "Channel";
        case TY_TASK: return "Task";
        case TY_TASK_GROUP: return "TaskGroup";
        case TY_ARRAY: return "[...; N]";
        case TY_SLICE: return "Slice<...>";
        case TY_LIST: return "List<...>";
        case TY_MAP: return "Map<..., ...>";
        case TY_OPTIONAL: return "Optional<...>";
        case TY_RESULT: return "Result<..., ...>";
        case TY_PTR: return "Ptr<...>";
        case TY_FUNC: return "Fn(...)";
        case TY_CFN: return "CFn<...>";
        case TY_GENERIC_PARAM: return t.generic_name.data ? t.generic_name.data : "T";
        case TY_VALUE_CLASS: return (t.vclass && t.vclass->name.data) ? t.vclass->name.data : "<value class>";
        case TY_CLASS: return (t.cls && t.cls->name.data) ? t.cls->name.data : "<class>";
        case TY_WEAK: return (t.cls && t.cls->name.data) ? t.cls->name.data : "<weak>";
        case TY_INTERFACE: return (t.iface && t.iface->name.data) ? t.iface->name.data : "<interface>";
        case TY_SEALED: return (t.sealed && t.sealed->name.data) ? t.sealed->name.data : "<sealed>";
    }
    return "<type>";
}

void quds_type_format(QudsType t, QudsBuf *out) {
    switch (t.kind) {
        case TY_ARRAY:
            quds_buf_push_char(out, '[');
            if (t.elem) quds_type_format(*t.elem, out);
            quds_buf_appendf(out, "; %lld]", (long long)t.array_len);
            break;
        case TY_SLICE:
            quds_buf_append(out, "Slice<");
            if (t.elem) quds_type_format(*t.elem, out);
            quds_buf_push_char(out, '>');
            break;
        case TY_LIST:
            quds_buf_append(out, "List<");
            if (t.elem) quds_type_format(*t.elem, out);
            quds_buf_push_char(out, '>');
            break;
        case TY_MAP:
            quds_buf_append(out, "Map<");
            if (t.key) quds_type_format(*t.key, out);
            quds_buf_append(out, ", ");
            if (t.val) quds_type_format(*t.val, out);
            quds_buf_push_char(out, '>');
            break;
        case TY_OPTIONAL:
            if (t.elem) quds_type_format(*t.elem, out);
            quds_buf_push_char(out, '?');
            break;
        case TY_RESULT:
            quds_buf_append(out, "Result<");
            if (t.ok) quds_type_format(*t.ok, out);
            quds_buf_append(out, ", ");
            if (t.err) quds_type_format(*t.err, out);
            quds_buf_push_char(out, '>');
            break;
        case TY_FUTURE:
            quds_buf_append(out, "Future<");
            if (t.elem) quds_type_format(*t.elem, out);
            quds_buf_push_char(out, '>');
            break;
        case TY_CHANNEL:
            if (t.elem && t.elem->kind != TY_I64) {
                quds_buf_append(out, "Channel<");
                quds_type_format(*t.elem, out);
                quds_buf_push_char(out, '>');
            } else {
                quds_buf_append(out, "Channel");
            }
            break;
        case TY_PTR:
            quds_buf_append(out, "Ptr<");
            if (t.elem) quds_type_format(*t.elem, out);
            quds_buf_push_char(out, '>');
            break;
        case TY_WEAK:
            quds_buf_append(out, "Weak<");
            if (t.cls) quds_buf_append_n(out, t.cls->name.data, t.cls->name.len);
            quds_buf_push_char(out, '>');
            break;
        case TY_FUNC:
            quds_buf_push_char(out, '(');
            for (size_t i = 0; i < t.fn_type->param_count; i++) {
                if (i > 0) quds_buf_append(out, ", ");
                quds_type_format(t.fn_type->param_types[i], out);
            }
            quds_buf_append(out, ") -> ");
            quds_type_format(*t.fn_type->ret_type, out);
            break;
        case TY_CFN:
            quds_buf_append(out, "CFn<");
            if (t.fn_type->callconv == CC_STDCALL) quds_buf_append(out, "stdcall ");
            else if (t.fn_type->callconv == CC_WIN64) quds_buf_append(out, "win64 ");
            else if (t.fn_type->callconv == CC_SYSV64) quds_buf_append(out, "sysv64 ");
            quds_buf_push_char(out, '(');
            for (size_t i = 0; i < t.fn_type->param_count; i++) {
                if (i > 0) quds_buf_append(out, ", ");
                quds_type_format(t.fn_type->param_types[i], out);
            }
            quds_buf_append(out, ") -> ");
            quds_type_format(*t.fn_type->ret_type, out);
            quds_buf_push_char(out, '>');
            break;
        default:
            quds_buf_append(out, quds_type_name(t));
            break;
    }
}

void quds_type_mangle(QudsType t, QudsBuf *out) {
    switch (t.kind) {
        case TY_VOID: quds_buf_append(out, "void"); break;
        case TY_BOOL: quds_buf_append(out, "bool"); break;
        case TY_I8: quds_buf_append(out, "i8"); break;
        case TY_I16: quds_buf_append(out, "i16"); break;
        case TY_I32: quds_buf_append(out, "i32"); break;
        case TY_I64: quds_buf_append(out, "i64"); break;
        case TY_U8: quds_buf_append(out, "u8"); break;
        case TY_U16: quds_buf_append(out, "u16"); break;
        case TY_U32: quds_buf_append(out, "u32"); break;
        case TY_U64: quds_buf_append(out, "u64"); break;
        case TY_ISIZE: quds_buf_append(out, "isize"); break;
        case TY_USIZE: quds_buf_append(out, "usize"); break;
        case TY_C_INT: quds_buf_append(out, "cint"); break;
        case TY_C_UINT: quds_buf_append(out, "cuint"); break;
        case TY_C_LONG: quds_buf_append(out, "clong"); break;
        case TY_C_ULONG: quds_buf_append(out, "culong"); break;
        case TY_F32: quds_buf_append(out, "f32"); break;
        case TY_F64: quds_buf_append(out, "f64"); break;
        case TY_STRING: quds_buf_append(out, "str"); break;
        case TY_ARENA: quds_buf_append(out, "arena"); break;
        case TY_MUTEX: quds_buf_append(out, "mutex"); break;
        case TY_CHANNEL:
            if (t.elem && t.elem->kind != TY_I64) {
                quds_buf_append(out, "chan_");
                quds_type_mangle(*t.elem, out);
            } else {
                quds_buf_append(out, "chan");
            }
            break;
        case TY_TASK: quds_buf_append(out, "task"); break;
        case TY_TASK_GROUP: quds_buf_append(out, "tgroup"); break;
        case TY_FUTURE:
            quds_buf_append(out, "fut_");
            if (t.elem) quds_type_mangle(*t.elem, out);
            break;
        case TY_VALUE_CLASS:
            if (t.vclass) {
                QudsStrView n = t.vclass->mangled_name.len ? t.vclass->mangled_name : t.vclass->name;
                quds_buf_append_n(out, n.data, n.len);
            }
            break;
        case TY_CLASS:
            quds_buf_append(out, "cls_");
            if (t.cls) quds_buf_append_n(out, t.cls->name.data, t.cls->name.len);
            break;
        case TY_WEAK:
            quds_buf_append(out, "weak_");
            if (t.cls) quds_buf_append_n(out, t.cls->name.data, t.cls->name.len);
            break;
        case TY_INTERFACE:
            quds_buf_append(out, "if_");
            if (t.iface) quds_buf_append_n(out, t.iface->name.data, t.iface->name.len);
            break;
        case TY_SEALED:
            quds_buf_append(out, "sd_");
            if (t.sealed) quds_buf_append_n(out, t.sealed->name.data, t.sealed->name.len);
            break;
        case TY_PTR:
            quds_buf_append(out, "ptr_");
            if (t.elem) quds_type_mangle(*t.elem, out);
            break;
        case TY_ARRAY:
            quds_buf_append(out, "arr_");
            if (t.elem) quds_type_mangle(*t.elem, out);
            quds_buf_appendf(out, "_%lld", (long long)t.array_len);
            break;
        case TY_SLICE:
            quds_buf_append(out, "slice_");
            if (t.elem) quds_type_mangle(*t.elem, out);
            break;
        case TY_FUNC:
            quds_buf_append(out, "fn_");
            for (size_t i = 0; i < t.fn_type->param_count; i++) {
                quds_type_mangle(t.fn_type->param_types[i], out);
                quds_buf_push_char(out, '_');
            }
            quds_buf_append(out, "r_");
            quds_type_mangle(*t.fn_type->ret_type, out);
            break;
        case TY_CFN:
            quds_buf_append(out, "cfn_");
            if (t.fn_type->callconv == CC_STDCALL) quds_buf_append(out, "std_");
            else if (t.fn_type->callconv == CC_WIN64) quds_buf_append(out, "w64_");
            else if (t.fn_type->callconv == CC_SYSV64) quds_buf_append(out, "s64_");
            for (size_t i = 0; i < t.fn_type->param_count; i++) {
                quds_type_mangle(t.fn_type->param_types[i], out);
                quds_buf_push_char(out, '_');
            }
            quds_buf_append(out, "r_");
            quds_type_mangle(*t.fn_type->ret_type, out);
            break;
        case TY_LIST:
            quds_buf_append(out, "list_");
            if (t.elem) quds_type_mangle(*t.elem, out);
            break;
        case TY_MAP:
            quds_buf_append(out, "map_");
            if (t.key) quds_type_mangle(*t.key, out);
            quds_buf_append(out, "_to_");
            if (t.val) quds_type_mangle(*t.val, out);
            break;
        case TY_OPTIONAL:
            quds_buf_append(out, "opt_");
            if (t.elem) quds_type_mangle(*t.elem, out);
            break;
        case TY_RESULT:
            quds_buf_append(out, "res_");
            if (t.ok) quds_type_mangle(*t.ok, out);
            quds_buf_append(out, "_err_");
            if (t.err) quds_type_mangle(*t.err, out);
            break;
        default:
            quds_buf_append(out, "unk");
            break;
    }
}

const char *quds_mem_tier_name(QudsMemTier tier) {
    switch (tier) {
        case MEM_STACK: return "stack";
        case MEM_BORROWED: return "borrowed";
        case MEM_OWNED: return "owned";
        case MEM_MOVED: return "moved";
        case MEM_RC: return "rc";
        case MEM_REUSED: return "reused in-place";
        case MEM_ARENA: return "arena";
    }
    return "unknown";
}
