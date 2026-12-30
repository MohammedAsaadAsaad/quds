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

QudsType quds_type_generic_param(QudsStrView name) {
    QudsType t;
    memset(&t, 0, sizeof(t));
    t.kind = TY_GENERIC_PARAM;
    t.generic_name = name;
    return t;
}

bool quds_type_is_signed_int(QudsType t) {
    return t.kind == TY_I8 || t.kind == TY_I16 || t.kind == TY_I32 ||
           t.kind == TY_I64 || t.kind == TY_ISIZE;
}

bool quds_type_is_unsigned_int(QudsType t) {
    return t.kind == TY_U8 || t.kind == TY_U16 || t.kind == TY_U32 ||
           t.kind == TY_U64 || t.kind == TY_USIZE;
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
            return true;
        case TY_OPTIONAL:
            return t.elem && quds_type_needs_drop(*t.elem);
        case TY_RESULT:
            return (t.ok && quds_type_needs_drop(*t.ok)) ||
                   (t.err && quds_type_needs_drop(*t.err));
        case TY_VALUE_CLASS:
            if (!t.vclass) return false;
            for (size_t i = 0; i < t.vclass->field_count; i++) {
                if (quds_type_needs_drop(t.vclass->fields[i].type_ref.resolved)) {
                    return true;
                }
            }
            return false;
        default:
            return false;
    }
}

bool quds_type_eq(QudsType a, QudsType b) {
    if (a.kind != b.kind) {
        return false;
    }
    switch (a.kind) {
        case TY_VALUE_CLASS:
            return a.vclass == b.vclass;
        case TY_LIST:
        case TY_OPTIONAL:
            return a.elem && b.elem && quds_type_eq(*a.elem, *b.elem);
        case TY_MAP:
            return a.key && b.key && a.val && b.val &&
                   quds_type_eq(*a.key, *b.key) && quds_type_eq(*a.val, *b.val);
        case TY_RESULT:
            return a.ok && b.ok && a.err && b.err &&
                   quds_type_eq(*a.ok, *b.ok) && quds_type_eq(*a.err, *b.err);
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
        case TY_F32: return "f32";
        case TY_F64: return "double";
        case TY_STRING: return "String";
        case TY_ARENA: return "Arena";
        case TY_LIST: return "List<...>";
        case TY_MAP: return "Map<..., ...>";
        case TY_OPTIONAL: return "Optional<...>";
        case TY_RESULT: return "Result<..., ...>";
        case TY_GENERIC_PARAM:
            return t.generic_name.data ? t.generic_name.data : "T";
        case TY_VALUE_CLASS:
            return (t.vclass && t.vclass->name.data) ? t.vclass->name.data : "<value class>";
    }
    return "<type>";
}

void quds_type_format(QudsType t, QudsBuf *out) {
    switch (t.kind) {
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
        case TY_VALUE_CLASS:
            if (t.vclass) {
                quds_buf_append_n(out, t.vclass->name.data, t.vclass->name.len);
            }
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
        case TY_F32: quds_buf_append(out, "f32"); break;
        case TY_F64: quds_buf_append(out, "f64"); break;
        case TY_STRING: quds_buf_append(out, "str"); break;
        case TY_ARENA: quds_buf_append(out, "arena"); break;
        case TY_VALUE_CLASS:
            if (t.vclass) {
                QudsStrView n = t.vclass->mangled_name.len ? t.vclass->mangled_name : t.vclass->name;
                quds_buf_append_n(out, n.data, n.len);
            }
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
