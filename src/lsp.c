#include "lsp.h"

#include "arena.h"
#include "ast.h"
#include "diag.h"
#include "lexer.h"
#include "module.h"
#include "parser.h"
#include "sema.h"
#include "source.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void lsp_send_json(const char *json, size_t len) {
    fprintf(stdout, "Content-Length: %zu\r\n\r\n", len);
    fwrite(json, 1, len, stdout);
    fflush(stdout);
}

static void json_append_escaped(QudsBuf *b, const char *s, size_t len) {
    quds_buf_push_char(b, '"');
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') quds_buf_append(b, "\\\"");
        else if (c == '\\') quds_buf_append(b, "\\\\");
        else if (c == '\n') quds_buf_append(b, "\\n");
        else if (c == '\r') quds_buf_append(b, "\\r");
        else if (c == '\t') quds_buf_append(b, "\\t");
        else if (c < 0x20) quds_buf_appendf(b, "\\u%04x", c);
        else quds_buf_push_char(b, (char)c);
    }
    quds_buf_push_char(b, '"');
}

/* Minimal JSON string extractor for LSP message fields */
static bool json_extract_string(const char *json, const char *key, QudsBuf *out) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return false;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') quds_buf_push_char(out, '\n');
            else if (*p == 'r') quds_buf_push_char(out, '\r');
            else if (*p == 't') quds_buf_push_char(out, '\t');
            else quds_buf_push_char(out, *p);
            p++;
        } else {
            quds_buf_push_char(out, *p++);
        }
    }
    return true;
}

static bool json_extract_id(const char *json, char *id_buf, size_t cap) {
    const char *p = strstr(json, "\"id\"");
    if (!p) return false;
    p += 4;
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    size_t i = 0;
    if (*p == '"') {
        id_buf[i++] = *p++;
        while (*p && *p != '"' && i + 2 < cap) id_buf[i++] = *p++;
        if (*p == '"') id_buf[i++] = *p;
        id_buf[i] = '\0';
        return true;
    }
    if (isdigit((unsigned char)*p) || *p == '-') {
        while ((isdigit((unsigned char)*p) || *p == '-') && i + 1 < cap) id_buf[i++] = *p++;
        id_buf[i] = '\0';
        return true;
    }
    return false;
}

static void lsp_publish_diagnostics(const char *uri, const char *text, size_t text_len) {
    QudsSource src;
    quds_source_from_string(&src, uri, text, text_len);
    QudsArena arena;
    quds_arena_init(&arena, 32768);
    QudsDiagList diags;
    quds_diag_init(&diags);
    QudsTokenList toks;
    bool ok = quds_lex(&src, &arena, &diags, &toks);
    QudsProgram prog;
    memset(&prog, 0, sizeof(prog));
    if (ok) ok = quds_parse(&toks, &arena, &diags, &prog);
    if (ok) ok = quds_load_modules(&prog, ".", &arena, &diags);
    if (ok) quds_sema_check(&prog, &arena, &diags);

    QudsBuf resp;
    quds_buf_init(&resp);
    quds_buf_append(&resp, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    json_append_escaped(&resp, uri, strlen(uri));
    quds_buf_append(&resp, ",\"diagnostics\":[");
    for (size_t i = 0; i < diags.count; i++) {
        if (i > 0) quds_buf_push_char(&resp, ',');
        const QudsDiag *d = &diags.items[i];
        uint32_t line = d->span.line > 0 ? d->span.line - 1 : 0;
        uint32_t col = d->span.col > 0 ? d->span.col - 1 : 0;
        uint32_t end_col = col + (d->span.length > 0 ? d->span.length : 1);
        int sev = (d->level == QUDS_DIAG_ERROR) ? 1 : 2;
        quds_buf_appendf(&resp,
                         "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{\"line\":%u,\"character\":%u}},"
                         "\"severity\":%d,\"code\":",
                         line, col, line, end_col, sev);
        const char *code_str = d->code[0] ? d->code : "E000";
        json_append_escaped(&resp, code_str, strlen(code_str));
        quds_buf_append(&resp, ",\"source\":\"qudsc\",\"message\":");
        json_append_escaped(&resp, d->message ? d->message : "", d->message ? strlen(d->message) : 0);
        quds_buf_push_char(&resp, '}');
    }
    quds_buf_append(&resp, "]}}");
    lsp_send_json(resp.data, resp.len);

    quds_buf_free(&resp);
    quds_token_list_free(&toks);
    quds_diag_free(&diags);
    quds_arena_free(&arena);
    quds_source_free(&src);
}

static char *lsp_read_message(size_t *out_len) {
    char line[512];
    size_t content_len = 0;
    bool got_header = false;
    while (fgets(line, sizeof(line), stdin) != NULL) {
        got_header = true;
        if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0) break;
        if (strncmp(line, "Content-Length:", 15) == 0) {
            content_len = (size_t)strtoul(line + 15, NULL, 10);
        }
    }
    if (!got_header || content_len == 0) return NULL;
    char *body = (char *)malloc(content_len + 1);
    if (!body) return NULL;
    size_t rd = fread(body, 1, content_len, stdin);
    body[rd] = '\0';
    *out_len = rd;
    return body;
}

int quds_lsp_run(void) {
    for (;;) {
        size_t len = 0;
        char *msg = lsp_read_message(&len);
        if (!msg) break;

        QudsBuf method;
        quds_buf_init(&method);
        json_extract_string(msg, "method", &method);
        char id_buf[64] = {0};
        bool has_id = json_extract_id(msg, id_buf, sizeof(id_buf));

        if (method.data && strcmp(method.data, "initialize") == 0 && has_id) {
            QudsBuf resp;
            quds_buf_init(&resp);
            quds_buf_appendf(&resp,
                             "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{"
                             "\"capabilities\":{\"textDocumentSync\":1,\"hoverProvider\":true},"
                             "\"serverInfo\":{\"name\":\"quds-lsp\",\"version\":\"0.4.0\"}}}",
                             id_buf);
            lsp_send_json(resp.data, resp.len);
            quds_buf_free(&resp);
        } else if (method.data &&
                   (strcmp(method.data, "textDocument/didOpen") == 0 ||
                    strcmp(method.data, "textDocument/didChange") == 0)) {
            QudsBuf uri, text;
            quds_buf_init(&uri);
            quds_buf_init(&text);
            json_extract_string(msg, "uri", &uri);
            json_extract_string(msg, "text", &text);
            if (uri.data) {
                lsp_publish_diagnostics(uri.data, text.data ? text.data : "", text.len);
            }
            quds_buf_free(&uri);
            quds_buf_free(&text);
        } else if (method.data && strcmp(method.data, "textDocument/hover") == 0 && has_id) {
            QudsBuf resp;
            quds_buf_init(&resp);
            quds_buf_appendf(&resp,
                             "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{"
                             "\"contents\":{\"kind\":\"markdown\",\"value\":\"**Quds Native** — C11 static type checked symbol\"}}}",
                             id_buf);
            lsp_send_json(resp.data, resp.len);
            quds_buf_free(&resp);
        } else if (method.data && strcmp(method.data, "shutdown") == 0 && has_id) {
            QudsBuf resp;
            quds_buf_init(&resp);
            quds_buf_appendf(&resp, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id_buf);
            lsp_send_json(resp.data, resp.len);
            quds_buf_free(&resp);
        } else if (method.data && strcmp(method.data, "exit") == 0) {
            quds_buf_free(&method);
            free(msg);
            return 0;
        }

        quds_buf_free(&method);
        free(msg);
    }
    return 0;
}
