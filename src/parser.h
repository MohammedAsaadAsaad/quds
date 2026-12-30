#ifndef QUDS_PARSER_H
#define QUDS_PARSER_H

#include "arena.h"
#include "ast.h"
#include "diag.h"
#include "lexer.h"

#include <stdbool.h>

bool quds_parse(const QudsTokenList *tokens, QudsArena *arena, QudsDiagList *diags, QudsProgram *out);

#endif /* QUDS_PARSER_H */
