#ifndef QUDS_AST_H
#define QUDS_AST_H

#include "arena.h"
#include "lexer.h"
#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct QudsValueClassDecl QudsValueClassDecl;
typedef struct QudsClassDecl QudsClassDecl;
typedef struct QudsInterfaceDecl QudsInterfaceDecl;
typedef struct QudsSealedDecl QudsSealedDecl;
typedef struct QudsVariantDecl QudsVariantDecl;
typedef struct QudsExternBlock QudsExternBlock;
typedef struct QudsFuncDecl QudsFuncDecl;
typedef struct QudsConstDecl QudsConstDecl;
typedef struct QudsStmt QudsStmt;
typedef struct QudsExpr QudsExpr;
typedef struct QudsType QudsType;
typedef struct QudsTypeRef QudsTypeRef;
typedef struct QudsFuncType QudsFuncType;

typedef enum QudsMemTier {
    MEM_STACK = 0,
    MEM_BORROWED,
    MEM_OWNED,
    MEM_MOVED,
    MEM_RC,
    MEM_REUSED,
    MEM_ARENA
} QudsMemTier;

typedef enum QudsCallConv {
    CC_C = 0,
    CC_STDCALL,
    CC_WIN64,
    CC_SYSV64
} QudsCallConv;

typedef enum QudsTypeKind {
    TY_UNKNOWN = 0,
    TY_ERROR,
    TY_VOID,
    TY_BOOL,
    TY_I8,
    TY_I16,
    TY_I32,
    TY_I64,
    TY_U8,
    TY_U16,
    TY_U32,
    TY_U64,
    TY_ISIZE,
    TY_USIZE,
    TY_C_INT,
    TY_C_UINT,
    TY_C_LONG,
    TY_C_ULONG,
    TY_F32,
    TY_F64,
    TY_STRING,
    TY_ARENA,
    TY_VALUE_CLASS,
    TY_CLASS,
    TY_WEAK,
    TY_INTERFACE,
    TY_SEALED,
    TY_FUNC,
    TY_CFN,
    TY_PTR,
    TY_ARRAY,
    TY_SLICE,
    TY_LIST,
    TY_MAP,
    TY_OPTIONAL,
    TY_RESULT,
    TY_FUTURE,
    TY_MUTEX,
    TY_CHANNEL,
    TY_TASK,
    TY_TASK_GROUP,
    TY_GENERIC_PARAM
} QudsTypeKind;

struct QudsFuncType {
    QudsType *param_types;
    size_t param_count;
    QudsType *ret_type;
    QudsCallConv callconv;
};

struct QudsType {
    QudsTypeKind kind;
    QudsValueClassDecl *vclass; /* TY_VALUE_CLASS */
    QudsClassDecl *cls;         /* TY_CLASS, TY_WEAK */
    QudsInterfaceDecl *iface;   /* TY_INTERFACE */
    QudsSealedDecl *sealed;     /* TY_SEALED */
    QudsFuncType *fn_type;      /* TY_FUNC, TY_CFN */
    QudsType *elem;             /* TY_ARRAY, TY_SLICE, TY_LIST, TY_OPTIONAL, TY_PTR */
    int64_t array_len;          /* TY_ARRAY fixed length N */
    QudsType *key;              /* TY_MAP */
    QudsType *val;              /* TY_MAP */
    QudsType *ok;               /* TY_RESULT */
    QudsType *err;              /* TY_RESULT */
    QudsStrView generic_name;   /* TY_GENERIC_PARAM */
};

struct QudsTypeRef {
    QudsStrView module_alias; /* optional module namespace qualifier (alias.Type) */
    QudsStrView name;
    QudsTypeRef *type_args;
    size_t type_arg_count;
    bool is_optional_suffix; /* T? shorthand for Optional<T> */
    bool is_func_type;       /* (T1, T2) -> R */
    QudsTypeRef *fn_params;
    size_t fn_param_count;
    QudsTypeRef *fn_ret;
    QudsCallConv cfn_callconv; /* optional calling convention on CFn<...> */
    bool is_array_type;      /* [T; N] fixed-size array */
    QudsTypeRef *array_elem;
    QudsExpr *array_len_expr;
    QudsSpan span;
    QudsType resolved;
};

typedef struct QudsParam {
    QudsStrView name;
    QudsTypeRef type_ref;
    QudsExpr *default_expr; /* optional */
    bool is_mut;
    bool is_take;
    bool is_variadic; /* `xs: T...` — received as Slice<T> */
    QudsMemTier mem_tier;
    QudsSpan span;
} QudsParam;

typedef struct QudsFieldDecl {
    QudsStrView name;
    QudsTypeRef type_ref;
    QudsExpr *default_expr; /* optional */
    bool is_var;
    bool is_weak;
    uint32_t mod_id;
    QudsSpan span;
} QudsFieldDecl;

typedef struct QudsArg {
    QudsStrView name; /* empty for positional */
    bool is_named;
    bool is_spread; /* `...xs` passed to a variadic parameter */
    QudsExpr *value;
    QudsSpan span;
} QudsArg;

typedef struct QudsMapEntry {
    QudsExpr *key;
    QudsExpr *value;
    QudsSpan span;
} QudsMapEntry;

typedef struct QudsBlock {
    QudsStmt **stmts;
    size_t count;
    QudsSpan span;
} QudsBlock;

typedef struct QudsMatchArm {
    bool is_wildcard;
    bool is_variant;
    QudsStrView variant_name;
    int variant_index;
    QudsStrView *bindings;
    uint32_t *binding_sym_ids;
    QudsType *binding_types;
    size_t binding_count;
    QudsExpr *lit_expr;
    QudsExpr *guard_expr;
    bool is_expr_body;
    QudsExpr *body_expr;
    QudsBlock body_block;
    QudsSpan span;
} QudsMatchArm;

typedef enum QudsListElemKind {
    LELEM_EXPR = 0,
    LELEM_IF,
    LELEM_FOR_RANGE,
    LELEM_FOR_IN
} QudsListElemKind;

typedef struct QudsListElem QudsListElem;
struct QudsListElem {
    QudsListElemKind kind;
    QudsSpan span;
    QudsExpr *expr;       /* LELEM_EXPR */
    QudsExpr *cond;       /* LELEM_IF */
    QudsListElem *then_elem;
    QudsListElem *else_elem;
    QudsStrView iter_var; /* LELEM_FOR_RANGE, LELEM_FOR_IN */
    uint32_t iter_sym_id;
    QudsType iter_type;
    QudsExpr *start_expr; /* LELEM_FOR_RANGE */
    QudsExpr *end_expr;   /* LELEM_FOR_RANGE */
    QudsExpr *step_expr;  /* LELEM_FOR_RANGE */
    bool inclusive;       /* LELEM_FOR_RANGE */
    QudsExpr *iterable;   /* LELEM_FOR_IN */
    QudsListElem *body_elem;
};

typedef struct QudsCapture {
    QudsStrView name;
    uint32_t src_sym_id;
    uint32_t cap_sym_id;
    QudsType type;
    QudsSpan span;
} QudsCapture;

typedef enum QudsExprKind {
    EXPR_INT = 0,
    EXPR_FLOAT,
    EXPR_BOOL,
    EXPR_STRING,
    EXPR_NULL,
    EXPR_INTERP,
    EXPR_LIST_LIT,
    EXPR_ARRAY_REPEAT,
    EXPR_EMBED_BYTES,
    EXPR_MAP_LIT,
    EXPR_IDENT,
    EXPR_UNARY,
    EXPR_BINARY,
    EXPR_CAST,
    EXPR_CALL,
    EXPR_FIELD,
    EXPR_INDEX,
    EXPR_IF,
    EXPR_MATCH,
    EXPR_LAMBDA,
    EXPR_COALESCE,
    EXPR_TRY_PROP,
    EXPR_TRY_ELSE,
    EXPR_OK,
    EXPR_ERR,
    EXPR_MOVE,
    EXPR_ARENA_NEW,
    EXPR_AWAIT,
    EXPR_SPAWN
} QudsExprKind;

typedef enum QudsUnaryOp {
    UNOP_NEG = 0,
    UNOP_NOT,
    UNOP_BITNOT
} QudsUnaryOp;

typedef enum QudsBinOp {
    BINOP_ADD = 0,
    BINOP_SUB,
    BINOP_MUL,
    BINOP_DIV,
    BINOP_IDIV,
    BINOP_MOD,
    BINOP_EQ,
    BINOP_NEQ,
    BINOP_LT,
    BINOP_LTE,
    BINOP_GT,
    BINOP_GTE,
    BINOP_AND,
    BINOP_OR,
    BINOP_BITAND,
    BINOP_BITOR,
    BINOP_BITXOR,
    BINOP_SHL,
    BINOP_SHR
} QudsBinOp;

typedef enum QudsBuiltinMethod {
    BM_NONE = 0,
    BM_STR_CONTAINS,
    BM_STR_STARTS_WITH,
    BM_STR_ENDS_WITH,
    BM_STR_SLICE,
    BM_STR_CHAR_SLICE,
    BM_STR_BYTE_AT,
    BM_STR_CODEPOINT_AT,
    BM_STR_INDEX_OF,
    BM_STR_LAST_INDEX_OF,
    BM_STR_REPLACE,
    BM_STR_TRIM,
    BM_STR_TRIM_START,
    BM_STR_TRIM_END,
    BM_STR_REPEAT,
    BM_STR_TO_LOWER,
    BM_STR_TO_UPPER,
    BM_STR_TO_INT,
    BM_STR_TO_FLOAT,
    BM_STR_SPLIT,
    BM_CHR,
    BM_UTF8_CHR,
    BM_CLI_ARGC,
    BM_CLI_ARG,
    BM_FS_READ,
    BM_FS_WRITE,
    BM_FS_EXISTS,
    BM_FS_REMOVE,
    BM_ASYNC_YIELD,
    BM_SLEEP_MS,
    BM_MUTEX_NEW,
    BM_MUTEX_GET,
    BM_MUTEX_SET,
    BM_MUTEX_ADD,
    BM_MUTEX_LOCK,
    BM_MUTEX_UNLOCK,
    BM_CHAN_NEW,
    BM_CHAN_SEND,
    BM_CHAN_RECV,
    BM_CHAN_CLOSE,
    BM_TASK_JOIN,
    BM_TG_SPAWN,
    BM_LIST_ADD,
    BM_LIST_INSERT,
    BM_LIST_REMOVE_AT,
    BM_LIST_POP,
    BM_LIST_CLEAR,
    BM_LIST_CONTAINS,
    BM_LIST_INDEX_OF,
    BM_LIST_REVERSE,
    BM_LIST_CLONE,
    BM_LIST_EXTEND,
    BM_LIST_FIRST,
    BM_LIST_LAST,
    BM_LIST_SORT,
    BM_LIST_SORT_BY,
    BM_LIST_RESIZE,
    BM_LIST_RESERVE,
    BM_LIST_AS_SLICE,
    BM_LIST_AS_PTR,
    BM_ARR_AS_PTR,
    BM_ARR_AS_SLICE,
    BM_SLICE_SUB,
    BM_SLICE_AS_PTR,
    BM_MAP_NEW,
    BM_MAP_SET,
    BM_MAP_CONTAINS,
    BM_MAP_REMOVE,
    BM_MAP_GET_OR,
    BM_MAP_KEYS,
    BM_MAP_VALUES,
    BM_MAP_CLEAR,
    BM_RES_UNWRAP_OR,
    BM_RES_UNWRAP,
    BM_RES_EXPECT,
    BM_RES_UNWRAP_ERR,
    BM_OPT_UNWRAP_OR,
    BM_OPT_UNWRAP,
    BM_OPT_EXPECT,
    BM_WEAK_UPGRADE,
    BM_ORC_COLLECT,
    BM_PTR_READ,
    BM_PTR_WRITE,
    BM_PTR_VOLATILE_READ,
    BM_PTR_VOLATILE_WRITE,
    BM_PTR_OFFSET,
    BM_PTR_IS_NULL,
    BM_PTR_ATOMIC_LOAD,
    BM_PTR_ATOMIC_LOAD_ACQ,
    BM_PTR_ATOMIC_LOAD_RELAXED,
    BM_PTR_ATOMIC_STORE,
    BM_PTR_ATOMIC_STORE_REL,
    BM_PTR_ATOMIC_STORE_RELAXED,
    BM_PTR_ATOMIC_SWAP,
    BM_PTR_ATOMIC_FETCH_ADD,
    BM_PTR_ATOMIC_FETCH_SUB,
    BM_PTR_ATOMIC_FETCH_AND,
    BM_PTR_ATOMIC_FETCH_OR,
    BM_PTR_ATOMIC_FETCH_XOR,
    BM_PTR_ATOMIC_CAS,
    BM_FENCE_ACQUIRE,
    BM_FENCE_RELEASE,
    BM_FENCE_ACQ_REL,
    BM_FENCE_SEQ_CST,
    BM_COMPILER_FENCE,
    BM_CPU_RELAX,
    BM_ADDR_OF,
    BM_SIZE_OF,
    BM_ALIGN_OF,
    BM_FN_PTR,
    BM_STR_AS_CSTR,
    BM_STR_TO_UTF16,
    BM_CSTR_TO_STRING,
    BM_UTF16_TO_STRING,
    BM_ENUM_FROM_INDEX,
    BM_ENUM_FROM_NAME,
    BM_ENUM_HAS,
    BM_ENUM_HAS_ANY,
    BM_STATIC_ASSERT,   /* verified by the compiler; emits nothing */
    BM_STATIC_ASSERT_C  /* depends on C layout (size_of/align_of): emitted as _Static_assert */
} QudsBuiltinMethod;

typedef enum QudsBuiltinProp {
    BP_NONE = 0,
    BP_STR_BYTE_LEN,
    BP_STR_CHAR_LEN,
    BP_STR_GRAPHEME_LEN,
    BP_STR_IS_SSO,
    BP_STR_IS_EMPTY,
    BP_ARR_LEN,
    BP_SLICE_LEN,
    BP_LIST_LEN,
    BP_LIST_IS_EMPTY,
    BP_MAP_LEN,
    BP_MAP_IS_EMPTY,
    BP_RES_IS_OK,
    BP_RES_IS_ERR,
    BP_OPT_IS_PRESENT,
    BP_OPT_IS_MISSING,
    BP_ARENA_USED,
    BP_ENUM_NAME,
    BP_ENUM_INDEX,
    BP_ENUM_COUNT,
    BP_ENUM_VALUES
} QudsBuiltinProp;

struct QudsExpr {
    QudsExprKind kind;
    QudsSpan span;
    QudsType type;
    bool is_perceus_reuse;
    union {
        int64_t int_val;
        double float_val;
        bool bool_val;
        struct {
            const char *data;
            size_t len;
        } str_val;
        struct {
            QudsExpr **parts;
            size_t count;
        } interp;
        struct {
            QudsExpr **items;
            size_t count;
            QudsListElem **elems;
            size_t elem_count;
            bool has_control_elems;
        } list_lit;
        struct {
            QudsExpr *value;
            QudsExpr *count_expr;
            int64_t resolved_count;
        } array_repeat;
        struct {
            const uint8_t *data;
            size_t len;
        } embed_bytes;
        struct {
            QudsMapEntry *entries;
            size_t count;
        } map_lit;
        struct {
            QudsStrView name;
            uint32_t sym_id;
            bool is_field_of_self;
            bool is_class_field_of_self;
            bool is_mut_param;
            bool is_top_const;
            QudsConstDecl *resolved_const;
            bool is_unit_variant;
            QudsSealedDecl *unit_sealed;
            int unit_variant_idx;
        } ident;
        struct {
            QudsUnaryOp op;
            QudsExpr *operand;
            QudsFuncDecl *resolved_op_fn;
        } unary;
        struct {
            QudsBinOp op;
            QudsExpr *left;
            QudsExpr *right;
            QudsFuncDecl *resolved_op_fn;
        } binary;
        struct {
            QudsExpr *expr;
            QudsTypeRef target;
            QudsFuncDecl *resolved_cast_fn;
        } cast;
        struct {
            QudsExpr *callee;
            QudsTypeRef *type_args;
            size_t type_arg_count;
            QudsArg *args;
            size_t arg_count;
            /* Resolved by sema: */
            QudsFuncDecl *resolved_func;
            QudsValueClassDecl *resolved_ctor;
            QudsClassDecl *resolved_class_ctor;
            QudsSealedDecl *resolved_sealed;
            int resolved_variant_idx;
            QudsInterfaceDecl *resolved_iface;
            int resolved_iface_method_idx;
            bool is_closure_call;
            bool is_cfn_call;
            QudsBuiltinMethod builtin_method;
            bool is_method_call;
            QudsExpr *method_receiver;
            QudsType resolved_sizeof_type;
            int *arg_order;
            size_t param_count;
            bool variadic_lowered;
        } call;
        struct {
            QudsExpr *object;
            QudsStrView field_name;
            int field_index;
            bool is_class_field;
            QudsBuiltinProp builtin_prop;
            QudsConstDecl *resolved_const;
            QudsSealedDecl *resolved_enum;
            int resolved_enum_idx;
            QudsFuncDecl *resolved_prop_getter;
            QudsFuncDecl *resolved_prop_setter;
            QudsStrView reflect_var; /* `obj.(f)` with `f` bound by `for f in fields_of<T>()` */
        } field;
        struct {
            QudsExpr *object;
            QudsExpr *index;
            QudsFuncDecl *resolved_op_fn;
        } index_expr;
        struct {
            QudsExpr *cond;
            QudsExpr *then_expr;
            QudsExpr *else_expr;
        } if_expr;
        struct {
            QudsExpr *subject;
            QudsMatchArm *arms;
            size_t arm_count;
        } match_expr;
        struct {
            QudsCapture *captures;
            size_t capture_count;
            QudsParam *params;
            size_t param_count;
            uint32_t *param_sym_ids;
            bool has_return_type;
            QudsTypeRef return_type_ref;
            QudsType resolved_ret;
            QudsExpr *body_expr;
            uint32_t lambda_id;
        } lambda;
        struct {
            QudsExpr *left;
            QudsExpr *right;
        } coalesce;
        struct {
            QudsExpr *inner;
            QudsType err_type;
            bool inside_try_catch;
        } try_prop;
        struct {
            QudsExpr *inner;
            QudsExpr *fallback;
        } try_else;
        struct {
            QudsExpr *value;
        } wrap;
        struct {
            QudsExpr *inner;
        } move_expr;
        struct {
            QudsExpr *inner;
            uint32_t await_id;
        } await_expr;
        struct {
            QudsExpr *closure;
        } spawn_expr;
    } as;
};

typedef enum QudsStmtKind {
    STMT_BINDING = 0,
    STMT_ASSIGN,
    STMT_IF,
    STMT_IF_LET,
    STMT_MATCH,
    STMT_WHILE,
    STMT_FOR_RANGE,
    STMT_FOR_IN,
    STMT_REPEAT,
    STMT_RETURN,
    STMT_BREAK,
    STMT_CONTINUE,
    STMT_DEFER,
    STMT_USING_ARENA,
    STMT_TASK_GROUP,
    STMT_UNSAFE,
    STMT_ASM,
    STMT_TRY_CATCH,
    STMT_PRINT,
    STMT_PANIC,
    STMT_EXPR,
    STMT_WHEN
} QudsStmtKind;

typedef struct QudsAsmOperand {
    QudsStrView constraint;
    QudsExpr *expr;
    QudsSpan span;
} QudsAsmOperand;

typedef enum QudsAssignOp {
    ASSIGN_EQ = 0,
    ASSIGN_ADD,
    ASSIGN_SUB,
    ASSIGN_MUL,
    ASSIGN_DIV,
    ASSIGN_MOD
} QudsAssignOp;

typedef struct QudsIfBranch {
    QudsExpr *cond;
    QudsBlock body;
    QudsSpan span;
} QudsIfBranch;

struct QudsStmt {
    QudsStmtKind kind;
    QudsSpan span;
    union {
        struct {
            QudsStrView name;
            bool is_var;
            bool is_const;
            bool is_shadow;
            bool is_bare;
            bool has_type;
            QudsTypeRef type_ref;
            QudsExpr *init;
            bool resolved_as_assign;
            bool is_perceus_string_reuse;
            uint32_t sym_id;
            bool target_is_mut_param;
            bool target_is_class_field;
            QudsType resolved_type;
            QudsMemTier mem_tier;
        } binding;
        struct {
            QudsExpr *target;
            QudsAssignOp op;
            QudsExpr *value;
            bool is_perceus_string_reuse;
        } assign;
        struct {
            QudsIfBranch *branches;
            size_t branch_count;
        } if_stmt;
        struct {
            QudsStrView var_name;
            uint32_t sym_id;
            QudsType bound_type;
            QudsExpr *opt_expr;
            QudsBlock then_body;
            bool has_else;
            QudsBlock else_body;
        } if_let;
        struct {
            QudsExpr *subject;
            QudsMatchArm *arms;
            size_t arm_count;
        } match_stmt;
        struct {
            QudsExpr *cond;
            QudsBlock body;
        } while_stmt;
        struct {
            QudsStrView var_name;
            uint32_t sym_id;
            QudsExpr *start;
            QudsExpr *end;
            QudsExpr *step;
            bool inclusive;
            QudsBlock body;
        } for_range;
        struct {
            QudsStrView var_name;
            uint32_t sym_id;
            QudsType elem_type;
            QudsExpr *iterable;
            QudsBlock body;
        } for_in;
        struct {
            QudsExpr *count;
            QudsBlock body;
        } repeat_stmt;
        struct {
            QudsExpr *value;
        } ret;
        struct {
            QudsBlock body;
        } defer_stmt;
        struct {
            QudsStrView var_name;
            uint32_t sym_id;
            QudsBlock body;
        } using_arena;
        struct {
            QudsStrView var_name;
            uint32_t sym_id;
            QudsBlock body;
        } task_group;
        struct {
            QudsBlock body;
        } unsafe_stmt;
        struct {
            QudsStrView tmpl;
            QudsAsmOperand *outputs;
            size_t output_count;
            QudsAsmOperand *inputs;
            size_t input_count;
            QudsStrView *clobbers;
            size_t clobber_count;
        } asm_stmt;
        struct {
            QudsBlock try_body;
            QudsStrView err_name;
            uint32_t err_sym_id;
            QudsType err_type;
            QudsBlock catch_body;
        } try_catch;
        struct {
            QudsExpr *value;
        } print_stmt;
        struct {
            QudsExpr *value;
        } panic_stmt;
        struct {
            QudsExpr *expr;
        } expr_stmt;
        struct {
            QudsExpr *cond;
            QudsBlock then_body;
            bool has_else;
            QudsBlock else_body;
            int resolved_branch; /* 1 = then, 2 = else, 0 = none */
        } when_stmt;
    } as;
};

/* Constraints on one generic type parameter: `<T: A + B>` (interfaces or built-ins
 * Numeric/Integer/Float/Equatable/Ordered). Checked at each instantiation. */
typedef struct QudsTypeParamBounds {
    QudsTypeRef *refs;
    size_t count;
} QudsTypeParamBounds;

struct QudsFuncDecl {
    QudsStrView name;
    QudsStrView mangled_name;
    QudsStrView *type_params;
    size_t type_param_count;
    QudsTypeParamBounds *type_param_bounds; /* NULL or [type_param_count] */
    QudsParam *params;
    size_t param_count;
    bool has_return_type;
    QudsTypeRef return_type_ref;
    QudsType resolved_return_type;
    bool is_expr_body;
    bool is_noalloc;
    bool is_const_fn; /* `const name(...)`: callable from compile-time evaluation */
    bool is_async;
    bool is_extern;
    bool is_headerless_extern;
    bool is_export;
    bool is_naked;
    bool is_used;
    bool is_noinline;
    bool is_pub;
    bool is_private;
    uint32_t mod_id;
    QudsStrView export_name;
    QudsStrView link_name;
    QudsStrView section_name;
    QudsCallConv callconv;
    bool is_signature_only;
    bool is_checked;
    QudsExpr *expr_body;
    QudsBlock block_body;
    QudsValueClassDecl *owner_vclass;
    QudsClassDecl *owner_class;
    bool is_cast;
    bool is_implicit_cast;
    QudsValueClassDecl *cast_owner_vclass;
    QudsClassDecl *cast_owner_class;
    bool is_static;
    bool is_factory_init;
    bool is_prop_getter;
    bool is_prop_setter;
    QudsStrView prop_name;
    bool is_operator;
    QudsBinOp op_bin;
    QudsUnaryOp op_un;
    bool is_op_unary;
    bool is_op_index;
    bool is_extension;
    QudsType ext_receiver_type;
    uint32_t self_sym_id;
    uint32_t *param_sym_ids;
    QudsSpan span;
};

struct QudsValueClassDecl {
    QudsStrView name;
    QudsStrView mangled_name;
    QudsStrView *type_params;
    size_t type_param_count;
    QudsTypeParamBounds *type_param_bounds; /* NULL or [type_param_count] */
    QudsFieldDecl *fields;
    size_t field_count;
    QudsFuncDecl **methods;
    size_t method_count;
    QudsFuncDecl **static_methods;
    size_t static_method_count;
    QudsFuncDecl **casts;
    size_t cast_count;
    bool is_packed;
    bool is_union;
    bool is_newtype;
    bool is_pub;
    bool is_private;
    uint32_t mod_id;
    uint32_t align_bytes;
    QudsSpan span;
};

struct QudsInterfaceDecl {
    QudsStrView name;
    QudsFuncDecl **methods;
    size_t method_count;
    bool is_pub;
    bool is_private;
    uint32_t mod_id;
    QudsSpan span;
};

struct QudsClassDecl {
    QudsStrView *type_params;
    size_t type_param_count;
    QudsTypeParamBounds *type_param_bounds;
    QudsStrView name;
    QudsStrView base_mod_alias;
    QudsStrView base_name;
    QudsClassDecl *base_class;
    QudsStrView *implements_mod_aliases;
    QudsStrView *implements_names;
    QudsInterfaceDecl **implements_ifaces;
    size_t implements_count;
    QudsFieldDecl *fields;
    size_t field_count;
    QudsFuncDecl **methods;
    size_t method_count;
    QudsFuncDecl **static_methods;
    size_t static_method_count;
    QudsFuncDecl **casts;
    size_t cast_count;
    bool is_cyclic; /* computed statically by Sema acyclicity pass */
    bool is_pub;
    bool is_private;
    uint32_t mod_id;
    QudsSpan span;
};

struct QudsVariantDecl {
    QudsStrView name;
    QudsFieldDecl *fields;
    size_t field_count;
    bool has_value;
    QudsExpr *value_expr;
    int64_t int_value;
    QudsSpan span;
};

struct QudsSealedDecl {
    QudsStrView name;
    QudsVariantDecl *variants;
    size_t variant_count;
    bool is_enum;
    bool is_flags;
    bool is_pub;
    bool is_private;
    uint32_t mod_id;
    QudsSpan span;
};

typedef struct QudsTypeAliasDecl {
    QudsStrView name;
    QudsTypeRef target;
    bool is_pub;
    bool is_private;
    uint32_t mod_id;
    QudsSpan span;
} QudsTypeAliasDecl;

typedef struct QudsExtendDecl {
    QudsTypeRef target_type;
    QudsFuncDecl **methods;
    size_t method_count;
    QudsFuncDecl **casts;
    size_t cast_count;
    bool is_augment;
    bool is_pub;
    bool is_private;
    uint32_t mod_id;
    QudsSpan span;
} QudsExtendDecl;

typedef struct QudsProgram QudsProgram;

typedef struct QudsTopWhenDecl {
    QudsExpr *cond;
    QudsProgram *then_prog;
    bool has_else;
    QudsProgram *else_prog;
    uint32_t mod_id;
    QudsSpan span;
} QudsTopWhenDecl;

struct QudsExternBlock {
    QudsStrView header; /* e.g. "<math.h>" or "\"mylib.h\"" (empty => headerless C ABI decls) */
    QudsCallConv default_callconv;
    QudsFuncDecl **funcs;
    size_t func_count;
    uint32_t mod_id;
    QudsSpan span;
};

typedef struct QudsUseDecl {
    QudsStrView path;
    QudsStrView alias;      /* optional: `use foo/bar as bar` */
    uint32_t target_mod_id; /* populated by module loader */
    QudsSpan span;
    bool is_pub;            /* `public use sub`: re-export `pkg/sub` to other packages */
} QudsUseDecl;

typedef struct QudsModuleInfo {
    uint32_t mod_id;
    QudsStrView path;
    bool has_pub_decls;
} QudsModuleInfo;

typedef struct QudsModuleImport {
    uint32_t owner_mod_id;
    uint32_t target_mod_id;
    QudsStrView alias; /* empty for bare `use`, non-empty for `use ... as alias` */
} QudsModuleImport;

struct QudsProgram {
    QudsUseDecl *uses;
    size_t use_count;
    QudsModuleInfo *modules;
    size_t module_count;
    QudsModuleImport *mod_imports;
    size_t mod_import_count;
    QudsValueClassDecl **vclasses;
    size_t vclass_count;
    QudsInterfaceDecl **interfaces;
    size_t iface_count;
    QudsClassDecl **classes;
    size_t class_count;
    QudsSealedDecl **sealeds;
    size_t sealed_count;
    QudsTypeAliasDecl **type_aliases;
    size_t type_alias_count;
    QudsExtendDecl **extends;
    size_t extend_count;
    QudsTopWhenDecl **top_whens;
    size_t top_when_count;
    QudsExternBlock **externs;
    size_t extern_count;
    QudsConstDecl **consts;
    size_t const_count;
    QudsFuncDecl **funcs;
    size_t func_count;

    /* Collected lambdas for C static function lifting: */
    QudsExpr **lambdas;
    size_t lambda_count;
    size_t lambda_cap;

    /* Monomorphized instantiations populated by sema: */
    QudsValueClassDecl **mono_vclasses;
    size_t mono_vclass_count;
    size_t mono_vclass_cap;

    QudsFuncDecl **mono_funcs;
    size_t mono_func_count;
    size_t mono_func_cap;

    QudsType *mono_arrays;
    size_t mono_array_count;
    size_t mono_array_cap;

    QudsType *mono_slices;
    size_t mono_slice_count;
    size_t mono_slice_cap;

    QudsType *mono_lists;
    size_t mono_list_count;
    size_t mono_list_cap;

    QudsType *mono_maps;
    size_t mono_map_count;
    size_t mono_map_cap;

    QudsType *mono_optionals;
    size_t mono_opt_count;
    size_t mono_opt_cap;

    QudsType *mono_results;
    size_t mono_res_count;
    size_t mono_res_cap;

    QudsType *mono_func_types;
    size_t mono_fn_type_count;
    size_t mono_fn_type_cap;

    QudsType *mono_cfn_types;
    size_t mono_cfn_type_count;
    size_t mono_cfn_type_cap;

    QudsType *mono_channels;
    size_t mono_chan_count;
    size_t mono_chan_cap;
};

struct QudsConstDecl {
    QudsStrView name;
    bool has_type;
    QudsTypeRef type_ref;
    QudsType resolved_type;
    QudsExpr *init;
    uint32_t sym_id;
    bool is_static_var; /* true for `static var` mutable module storage */
    bool is_static_assert; /* top-level `static_assert(cond, "msg")` (no storage emitted) */
    bool ctfe_deferred;    /* initializer needs compile-time function evaluation */
    size_t align_bytes; /* optional @align(N) */
    QudsStrView section_name; /* optional @section("...") */
    bool is_used;       /* optional @used */
    bool is_export;     /* optional @export("...") */
    QudsStrView export_name;
    bool is_pub;
    bool is_private;
    uint32_t mod_id;
    QudsSpan span;
};

/* Type constructors & helpers */
QudsType quds_type_primitive(QudsTypeKind kind);
QudsType quds_type_vclass(QudsValueClassDecl *vc);
QudsType quds_type_class(QudsClassDecl *cls);
QudsType quds_type_weak(QudsClassDecl *cls);
QudsType quds_type_interface(QudsInterfaceDecl *iface);
QudsType quds_type_sealed(QudsSealedDecl *sd);
QudsType quds_type_ptr(QudsArena *arena, QudsType elem);
QudsType quds_type_array(QudsArena *arena, QudsType elem, int64_t len);
QudsType quds_type_slice(QudsArena *arena, QudsType elem);
QudsType quds_type_func(QudsArena *arena, const QudsType *params, size_t count, QudsType ret);
QudsType quds_type_cfn(QudsArena *arena, const QudsType *params, size_t count, QudsType ret, QudsCallConv cc);
QudsType quds_type_list(QudsArena *arena, QudsType elem);
QudsType quds_type_map(QudsArena *arena, QudsType key, QudsType val);
QudsType quds_type_optional(QudsArena *arena, QudsType elem);
QudsType quds_type_result(QudsArena *arena, QudsType ok, QudsType err);
QudsType quds_type_future(QudsArena *arena, QudsType elem);
QudsType quds_type_channel(QudsArena *arena, QudsType elem);
QudsType quds_type_generic_param(QudsStrView name);

static inline bool quds_type_is_generic_channel(QudsType t) {
    return t.kind == TY_CHANNEL && t.elem != NULL && t.elem->kind != TY_I64;
}

bool quds_type_is_signed_int(QudsType t);
bool quds_type_is_unsigned_int(QudsType t);
bool quds_type_is_int(QudsType t);
bool quds_type_is_float(QudsType t);
bool quds_type_is_numeric(QudsType t);
bool quds_type_needs_drop(QudsType t);
bool quds_type_eq(QudsType a, QudsType b);
const char *quds_type_name(QudsType t);
void quds_type_format(QudsType t, QudsBuf *out);
void quds_type_mangle(QudsType t, QudsBuf *out);
const char *quds_mem_tier_name(QudsMemTier tier);

#endif /* QUDS_AST_H */
