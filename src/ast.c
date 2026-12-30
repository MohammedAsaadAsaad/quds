#include "ast.h"

QudsType quds_type_primitive(QudsTypeKind kind) {
    QudsType t;
    t.kind = kind;
    t.vclass = NULL;
    return t;
}

QudsType quds_type_vclass(QudsValueClassDecl *vc) {
    QudsType t;
    t.kind = TY_VALUE_CLASS;
    t.vclass = vc;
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

bool quds_type_eq(QudsType a, QudsType b) {
    if (a.kind != b.kind) {
        return false;
    }
    if (a.kind == TY_VALUE_CLASS) {
        return a.vclass == b.vclass;
    }
    return true;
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
        case TY_VALUE_CLASS:
            return (t.vclass && t.vclass->name.data) ? t.vclass->name.data : "<value class>";
    }
    return "<type>";
}
