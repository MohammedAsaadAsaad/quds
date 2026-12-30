#ifndef QUDS_AST_H
#define QUDS_AST_H

#include "arena.h"
#include "lexer.h"
#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct QudsValueClassDecl QudsValueClassDecl;
typedef struct QudsFuncDecl QudsFuncDecl;
typedef struct QudsConstDecl QudsConstDecl;
typedef struct QudsStmt QudsStmt;
typedef struct QudsExpr QudsExpr;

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
    TY_F32,
    TY_F64,
    TY_STRING,
    TY_VALUE_CLASS
} QudsTypeKind;

typedef struct QudsType {
    QudsTypeKind kind;
    QudsValueClassDecl *vclass; /* non-NULL when kind == TY_VALUE_CLASS */
} QudsType;

typedef struct QudsTypeRef {
    QudsStrView name;
    QudsSpan span;
    QudsType resolved;
} QudsTypeRef;

typedef struct QudsParam {
    QudsStrView name;
    QudsTypeRef type_ref;
    bool is_mut;
    QudsSpan span;
} QudsParam;

typedef struct QudsFieldDecl {
    QudsStrView name;
    QudsTypeRef type_ref;
    QudsExpr *default_expr; /* optional */
    QudsSpan span;
} QudsFieldDecl;

typedef struct QudsArg {
    QudsStrView name; /* empty for positional */
    bool is_named;
    QudsExpr *value;
    QudsSpan span;
} QudsArg;

typedef enum QudsExprKind {
    EXPR_INT = 0,
    EXPR_FLOAT,
    EXPR_BOOL,
    EXPR_STRING,
    EXPR_IDENT,
    EXPR_UNARY,
    EXPR_BINARY,
    EXPR_CAST,
    EXPR_CALL,
    EXPR_FIELD,
    EXPR_IF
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

struct QudsExpr {
    QudsExprKind kind;
    QudsSpan span;
    QudsType type;
    union {
        int64_t int_val;
        double float_val;
        bool bool_val;
        struct {
            const char *data;
            size_t len;
        } str_val;
        struct {
            QudsStrView name;
            uint32_t sym_id; /* populated by sema for unique C variable naming */
            bool is_field_of_self;
            bool is_mut_param;
            bool is_top_const;
        } ident;
        struct {
            QudsUnaryOp op;
            QudsExpr *operand;
        } unary;
        struct {
            QudsBinOp op;
            QudsExpr *left;
            QudsExpr *right;
        } binary;
        struct {
            QudsExpr *expr;
            QudsTypeRef target;
        } cast;
        struct {
            QudsExpr *callee;
            QudsArg *args;
            size_t arg_count;
            /* Resolved by sema: */
            QudsFuncDecl *resolved_func;
            QudsValueClassDecl *resolved_ctor;
            bool is_method_call;
            QudsExpr *method_receiver;
            /* Reordered argument index map for named/default ctor or func calls */
            int *arg_order;
            size_t param_count;
        } call;
        struct {
            QudsExpr *object;
            QudsStrView field_name;
            int field_index;
        } field;
        struct {
            QudsExpr *cond;
            QudsExpr *then_expr;
            QudsExpr *else_expr;
        } if_expr;
    } as;
};

typedef enum QudsStmtKind {
    STMT_BINDING = 0,
    STMT_ASSIGN,
    STMT_IF,
    STMT_WHILE,
    STMT_FOR_RANGE,
    STMT_REPEAT,
    STMT_RETURN,
    STMT_BREAK,
    STMT_CONTINUE,
    STMT_PRINT,
    STMT_PANIC,
    STMT_EXPR
} QudsStmtKind;

typedef enum QudsAssignOp {
    ASSIGN_EQ = 0,
    ASSIGN_ADD,
    ASSIGN_SUB,
    ASSIGN_MUL,
    ASSIGN_DIV,
    ASSIGN_MOD
} QudsAssignOp;

typedef struct QudsBlock {
    QudsStmt **stmts;
    size_t count;
    QudsSpan span;
} QudsBlock;

typedef struct QudsIfBranch {
    QudsExpr *cond; /* NULL for final else */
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
            bool is_bare; /* true when written as `x = expr` without var/const/shadow/type */
            bool has_type;
            QudsTypeRef type_ref;
            QudsExpr *init;
            /* Resolved by sema: */
            bool resolved_as_assign; /* QUDS-090: assigned to existing outer mutable var */
            uint32_t sym_id;
            bool target_is_mut_param;
            QudsType resolved_type;
        } binding;
        struct {
            QudsExpr *target;
            QudsAssignOp op;
            QudsExpr *value;
        } assign;
        struct {
            QudsIfBranch *branches;
            size_t branch_count;
        } if_stmt;
        struct {
            QudsExpr *cond;
            QudsBlock body;
        } while_stmt;
        struct {
            QudsStrView var_name;
            uint32_t sym_id;
            QudsExpr *start;
            QudsExpr *end;
            QudsExpr *step; /* optional */
            bool inclusive; /* true for .., false for ..< */
            QudsBlock body;
        } for_range;
        struct {
            QudsExpr *count;
            QudsBlock body;
        } repeat_stmt;
        struct {
            QudsExpr *value; /* NULL for bare return */
        } ret;
        struct {
            QudsExpr *value;
        } print_stmt;
        struct {
            QudsExpr *value;
        } panic_stmt;
        struct {
            QudsExpr *expr;
        } expr_stmt;
    } as;
};

struct QudsFuncDecl {
    QudsStrView name;
    QudsParam *params;
    size_t param_count;
    bool has_return_type;
    QudsTypeRef return_type_ref;
    QudsType resolved_return_type;
    bool is_expr_body;
    QudsExpr *expr_body;
    QudsBlock block_body;
    QudsValueClassDecl *owner_vclass; /* NULL for top-level functions */
    uint32_t *param_sym_ids;          /* populated by sema */
    QudsSpan span;
};

struct QudsValueClassDecl {
    QudsStrView name;
    QudsFieldDecl *fields;
    size_t field_count;
    QudsFuncDecl **methods;
    size_t method_count;
    QudsSpan span;
};

struct QudsConstDecl {
    QudsStrView name;
    bool has_type;
    QudsTypeRef type_ref;
    QudsType resolved_type;
    QudsExpr *init;
    uint32_t sym_id;
    QudsSpan span;
};

typedef struct QudsProgram {
    QudsValueClassDecl **vclasses;
    size_t vclass_count;
    QudsConstDecl **consts;
    size_t const_count;
    QudsFuncDecl **funcs;
    size_t func_count;
} QudsProgram;

/* Type helper functions */
QudsType quds_type_primitive(QudsTypeKind kind);
QudsType quds_type_vclass(QudsValueClassDecl *vc);
bool quds_type_is_signed_int(QudsType t);
bool quds_type_is_unsigned_int(QudsType t);
bool quds_type_is_int(QudsType t);
bool quds_type_is_float(QudsType t);
bool quds_type_is_numeric(QudsType t);
bool quds_type_eq(QudsType a, QudsType b);
const char *quds_type_name(QudsType t);

#endif /* QUDS_AST_H */
