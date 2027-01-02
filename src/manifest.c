#define _XOPEN_SOURCE 700
#include "manifest.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool mf_file_exists(const char *p) {
    struct stat st;
    return p && p[0] && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static bool mf_dir_exists(const char *p) {
    struct stat st;
    return p && p[0] && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static void mf_dirname(const char *path, char *out, size_t cap) {
    const char *slash = path ? strrchr(path, '/') : NULL;
    if (!slash) {
        snprintf(out, cap, ".");
        return;
    }
    size_t n = (size_t)(slash - path);
    if (n == 0) {
        snprintf(out, cap, "/");
        return;
    }
    if (n >= cap) n = cap - 1;
    memcpy(out, path, n);
    out[n] = '\0';
}

static bool ends_with(const char *s, const char *suf) {
    if (!s || !suf) return false;
    size_t sl = strlen(s), fl = strlen(suf);
    return sl >= fl && strcmp(s + sl - fl, suf) == 0;
}

static size_t skip_ws(const char *s, size_t len, size_t i) {
    while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
    return i;
}

static void copy_str(char *dst, size_t cap, const char *src, size_t len) {
    if (cap == 0) return;
    if (len >= cap) len = cap - 1;
    if (len > 0) memcpy(dst, src, len);
    dst[len] = '\0';
}

static void copy_cstr(char *dst, size_t cap, const char *src) {
    if (cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    copy_str(dst, cap, src, strlen(src));
}

static QudsSpan make_span(uint32_t line, uint32_t col, uint32_t len) {
    QudsSpan sp;
    sp.offset = 0;
    sp.length = len ? len : 1;
    sp.line = line;
    sp.col = col ? col : 1;
    return sp;
}

/* =========================================================================
 * Levenshtein Distance for "did you mean ...?" (E306)
 * ========================================================================= */
static int levenshtein_dist(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la > 48 || lb > 48) return 99;
    int dp[50][50];
    for (size_t i = 0; i <= la; i++) dp[i][0] = (int)i;
    for (size_t j = 0; j <= lb; j++) dp[0][j] = (int)j;
    for (size_t i = 1; i <= la; i++) {
        for (size_t j = 1; j <= lb; j++) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            int del = dp[i - 1][j] + 1;
            int ins = dp[i][j - 1] + 1;
            int sub = dp[i - 1][j - 1] + cost;
            int m = del < ins ? del : ins;
            dp[i][j] = m < sub ? m : sub;
        }
    }
    return dp[la][lb];
}

static const char *suggest_key(const char *bad, const char *const *valid, size_t count) {
    const char *best = NULL;
    int best_d = 3;
    for (size_t i = 0; i < count; i++) {
        int d = levenshtein_dist(bad, valid[i]);
        if (d < best_d) {
            best_d = d;
            best = valid[i];
        }
    }
    return best;
}

/* =========================================================================
 * Validators for Fixed-Schema Types (E310 / E312 / E320)
 * ========================================================================= */
static bool is_valid_name(const char *s) {
    if (!s || !s[0]) return false;
    if (!(s[0] >= 'a' && s[0] <= 'z')) return false;
    for (size_t i = 1; s[i]; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}

static bool parse_semver_triplet(const char *s, int *maj, int *min, int *pat) {
    if (!s || !isdigit((unsigned char)s[0])) return false;
    const char *p = s;
    int vals[3] = {0, 0, 0};
    for (int k = 0; k < 3; k++) {
        if (!isdigit((unsigned char)*p)) return false;
        long v = 0;
        while (isdigit((unsigned char)*p)) {
            v = v * 10 + (*p - '0');
            if (v > 999999) return false;
            p++;
        }
        vals[k] = (int)v;
        if (k < 2) {
            if (*p != '.') return false;
            p++;
        }
    }
    if (*p != '\0') {
        if (*p != '-') return false;
        p++;
        if (!*p) return false;
        while (*p) {
            unsigned char c = (unsigned char)*p;
            if (!(isalnum(c) || c == '.' || c == '-')) return false;
            p++;
        }
    }
    if (maj) *maj = vals[0];
    if (min) *min = vals[1];
    if (pat) *pat = vals[2];
    return true;
}

static int compare_semver(const char *a, const char *b) {
    int a0 = 0, a1 = 0, a2 = 0, b0 = 0, b1 = 0, b2 = 0;
    parse_semver_triplet(a, &a0, &a1, &a2);
    parse_semver_triplet(b, &b0, &b1, &b2);
    if (a0 != b0) return a0 < b0 ? -1 : 1;
    if (a1 != b1) return a1 < b1 ? -1 : 1;
    if (a2 != b2) return a2 < b2 ? -1 : 1;
    return 0;
}

static bool is_valid_rel_path(const char *s, bool allow_parent_escape) {
    if (!s || !s[0]) return false;
    if (s[0] == '/') return false;
    if (isalpha((unsigned char)s[0]) && s[1] == ':') return false;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '\\') return false;
    }
    if (!allow_parent_escape) {
        int depth = 0;
        const char *p = s;
        while (*p) {
            const char *sl = strchr(p, '/');
            size_t seg_len = sl ? (size_t)(sl - p) : strlen(p);
            if (seg_len == 2 && p[0] == '.' && p[1] == '.') {
                depth--;
                if (depth < 0) return false;
            } else if (seg_len > 0 && !(seg_len == 1 && p[0] == '.')) {
                depth++;
            }
            if (!sl) break;
            p = sl + 1;
        }
    }
    return true;
}

static bool is_valid_git_url(const char *s) {
    if (!s || !s[0]) return false;
    return strncmp(s, "https://", 8) == 0 ||
           strncmp(s, "http://", 7) == 0 ||
           strncmp(s, "ssh://", 6) == 0 ||
           strncmp(s, "file://", 7) == 0 ||
           strncmp(s, "git@", 4) == 0;
}

static bool is_valid_hex_rev(const char *s) {
    if (!s) return false;
    size_t n = strlen(s);
    if (n < 7 || n > 40) return false;
    for (size_t i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

/* =========================================================================
 * Value Parsing Helpers (Quoted Strings, Escapes, Inline Lists)
 * ========================================================================= */
static bool unescape_quoted(const char *s, size_t len, size_t *pos,
                            char *out, size_t cap, uint32_t ln, QudsDiagList *diags) {
    size_t i = *pos;
    if (i >= len || s[i] != '"') return false;
    size_t start_col = i + 1;
    i++;
    size_t o = 0;
    while (i < len && s[i] != '"') {
        char c = s[i++];
        if (c == '\\') {
            if (i >= len) {
                quds_diag_errorf(diags, make_span(ln, (uint32_t)start_col, 1), "E307",
                                 "unterminated escape sequence in string");
                return false;
            }
            char e = s[i++];
            if (e == '"') c = '"';
            else if (e == '\\') c = '\\';
            else if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else {
                quds_diag_errorf(diags, make_span(ln, (uint32_t)i, 2), "E307",
                                 "unsupported escape '\\%c' (allowed: \\\", \\\\, \\n, \\t)", e);
                return false;
            }
        }
        if (o + 1 < cap) out[o++] = c;
    }
    if (i >= len || s[i] != '"') {
        quds_diag_errorf(diags, make_span(ln, (uint32_t)start_col, 1), "E307",
                         "unterminated string literal");
        return false;
    }
    out[o] = '\0';
    *pos = i + 1;
    return true;
}

/* Strip trailing `# comment` (only after >= 1 space outside quotes) and trim right spaces. */
static size_t strip_line_comment(const char *s, size_t len) {
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n')) len--;
    bool in_q = false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '"' && (i == 0 || s[i - 1] != '\\')) {
            in_q = !in_q;
        } else if (!in_q && c == '#') {
            if (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t') {
                len = i;
                break;
            }
        }
    }
    while (len > 0 && s[len - 1] == ' ') len--;
    return len;
}

static bool parse_single_value(const char *s, size_t len, char *out, size_t cap,
                               uint32_t ln, uint32_t col_base, QudsDiagList *diags) {
    size_t i = 0;
    while (i < len && s[i] == ' ') i++;
    while (len > i && s[len - 1] == ' ') len--;
    if (i >= len) {
        out[0] = '\0';
        return true;
    }
    if (s[i] == '"') {
        size_t p = i;
        if (!unescape_quoted(s, len, &p, out, cap, ln, diags)) return false;
        while (p < len && s[p] == ' ') p++;
        if (p < len) {
            quds_diag_errorf(diags, make_span(ln, col_base + (uint32_t)p, (uint32_t)(len - p)), "E307",
                             "unexpected characters after closing quote");
            return false;
        }
        return true;
    }
    copy_str(out, cap, s + i, len - i);
    return true;
}

/* Parse a space-separated list of bare or quoted items on a single line. */
static bool parse_inline_list(const char *s, size_t len, char items[][256], size_t max_items,
                              size_t *count, uint32_t ln, uint32_t col_base, QudsDiagList *diags) {
    size_t i = 0;
    while (i < len) {
        while (i < len && s[i] == ' ') i++;
        if (i >= len) break;
        char item[256];
        if (s[i] == '"') {
            if (!unescape_quoted(s, len, &i, item, sizeof(item), ln, diags)) return false;
            if (i < len && s[i] != ' ') {
                quds_diag_errorf(diags, make_span(ln, col_base + (uint32_t)i, 1), "E307",
                                 "expected space after quoted list item");
                return false;
            }
        } else {
            size_t st = i;
            while (i < len && s[i] != ' ') i++;
            copy_str(item, sizeof(item), s + st, i - st);
        }
        if (*count < max_items) {
            copy_cstr(items[*count], 256, item);
            (*count)++;
        }
    }
    return true;
}

/* =========================================================================
 * `quds.spec` Strict Parser & Schema Validator (Draft v1 Spec)
 * ========================================================================= */
typedef enum SpecBlockKind {
    BLK_ROOT = 0,
    BLK_PACKAGE,
    BLK_BUILD,
    BLK_DEPS,
    BLK_DEP_ITEM,
    BLK_EXPORTS,
    BLK_TARGET,
    BLK_LIST
} SpecBlockKind;

typedef enum SpecListKey {
    LKEY_NONE = 0,
    LKEY_AUTHORS,
    LKEY_INCLUDE_DIRS,
    LKEY_C_SOURCES,
    LKEY_ASM_SOURCES,
    LKEY_LINKS,
    LKEY_CFLAGS,
    LKEY_LDFLAGS
} SpecListKey;

static bool is_list_key_build(const char *k, SpecListKey *out_lk) {
    if (strcmp(k, "include_dirs") == 0) { *out_lk = LKEY_INCLUDE_DIRS; return true; }
    if (strcmp(k, "c_sources") == 0)    { *out_lk = LKEY_C_SOURCES; return true; }
    if (strcmp(k, "asm_sources") == 0)  { *out_lk = LKEY_ASM_SOURCES; return true; }
    if (strcmp(k, "links") == 0)        { *out_lk = LKEY_LINKS; return true; }
    if (strcmp(k, "cflags") == 0)       { *out_lk = LKEY_CFLAGS; return true; }
    if (strcmp(k, "ldflags") == 0)      { *out_lk = LKEY_LDFLAGS; return true; }
    return false;
}

static bool append_list_item(QudsManifest *m, QudsTargetConfig *tc, SpecListKey lk,
                             const char *val, uint32_t ln, uint32_t col, QudsDiagList *diags) {
    if (lk == LKEY_INCLUDE_DIRS || lk == LKEY_C_SOURCES || lk == LKEY_ASM_SOURCES) {
        if (!is_valid_rel_path(val, false)) {
            quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(val)), "E312",
                             "path '%s' must be relative and stay inside package root", val);
            return false;
        }
    }
    if (lk == LKEY_AUTHORS) {
        if (m->author_count < 16) copy_cstr(m->authors[m->author_count++], 128, val);
        return true;
    }
    if (tc) {
        if (lk == LKEY_INCLUDE_DIRS && tc->include_dir_count < 32)
            copy_cstr(tc->include_dirs[tc->include_dir_count++], 256, val);
        else if (lk == LKEY_C_SOURCES && tc->c_source_count < 32)
            copy_cstr(tc->c_sources[tc->c_source_count++], 256, val);
        else if (lk == LKEY_ASM_SOURCES && tc->asm_source_count < 32)
            copy_cstr(tc->asm_sources[tc->asm_source_count++], 256, val);
        else if (lk == LKEY_LINKS && tc->link_count < 32)
            copy_cstr(tc->links[tc->link_count++], 128, val);
        else if (lk == LKEY_CFLAGS && tc->cflag_count < 32)
            copy_cstr(tc->cflags[tc->cflag_count++], 128, val);
        else if (lk == LKEY_LDFLAGS && tc->ldflag_count < 32)
            copy_cstr(tc->ldflags[tc->ldflag_count++], 128, val);
        return true;
    }
    if (lk == LKEY_INCLUDE_DIRS && m->include_dir_count < 32)
        copy_cstr(m->include_dirs[m->include_dir_count++], 256, val);
    else if (lk == LKEY_C_SOURCES && m->c_source_count < 32)
        copy_cstr(m->c_sources[m->c_source_count++], 256, val);
    else if (lk == LKEY_ASM_SOURCES && m->asm_source_count < 32)
        copy_cstr(m->asm_sources[m->asm_source_count++], 256, val);
    else if (lk == LKEY_LINKS && m->link_count < 32)
        copy_cstr(m->links[m->link_count++], 128, val);
    else if (lk == LKEY_CFLAGS && m->cflag_count < 32)
        copy_cstr(m->cflags[m->cflag_count++], 128, val);
    else if (lk == LKEY_LDFLAGS && m->ldflag_count < 32)
        copy_cstr(m->ldflags[m->ldflag_count++], 128, val);
    return true;
}

typedef struct BlockFrame {
    SpecBlockKind kind;
    int level;
    uint32_t open_line;
    uint32_t open_col;
    bool got_child;
    QudsTargetConfig *tc;
    QudsManifestDep *dep;
    SpecListKey list_key;
    char seen_keys[32][64];
    size_t seen_count;
} BlockFrame;

static bool block_mark_key(BlockFrame *f, const char *key, uint32_t ln, uint32_t col, QudsDiagList *diags) {
    for (size_t i = 0; i < f->seen_count; i++) {
        if (strcmp(f->seen_keys[i], key) == 0) {
            quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E305",
                             "duplicate key '%s'", key);
            return false;
        }
    }
    if (f->seen_count < 32) {
        copy_cstr(f->seen_keys[f->seen_count++], 64, key);
    }
    return true;
}

static void validate_dep_block(const QudsManifestDep *d, uint32_t ln, QudsDiagList *diags) {
    if (!d) return;
    int ref_cnt = (d->git_tag[0] ? 1 : 0) + (d->git_branch[0] ? 1 : 0) + (d->git_rev[0] ? 1 : 0);
    if (d->source_kind == DEP_SRC_NONE) {
        quds_diag_errorf(diags, make_span(ln, 1, 1), "E314",
                         "dependency '%s' must specify a source ('path' or 'git')", d->name);
    }
    if (d->source_kind != DEP_SRC_GIT && (ref_cnt > 0 || d->subdir[0])) {
        quds_diag_errorf(diags, make_span(ln, 1, 1), "E315",
                         "dependency '%s' uses git-only keys ('tag'/'branch'/'rev'/'subdir') without 'git'",
                         d->name);
    }
    if (ref_cnt > 1) {
        quds_diag_errorf(diags, make_span(ln, 1, 1), "E315",
                         "dependency '%s' may specify at most one of 'tag', 'branch', or 'rev'",
                         d->name);
    }
}

bool quds_spec_parse_source(const QudsSource *src, QudsManifest *out, QudsDiagList *diags) {
    memset(out, 0, sizeof(*out));
    out->cycle_check = true;
    if (src->filename) copy_cstr(out->loaded_path, sizeof(out->loaded_path), src->filename);

    /* Reject UTF-8 BOM */
    if (src->length >= 3 &&
        (unsigned char)src->text[0] == 0xEF &&
        (unsigned char)src->text[1] == 0xBB &&
        (unsigned char)src->text[2] == 0xBF) {
        quds_diag_errorf(diags, make_span(1, 1, 1), "E301",
                         "UTF-8 BOM is not allowed in quds.spec");
        return false;
    }

    static const char *const ROOT_KEYS[] = { "package", "build", "dependencies", "exports", "target" };
    static const char *const PKG_KEYS[]  = { "name", "version", "entry", "lib", "description", "license", "authors", "quds" };
    static const char *const BLD_KEYS[]  = { "opt", "cc", "freestanding", "shared", "cycle_check", "linker_script", "include_dirs", "c_sources", "asm_sources", "links", "cflags", "ldflags" };
    static const char *const TGT_KEYS[]  = { "cc", "include_dirs", "c_sources", "asm_sources", "links", "cflags", "ldflags", "dependencies", "exports" };
    static const char *const DEP_KEYS[]  = { "path", "git", "tag", "branch", "rev", "subdir", "package", "version" };

    BlockFrame stack[8];
    int sp = 0;
    memset(&stack[0], 0, sizeof(stack[0]));
    stack[0].kind = BLK_ROOT;
    stack[0].level = -1;
    stack[0].got_child = true;

    bool prev_had_value = false;
    int prev_entry_level = -1;
    uint32_t prev_entry_line = 0;

    for (uint32_t ln = 1; ln <= src->line_count; ln++) {
        QudsStrView raw = quds_source_line(src, ln);
        size_t len = strip_line_comment(raw.data, raw.len);

        /* Measure leading indentation strictly (2 spaces per level; tabs/odd spaces -> E301) */
        size_t ind = 0;
        bool bad_tab = false;
        while (ind < len && (raw.data[ind] == ' ' || raw.data[ind] == '\t')) {
            if (raw.data[ind] == '\t') {
                bad_tab = true;
                break;
            }
            ind++;
        }
        if (bad_tab) {
            quds_diag_errorf(diags, make_span(ln, (uint32_t)ind + 1, 1), "E301",
                             "tab indentation is not allowed in quds.spec (use 2 spaces)");
            continue;
        }
        if (ind >= len) continue; /* blank or comment-only line */
        if ((ind % 2) != 0) {
            quds_diag_errorf(diags, make_span(ln, 1, (uint32_t)ind), "E301",
                             "odd indentation (%zu spaces); quds.spec requires 2 spaces per level", ind);
            continue;
        }
        int level = (int)(ind / 2);
        uint32_t col = (uint32_t)ind + 1;

        /* Structural check: entry with a value must not have children (E303) */
        if (prev_had_value && level > prev_entry_level) {
            quds_diag_errorf(diags, make_span(ln, col, (uint32_t)(len - ind)), "E303",
                             "entry on line %u already has a value and cannot have indented children",
                             prev_entry_line);
            continue;
        }

        /* Pop blocks that are at >= current level; validate empty blocks (E302) & dep blocks */
        while (sp > 0 && stack[sp].level >= level) {
            if (!stack[sp].got_child) {
                quds_diag_errorf(diags, make_span(stack[sp].open_line, stack[sp].open_col, 1), "E302",
                                 "block opened without indented children");
            }
            if (stack[sp].kind == BLK_DEP_ITEM) {
                validate_dep_block(stack[sp].dep, stack[sp].open_line, diags);
            }
            sp--;
        }

        /* Top block must be at level - 1 (exact +1 indentation jump) */
        if (level != stack[sp].level + 1) {
            const char *ls = raw.data + ind;
            size_t ll = len - ind;
            if (ll >= 2 && ls[0] == '-' && ls[1] == ' ' && level == prev_entry_level + 1) {
                quds_diag_errorf(diags, make_span(ln, col, 2), "E304",
                                 "'- item' is only valid under a list key");
            } else {
                quds_diag_errorf(diags, make_span(ln, 1, (uint32_t)ind), "E301",
                                 "unexpected indentation level %d (expected %d)", level, stack[sp].level + 1);
            }
            continue;
        }

        BlockFrame *cur = &stack[sp];
        cur->got_child = true;
        prev_had_value = false;
        prev_entry_level = level;
        prev_entry_line = ln;

        const char *line_s = raw.data + ind;
        size_t line_len = len - ind;

        /* 1. Multi-line list item: "- value" */
        if (line_len >= 2 && line_s[0] == '-' && line_s[1] == ' ') {
            if (cur->kind != BLK_LIST) {
                quds_diag_errorf(diags, make_span(ln, col, 2), "E304",
                                 "'- item' is only valid under a list key");
                continue;
            }
            char item_val[512];
            if (!parse_single_value(line_s + 2, line_len - 2, item_val, sizeof(item_val),
                                    ln, col + 2, diags)) {
                continue;
            }
            if (!item_val[0]) {
                quds_diag_errorf(diags, make_span(ln, col, 2), "E310",
                                 "empty list item after '-'");
                continue;
            }
            append_list_item(out, cur->tc, cur->list_key, item_val, ln, col + 2, diags);
            prev_had_value = true;
            continue;
        }

        if (cur->kind == BLK_LIST) {
            quds_diag_errorf(diags, make_span(ln, col, (uint32_t)line_len), "E304",
                             "expected '- item' inside list block");
            continue;
        }

        /* 2. Entry: key [ " " qualifier ] ":" [ " " value ] */
        size_t colon = 0;
        while (colon < line_len && line_s[colon] != ':') colon++;
        if (colon >= line_len) {
            quds_diag_errorf(diags, make_span(ln, col, (uint32_t)line_len), "E301",
                             "expected 'key: value' or 'block:'");
            continue;
        }

        /* Split header before ':' into key and optional qualifier */
        size_t hlen = colon;
        while (hlen > 0 && line_s[hlen - 1] == ' ') hlen--;
        char key[128] = {0};
        char qual[128] = {0};
        size_t sp_pos = 0;
        while (sp_pos < hlen && line_s[sp_pos] != ' ') sp_pos++;
        copy_str(key, sizeof(key), line_s, sp_pos);
        if (sp_pos < hlen) {
            size_t qs = sp_pos;
            while (qs < hlen && line_s[qs] == ' ') qs++;
            copy_str(qual, sizeof(qual), line_s + qs, hlen - qs);
        }

        if (!is_valid_name(key)) {
            quds_diag_errorf(diags, make_span(ln, col, (uint32_t)sp_pos), "E306",
                             "invalid key '%s' (keys must match [a-z][a-z0-9_]*)", key);
            continue;
        }

        const char *val_raw = line_s + colon + 1;
        size_t val_raw_len = line_len - (colon + 1);
        size_t vs = 0;
        while (vs < val_raw_len && val_raw[vs] == ' ') vs++;
        bool has_val = (vs < val_raw_len);
        uint32_t val_col = col + (uint32_t)(colon + 1 + vs);

        /* Dispatch based on enclosing block */
        if (cur->kind == BLK_ROOT) {
            if (strcmp(key, "target") == 0) {
                if (!qual[0]) {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)hlen), "E311",
                                     "expected target OS after 'target' (linux, windows, macos, android, wasm)");
                    continue;
                }
                QudsTargetConfig *tc = NULL;
                if (strcmp(qual, "linux") == 0) tc = &out->target_linux;
                else if (strcmp(qual, "windows") == 0) tc = &out->target_windows;
                else if (strcmp(qual, "macos") == 0) tc = &out->target_macos;
                else if (strcmp(qual, "android") == 0) tc = &out->target_android;
                else if (strcmp(qual, "wasm") == 0) tc = &out->target_wasm;
                else {
                    quds_diag_errorf(diags, make_span(ln, col + 7, (uint32_t)strlen(qual)), "E311",
                                     "unknown target OS '%s' (expected linux, windows, macos, android, or wasm)", qual);
                    continue;
                }
                char tkey[160];
                snprintf(tkey, sizeof(tkey), "target.%s", qual);
                block_mark_key(cur, tkey, ln, col, diags);
                if (has_val) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)(val_raw_len - vs)), "E303",
                                     "'target %s:' opens a block and cannot take an inline value", qual);
                    continue;
                }
                tc->present = true;
                if (sp + 1 < 8) {
                    BlockFrame *nf = &stack[++sp];
                    memset(nf, 0, sizeof(*nf));
                    nf->kind = BLK_TARGET;
                    nf->level = level;
                    nf->open_line = ln;
                    nf->open_col = col;
                    nf->tc = tc;
                }
                continue;
            }
            if (qual[0]) {
                quds_diag_errorf(diags, make_span(ln, col, (uint32_t)hlen), "E306",
                                 "unexpected qualifier '%s' on '%s'", qual, key);
                continue;
            }
            if (strcmp(key, "package") == 0 || strcmp(key, "build") == 0 ||
                strcmp(key, "dependencies") == 0 || strcmp(key, "exports") == 0) {
                block_mark_key(cur, key, ln, col, diags);
                if (has_val) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)(val_raw_len - vs)), "E303",
                                     "'%s:' opens a block and cannot take an inline value", key);
                    continue;
                }
                if (sp + 1 < 8) {
                    BlockFrame *nf = &stack[++sp];
                    memset(nf, 0, sizeof(*nf));
                    nf->kind = (strcmp(key, "package") == 0) ? BLK_PACKAGE :
                               (strcmp(key, "build") == 0) ? BLK_BUILD :
                               (strcmp(key, "exports") == 0) ? BLK_EXPORTS : BLK_DEPS;
                    nf->level = level;
                    nf->open_line = ln;
                    nf->open_col = col;
                }
            } else {
                const char *sug = suggest_key(key, ROOT_KEYS, sizeof(ROOT_KEYS) / sizeof(ROOT_KEYS[0]));
                if (sug) {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E306",
                                     "unknown top-level block '%s' (did you mean '%s'?)", key, sug);
                } else {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E306",
                                     "unknown top-level block '%s'", key);
                }
            }
            continue;
        }

        if (qual[0]) {
            quds_diag_errorf(diags, make_span(ln, col, (uint32_t)hlen), "E306",
                             "unexpected qualifier '%s' on key '%s'", qual, key);
            continue;
        }

        if (cur->kind == BLK_PACKAGE) {
            if (!block_mark_key(cur, key, ln, col, diags)) continue;
            if (strcmp(key, "authors") == 0) {
                if (!has_val) {
                    if (sp + 1 < 8) {
                        BlockFrame *nf = &stack[++sp];
                        memset(nf, 0, sizeof(*nf));
                        nf->kind = BLK_LIST;
                        nf->level = level;
                        nf->open_line = ln;
                        nf->open_col = col;
                        nf->list_key = LKEY_AUTHORS;
                    }
                } else {
                    char items[16][256];
                    size_t ic = 0;
                    if (parse_inline_list(val_raw + vs, val_raw_len - vs, items, 16, &ic, ln, val_col, diags)) {
                        for (size_t k = 0; k < ic; k++) append_list_item(out, NULL, LKEY_AUTHORS, items[k], ln, val_col, diags);
                    }
                    prev_had_value = true;
                }
                continue;
            }
            char v[512];
            if (!has_val) {
                quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E310",
                                 "package.%s requires a value", key);
                continue;
            }
            if (!parse_single_value(val_raw + vs, val_raw_len - vs, v, sizeof(v), ln, val_col, diags)) continue;
            prev_had_value = true;
            if (strcmp(key, "name") == 0) {
                if (!is_valid_name(v)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                     "package.name: expected [a-z][a-z0-9_]*, found '%s'", v);
                } else {
                    copy_cstr(out->name, sizeof(out->name), v);
                }
            } else if (strcmp(key, "version") == 0) {
                if (!parse_semver_triplet(v, NULL, NULL, NULL)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                     "package.version: expected MAJOR.MINOR.PATCH, found '%s'", v);
                } else {
                    copy_cstr(out->version, sizeof(out->version), v);
                }
            } else if (strcmp(key, "entry") == 0) {
                if (!is_valid_rel_path(v, false)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E312",
                                     "package.entry: path '%s' must be relative and inside package root", v);
                } else {
                    copy_cstr(out->entry, sizeof(out->entry), v);
                }
            } else if (strcmp(key, "lib") == 0) {
                if (!is_valid_rel_path(v, false)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E312",
                                     "package.lib: path '%s' must be relative and inside package root", v);
                } else {
                    copy_cstr(out->lib, sizeof(out->lib), v);
                }
            } else if (strcmp(key, "description") == 0) {
                copy_cstr(out->description, sizeof(out->description), v);
            } else if (strcmp(key, "license") == 0) {
                copy_cstr(out->license, sizeof(out->license), v);
            } else if (strcmp(key, "quds") == 0) {
                if (!parse_semver_triplet(v, NULL, NULL, NULL)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                     "package.quds: expected MAJOR.MINOR.PATCH, found '%s'", v);
                } else {
                    copy_cstr(out->quds_min_version, sizeof(out->quds_min_version), v);
                    if (compare_semver(QUDS_COMPILER_VERSION, v) < 0) {
                        quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E320",
                                         "package requires quds >= %s (current compiler is %s)",
                                         v, QUDS_COMPILER_VERSION);
                    }
                }
            } else {
                const char *sug = suggest_key(key, PKG_KEYS, sizeof(PKG_KEYS) / sizeof(PKG_KEYS[0]));
                if (sug) {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E306",
                                     "unknown key '%s' in 'package' (did you mean '%s'?)", key, sug);
                } else {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E306",
                                     "unknown key '%s' in 'package'", key);
                }
            }
            continue;
        }

        if (cur->kind == BLK_BUILD || cur->kind == BLK_TARGET) {
            bool is_tgt = (cur->kind == BLK_TARGET);
            QudsTargetConfig *tc = cur->tc;
            if (!block_mark_key(cur, key, ln, col, diags)) continue;

            if (is_tgt && (strcmp(key, "dependencies") == 0 || strcmp(key, "exports") == 0)) {
                if (has_val) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)(val_raw_len - vs)), "E303",
                                     "'%s:' opens a block and cannot take an inline value", key);
                    continue;
                }
                if (sp + 1 < 8) {
                    BlockFrame *nf = &stack[++sp];
                    memset(nf, 0, sizeof(*nf));
                    nf->kind = (strcmp(key, "exports") == 0) ? BLK_EXPORTS : BLK_DEPS;
                    nf->level = level;
                    nf->open_line = ln;
                    nf->open_col = col;
                    nf->tc = tc;
                }
                continue;
            }

            SpecListKey lk = LKEY_NONE;
            if (is_list_key_build(key, &lk)) {
                if (!has_val) {
                    if (sp + 1 < 8) {
                        BlockFrame *nf = &stack[++sp];
                        memset(nf, 0, sizeof(*nf));
                        nf->kind = BLK_LIST;
                        nf->level = level;
                        nf->open_line = ln;
                        nf->open_col = col;
                        nf->tc = tc;
                        nf->list_key = lk;
                    }
                } else {
                    char items[32][256];
                    size_t ic = 0;
                    if (parse_inline_list(val_raw + vs, val_raw_len - vs, items, 32, &ic, ln, val_col, diags)) {
                        for (size_t k = 0; k < ic; k++) {
                            append_list_item(out, tc, lk, items[k], ln, val_col, diags);
                        }
                    }
                    prev_had_value = true;
                }
                continue;
            }

            char v[512];
            if (!has_val) {
                quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E310",
                                 "%s.%s requires a value", is_tgt ? "target" : "build", key);
                continue;
            }
            if (!parse_single_value(val_raw + vs, val_raw_len - vs, v, sizeof(v), ln, val_col, diags)) continue;
            prev_had_value = true;

            if (strcmp(key, "cc") == 0) {
                if (tc) copy_cstr(tc->cc, sizeof(tc->cc), v);
                else copy_cstr(out->cc, sizeof(out->cc), v);
            } else if (!is_tgt && strcmp(key, "opt") == 0) {
                if (strcmp(v, "debug") != 0 && strcmp(v, "release") != 0 && strcmp(v, "size") != 0) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                     "build.opt: expected 'debug', 'release', or 'size', found '%s'", v);
                } else {
                    copy_cstr(out->opt, sizeof(out->opt), v);
                }
            } else if (!is_tgt && strcmp(key, "freestanding") == 0) {
                if (strcmp(v, "true") == 0) { out->has_freestanding = true; out->freestanding = true; }
                else if (strcmp(v, "false") == 0) { out->has_freestanding = true; out->freestanding = false; }
                else quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                      "build.freestanding: expected 'true' or 'false', found '%s'", v);
            } else if (!is_tgt && strcmp(key, "shared") == 0) {
                if (strcmp(v, "true") == 0) { out->has_shared = true; out->shared = true; }
                else if (strcmp(v, "false") == 0) { out->has_shared = true; out->shared = false; }
                else quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                      "build.shared: expected 'true' or 'false', found '%s'", v);
            } else if (!is_tgt && strcmp(key, "cycle_check") == 0) {
                if (strcmp(v, "true") == 0) { out->has_cycle_check = true; out->cycle_check = true; }
                else if (strcmp(v, "false") == 0) { out->has_cycle_check = true; out->cycle_check = false; }
                else quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                      "build.cycle_check: expected 'true' or 'false', found '%s'", v);
            } else if (!is_tgt && strcmp(key, "linker_script") == 0) {
                if (!is_valid_rel_path(v, false)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E312",
                                     "build.linker_script: path '%s' must be relative and inside package root", v);
                } else {
                    copy_cstr(out->linker_script, sizeof(out->linker_script), v);
                }
            } else {
                const char *const *tbl = is_tgt ? TGT_KEYS : BLD_KEYS;
                size_t tcnt = is_tgt ? (sizeof(TGT_KEYS) / sizeof(TGT_KEYS[0])) : (sizeof(BLD_KEYS) / sizeof(BLD_KEYS[0]));
                const char *sug = suggest_key(key, tbl, tcnt);
                if (sug) {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E306",
                                     "unknown key '%s' in '%s' (did you mean '%s'?)",
                                     key, is_tgt ? "target" : "build", sug);
                } else {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E306",
                                     "unknown key '%s' in '%s'", key, is_tgt ? "target" : "build");
                }
            }
            continue;
        }

        if (cur->kind == BLK_EXPORTS) {
            if (!block_mark_key(cur, key, ln, col, diags)) continue;
            if (!has_val) {
                quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E310",
                                 "export '%s' requires a relative path value", key);
                continue;
            }
            char v[512];
            if (!parse_single_value(val_raw + vs, val_raw_len - vs, v, sizeof(v), ln, val_col, diags)) continue;
            prev_had_value = true;
            if (!is_valid_rel_path(v, false)) {
                quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E312",
                                 "export '%s': path '%s' must be relative and inside package root", key, v);
                continue;
            }
            QudsManifestExport *arr = cur->tc ? cur->tc->exports : out->exports;
            size_t *cnt = cur->tc ? &cur->tc->export_count : &out->export_count;
            size_t cap = cur->tc ? 32 : 64;
            if (*cnt >= cap) {
                quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E310",
                                 "too many exports (max %zu)", cap);
                continue;
            }
            QudsManifestExport *e = &arr[(*cnt)++];
            memset(e, 0, sizeof(*e));
            copy_cstr(e->name, sizeof(e->name), key);
            copy_cstr(e->path, sizeof(e->path), v);
            continue;
        }

        if (cur->kind == BLK_DEPS) {
            if (!block_mark_key(cur, key, ln, col, diags)) continue;
            if (has_val) {
                quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)(val_raw_len - vs)), "E303",
                                 "dependency '%s:' must open a block with 'path:' or 'git:'", key);
                continue;
            }
            QudsManifestDep *arr = cur->tc ? cur->tc->deps : out->deps;
            size_t *cnt = cur->tc ? &cur->tc->dep_count : &out->dep_count;
            size_t cap = cur->tc ? 16 : 32;
            if (*cnt >= cap) {
                quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E310",
                                 "too many dependencies (max %zu)", cap);
                continue;
            }
            QudsManifestDep *dep = &arr[(*cnt)++];
            memset(dep, 0, sizeof(*dep));
            copy_cstr(dep->name, sizeof(dep->name), key);
            if (sp + 1 < 8) {
                BlockFrame *nf = &stack[++sp];
                memset(nf, 0, sizeof(*nf));
                nf->kind = BLK_DEP_ITEM;
                nf->level = level;
                nf->open_line = ln;
                nf->open_col = col;
                nf->tc = cur->tc;
                nf->dep = dep;
            }
            continue;
        }

        if (cur->kind == BLK_DEP_ITEM) {
            if (!block_mark_key(cur, key, ln, col, diags)) continue;
            QudsManifestDep *d = cur->dep;
            if (!has_val) {
                quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E310",
                                 "dependencies.%s.%s requires a value", d->name, key);
                continue;
            }
            char v[512];
            if (!parse_single_value(val_raw + vs, val_raw_len - vs, v, sizeof(v), ln, val_col, diags)) continue;
            prev_had_value = true;

            if (strcmp(key, "path") == 0) {
                if (d->source_kind != DEP_SRC_NONE) {
                    quds_diag_errorf(diags, make_span(ln, col, 4), "E314",
                                     "dependency '%s' cannot specify both 'path' and 'git'", d->name);
                } else if (!is_valid_rel_path(v, true)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E312",
                                     "dependency path '%s' must be relative with forward slashes", v);
                } else {
                    d->source_kind = DEP_SRC_PATH;
                    copy_cstr(d->path, sizeof(d->path), v);
                }
            } else if (strcmp(key, "git") == 0) {
                if (d->source_kind != DEP_SRC_NONE) {
                    quds_diag_errorf(diags, make_span(ln, col, 3), "E314",
                                     "dependency '%s' cannot specify both 'path' and 'git'", d->name);
                } else if (!is_valid_git_url(v)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                     "dependencies.%s.git: expected https://, ssh://, git@, or file:// URL, found '%s'",
                                     d->name, v);
                } else {
                    d->source_kind = DEP_SRC_GIT;
                    copy_cstr(d->git_url, sizeof(d->git_url), v);
                }
            } else if (strcmp(key, "tag") == 0) {
                copy_cstr(d->git_tag, sizeof(d->git_tag), v);
            } else if (strcmp(key, "branch") == 0) {
                copy_cstr(d->git_branch, sizeof(d->git_branch), v);
            } else if (strcmp(key, "rev") == 0) {
                if (!is_valid_hex_rev(v)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                     "dependencies.%s.rev: expected 7..40 hex characters, found '%s'", d->name, v);
                } else {
                    copy_cstr(d->git_rev, sizeof(d->git_rev), v);
                }
            } else if (strcmp(key, "subdir") == 0) {
                if (!is_valid_rel_path(v, false)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E312",
                                     "dependencies.%s.subdir: path '%s' must be relative and inside repository", d->name, v);
                } else {
                    copy_cstr(d->subdir, sizeof(d->subdir), v);
                }
            } else if (strcmp(key, "package") == 0) {
                if (!is_valid_name(v)) {
                    quds_diag_errorf(diags, make_span(ln, val_col, (uint32_t)strlen(v)), "E310",
                                     "dependencies.%s.package: expected [a-z][a-z0-9_]*, found '%s'", d->name, v);
                } else {
                    copy_cstr(d->package_name, sizeof(d->package_name), v);
                }
            } else if (strcmp(key, "version") == 0) {
                quds_diag_errorf(diags, make_span(ln, col, 7), "E316",
                                 "registry dependency 'version' is reserved for a future release (use 'path:' or 'git:')");
            } else {
                const char *sug = suggest_key(key, DEP_KEYS, sizeof(DEP_KEYS) / sizeof(DEP_KEYS[0]));
                if (sug) {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E306",
                                     "unknown key '%s' in dependency '%s' (did you mean '%s'?)", key, d->name, sug);
                } else {
                    quds_diag_errorf(diags, make_span(ln, col, (uint32_t)strlen(key)), "E306",
                                     "unknown key '%s' in dependency '%s'", key, d->name);
                }
            }
            continue;
        }
    }

    /* Close remaining open blocks at EOF */
    while (sp > 0) {
        if (!stack[sp].got_child) {
            quds_diag_errorf(diags, make_span(stack[sp].open_line, stack[sp].open_col, 1), "E302",
                             "block opened without indented children");
        }
        if (stack[sp].kind == BLK_DEP_ITEM) {
            validate_dep_block(stack[sp].dep, stack[sp].open_line, diags);
        }
        sp--;
    }

    /* Validate required package fields (E308) */
    if (!out->name[0]) {
        quds_diag_errorf(diags, make_span(1, 1, 1), "E308",
                         "missing required key 'package.name'");
    }
    if (!out->version[0]) {
        quds_diag_errorf(diags, make_span(1, 1, 1), "E308",
                         "missing required key 'package.version'");
    }
    if (!out->entry[0] && !out->lib[0]) {
        quds_diag_errorf(diags, make_span(1, 1, 1), "E308",
                         "package must define at least one of 'package.entry' or 'package.lib'");
    }

    /* Validate target deps do not duplicate global deps (E318) */
    const QudsTargetConfig *targets[5] = {
        &out->target_linux, &out->target_windows, &out->target_macos,
        &out->target_android, &out->target_wasm
    };
    const char *tnames[5] = { "linux", "windows", "macos", "android", "wasm" };
    for (int t = 0; t < 5; t++) {
        for (size_t i = 0; i < targets[t]->dep_count; i++) {
            for (size_t j = 0; j < out->dep_count; j++) {
                if (strcmp(targets[t]->deps[i].name, out->deps[j].name) == 0) {
                    quds_diag_errorf(diags, make_span(1, 1, 1), "E318",
                                     "dependency '%s' is declared both in 'dependencies' and 'target %s.dependencies'",
                                     targets[t]->deps[i].name, tnames[t]);
                }
            }
        }
    }

    return !quds_diag_has_errors(diags);
}

/* =========================================================================
 * Legacy `quds.toml` Parser (Supported for 1 Release with Warning W300)
 * ========================================================================= */
static bool toml_parse_quoted(const char *s, size_t len, size_t *pos, char *out, size_t cap) {
    size_t i = skip_ws(s, len, *pos);
    if (i >= len || s[i] != '"') return false;
    i++;
    size_t start = i;
    while (i < len && s[i] != '"') i++;
    if (i >= len) return false;
    copy_str(out, cap, s + start, i - start);
    *pos = i + 1;
    return true;
}

static void toml_parse_array(const char *s, size_t len, size_t pos,
                             char *arr_base, size_t stride, size_t max_items, size_t *count) {
    size_t i = skip_ws(s, len, pos);
    if (i >= len || s[i] != '[') return;
    i++;
    while (i < len) {
        i = skip_ws(s, len, i);
        if (i >= len || s[i] == ']') break;
        char item[256];
        if (toml_parse_quoted(s, len, &i, item, sizeof(item))) {
            if (*count < max_items) {
                char *dst = arr_base + (*count) * stride;
                copy_cstr(dst, stride, item);
                (*count)++;
            }
        } else {
            break;
        }
        i = skip_ws(s, len, i);
        if (i < len && s[i] == ',') i++;
    }
}

static bool parse_inline_kv_str(const char *s, size_t len, const char *field, char *out, size_t cap) {
    size_t flen = strlen(field);
    for (size_t i = 0; i + flen < len; i++) {
        if (memcmp(s + i, field, flen) == 0 &&
            (i == 0 || (!isalnum((unsigned char)s[i - 1]) && s[i - 1] != '_'))) {
            size_t p = skip_ws(s, len, i + flen);
            if (p < len && s[p] == '=') {
                p++;
                return toml_parse_quoted(s, len, &p, out, cap);
            }
        }
    }
    return false;
}

static bool parse_legacy_toml_source(const QudsSource *src, QudsManifest *out) {
    memset(out, 0, sizeof(*out));
    out->cycle_check = true;
    out->is_legacy_toml = true;
    if (src->filename) copy_cstr(out->loaded_path, sizeof(out->loaded_path), src->filename);

    enum {
        SEC_NONE = 0, SEC_PACKAGE, SEC_BUILD, SEC_DEPS,
        SEC_TARGET_LINUX, SEC_TARGET_WINDOWS, SEC_TARGET_MACOS, SEC_TARGET_ANDROID, SEC_TARGET_WASM,
        SEC_TARGET_LINUX_DEPS, SEC_TARGET_WINDOWS_DEPS, SEC_TARGET_MACOS_DEPS, SEC_TARGET_ANDROID_DEPS, SEC_TARGET_WASM_DEPS
    } sec = SEC_NONE;

    for (uint32_t ln = 1; ln <= src->line_count; ln++) {
        QudsStrView lv = quds_source_line(src, ln);
        size_t len = lv.len;
        bool in_q = false;
        for (size_t k = 0; k < lv.len; k++) {
            if (lv.data[k] == '"') in_q = !in_q;
            else if (!in_q && lv.data[k] == '#') { len = k; break; }
        }
        size_t i = skip_ws(lv.data, len, 0);
        if (i >= len) continue;

        if (lv.data[i] == '[') {
            i++;
            size_t sstart = i;
            while (i < len && lv.data[i] != ']') i++;
            QudsStrView sname = quds_sv_from_parts(lv.data + sstart, i - sstart);
            if (quds_sv_eq_cstr(sname, "package")) sec = SEC_PACKAGE;
            else if (quds_sv_eq_cstr(sname, "build")) sec = SEC_BUILD;
            else if (quds_sv_eq_cstr(sname, "dependencies")) sec = SEC_DEPS;
            else if (quds_sv_eq_cstr(sname, "target.linux")) { sec = SEC_TARGET_LINUX; out->target_linux.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.windows")) { sec = SEC_TARGET_WINDOWS; out->target_windows.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.macos")) { sec = SEC_TARGET_MACOS; out->target_macos.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.android")) { sec = SEC_TARGET_ANDROID; out->target_android.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.wasm")) { sec = SEC_TARGET_WASM; out->target_wasm.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.linux.dependencies")) { sec = SEC_TARGET_LINUX_DEPS; out->target_linux.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.windows.dependencies")) { sec = SEC_TARGET_WINDOWS_DEPS; out->target_windows.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.macos.dependencies")) { sec = SEC_TARGET_MACOS_DEPS; out->target_macos.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.android.dependencies")) { sec = SEC_TARGET_ANDROID_DEPS; out->target_android.present = true; }
            else if (quds_sv_eq_cstr(sname, "target.wasm.dependencies")) { sec = SEC_TARGET_WASM_DEPS; out->target_wasm.present = true; }
            else sec = SEC_NONE;
            continue;
        }

        size_t kstart = i;
        while (i < len && (isalnum((unsigned char)lv.data[i]) || lv.data[i] == '_' || lv.data[i] == '-')) i++;
        size_t klen = i - kstart;
        if (klen == 0) continue;
        QudsStrView key = quds_sv_from_parts(lv.data + kstart, klen);
        i = skip_ws(lv.data, len, i);
        if (i >= len || lv.data[i] != '=') continue;
        i = skip_ws(lv.data, len, i + 1);

        if (sec == SEC_PACKAGE || sec == SEC_NONE) {
            if (quds_sv_eq_cstr(key, "name")) toml_parse_quoted(lv.data, len, &i, out->name, sizeof(out->name));
            else if (quds_sv_eq_cstr(key, "version")) toml_parse_quoted(lv.data, len, &i, out->version, sizeof(out->version));
            else if (quds_sv_eq_cstr(key, "entry")) toml_parse_quoted(lv.data, len, &i, out->entry, sizeof(out->entry));
            else if (quds_sv_eq_cstr(key, "lib")) toml_parse_quoted(lv.data, len, &i, out->lib, sizeof(out->lib));
            else if (quds_sv_eq_cstr(key, "description")) toml_parse_quoted(lv.data, len, &i, out->description, sizeof(out->description));
            else if (quds_sv_eq_cstr(key, "license")) toml_parse_quoted(lv.data, len, &i, out->license, sizeof(out->license));
            else if (quds_sv_eq_cstr(key, "authors")) toml_parse_array(lv.data, len, i, &out->authors[0][0], sizeof(out->authors[0]), 16, &out->author_count);
        } else if (sec == SEC_BUILD) {
            if (quds_sv_eq_cstr(key, "cc")) toml_parse_quoted(lv.data, len, &i, out->cc, sizeof(out->cc));
            else if (quds_sv_eq_cstr(key, "opt")) toml_parse_quoted(lv.data, len, &i, out->opt, sizeof(out->opt));
            else if (quds_sv_eq_cstr(key, "cycle_check")) {
                if (i + 5 <= len && memcmp(lv.data + i, "false", 5) == 0) { out->has_cycle_check = true; out->cycle_check = false; }
                else if (i + 4 <= len && memcmp(lv.data + i, "true", 4) == 0) { out->has_cycle_check = true; out->cycle_check = true; }
            } else if (quds_sv_eq_cstr(key, "freestanding")) {
                if (i + 5 <= len && memcmp(lv.data + i, "false", 5) == 0) { out->has_freestanding = true; out->freestanding = false; }
                else if (i + 4 <= len && memcmp(lv.data + i, "true", 4) == 0) { out->has_freestanding = true; out->freestanding = true; }
            } else if (quds_sv_eq_cstr(key, "shared")) {
                if (i + 5 <= len && memcmp(lv.data + i, "false", 5) == 0) { out->has_shared = true; out->shared = false; }
                else if (i + 4 <= len && memcmp(lv.data + i, "true", 4) == 0) { out->has_shared = true; out->shared = true; }
            } else if (quds_sv_eq_cstr(key, "linker_script")) toml_parse_quoted(lv.data, len, &i, out->linker_script, sizeof(out->linker_script));
            else if (quds_sv_eq_cstr(key, "links")) toml_parse_array(lv.data, len, i, &out->links[0][0], sizeof(out->links[0]), 32, &out->link_count);
            else if (quds_sv_eq_cstr(key, "include_dirs")) toml_parse_array(lv.data, len, i, &out->include_dirs[0][0], sizeof(out->include_dirs[0]), 32, &out->include_dir_count);
            else if (quds_sv_eq_cstr(key, "c_sources")) toml_parse_array(lv.data, len, i, &out->c_sources[0][0], sizeof(out->c_sources[0]), 32, &out->c_source_count);
            else if (quds_sv_eq_cstr(key, "asm_sources")) toml_parse_array(lv.data, len, i, &out->asm_sources[0][0], sizeof(out->asm_sources[0]), 32, &out->asm_source_count);
            else if (quds_sv_eq_cstr(key, "cflags")) toml_parse_array(lv.data, len, i, &out->cflags[0][0], sizeof(out->cflags[0]), 32, &out->cflag_count);
            else if (quds_sv_eq_cstr(key, "ldflags")) toml_parse_array(lv.data, len, i, &out->ldflags[0][0], sizeof(out->ldflags[0]), 32, &out->ldflag_count);
        } else if (sec >= SEC_TARGET_LINUX && sec <= SEC_TARGET_WASM) {
            QudsTargetConfig *tc = (sec == SEC_TARGET_LINUX) ? &out->target_linux :
                                   (sec == SEC_TARGET_WINDOWS) ? &out->target_windows :
                                   (sec == SEC_TARGET_MACOS) ? &out->target_macos :
                                   (sec == SEC_TARGET_ANDROID) ? &out->target_android : &out->target_wasm;
            if (quds_sv_eq_cstr(key, "cc")) toml_parse_quoted(lv.data, len, &i, tc->cc, sizeof(tc->cc));
            else if (quds_sv_eq_cstr(key, "links")) toml_parse_array(lv.data, len, i, &tc->links[0][0], sizeof(tc->links[0]), 32, &tc->link_count);
            else if (quds_sv_eq_cstr(key, "include_dirs")) toml_parse_array(lv.data, len, i, &tc->include_dirs[0][0], sizeof(tc->include_dirs[0]), 32, &tc->include_dir_count);
            else if (quds_sv_eq_cstr(key, "c_sources")) toml_parse_array(lv.data, len, i, &tc->c_sources[0][0], sizeof(tc->c_sources[0]), 32, &tc->c_source_count);
            else if (quds_sv_eq_cstr(key, "asm_sources")) toml_parse_array(lv.data, len, i, &tc->asm_sources[0][0], sizeof(tc->asm_sources[0]), 32, &tc->asm_source_count);
            else if (quds_sv_eq_cstr(key, "cflags")) toml_parse_array(lv.data, len, i, &tc->cflags[0][0], sizeof(tc->cflags[0]), 32, &tc->cflag_count);
            else if (quds_sv_eq_cstr(key, "ldflags")) toml_parse_array(lv.data, len, i, &tc->ldflags[0][0], sizeof(tc->ldflags[0]), 32, &tc->ldflag_count);
        } else if (sec == SEC_DEPS || (sec >= SEC_TARGET_LINUX_DEPS && sec <= SEC_TARGET_WASM_DEPS)) {
            QudsManifestDep *arr = out->deps;
            size_t *cnt = &out->dep_count;
            size_t cap = 32;
            if (sec == SEC_TARGET_LINUX_DEPS)        { arr = out->target_linux.deps; cnt = &out->target_linux.dep_count; cap = 16; }
            else if (sec == SEC_TARGET_WINDOWS_DEPS) { arr = out->target_windows.deps; cnt = &out->target_windows.dep_count; cap = 16; }
            else if (sec == SEC_TARGET_MACOS_DEPS)   { arr = out->target_macos.deps; cnt = &out->target_macos.dep_count; cap = 16; }
            else if (sec == SEC_TARGET_ANDROID_DEPS) { arr = out->target_android.deps; cnt = &out->target_android.dep_count; cap = 16; }
            else if (sec == SEC_TARGET_WASM_DEPS)    { arr = out->target_wasm.deps; cnt = &out->target_wasm.dep_count; cap = 16; }
            if (*cnt < cap) {
                QudsManifestDep tmp;
                memset(&tmp, 0, sizeof(tmp));
                copy_str(tmp.name, sizeof(tmp.name), key.data, key.len);
                if (i < len && lv.data[i] == '"') {
                    if (toml_parse_quoted(lv.data, len, &i, tmp.path, sizeof(tmp.path))) {
                        tmp.source_kind = DEP_SRC_PATH;
                    }
                } else if (i < len && lv.data[i] == '{') {
                    const char *sub = lv.data + i;
                    size_t slen = len - i;
                    if (parse_inline_kv_str(sub, slen, "path", tmp.path, sizeof(tmp.path))) {
                        tmp.source_kind = DEP_SRC_PATH;
                    } else if (parse_inline_kv_str(sub, slen, "git", tmp.git_url, sizeof(tmp.git_url))) {
                        tmp.source_kind = DEP_SRC_GIT;
                        parse_inline_kv_str(sub, slen, "tag", tmp.git_tag, sizeof(tmp.git_tag));
                        parse_inline_kv_str(sub, slen, "branch", tmp.git_branch, sizeof(tmp.git_branch));
                        parse_inline_kv_str(sub, slen, "rev", tmp.git_rev, sizeof(tmp.git_rev));
                        parse_inline_kv_str(sub, slen, "subdir", tmp.subdir, sizeof(tmp.subdir));
                    }
                    parse_inline_kv_str(sub, slen, "package", tmp.package_name, sizeof(tmp.package_name));
                }
                if (tmp.source_kind != DEP_SRC_NONE) {
                    arr[(*cnt)++] = tmp;
                }
            }
        }
    }
    return true;
}

/* Track legacy TOML deprecation warnings so W300 prints at most once per manifest path */
static char g_warned_toml[64][512];
static size_t g_warned_toml_count = 0;

static void maybe_warn_legacy_toml(const char *path, QudsDiagList *diags) {
    char abs_p[4096];
    if (!realpath(path, abs_p)) copy_cstr(abs_p, sizeof(abs_p), path);
    for (size_t i = 0; i < g_warned_toml_count; i++) {
        if (strcmp(g_warned_toml[i], abs_p) == 0) return;
    }
    if (g_warned_toml_count < 64) {
        copy_cstr(g_warned_toml[g_warned_toml_count++], 512, abs_p);
    }
    if (diags) {
        quds_diag_warnf(diags, make_span(1, 1, 1), "W300",
                        "'%s' is deprecated — run 'quds migrate' to convert to quds.spec (support removed next release)",
                        path);
    } else {
        fprintf(stderr, "%s:1:1: warning[W300]: 'quds.toml' is deprecated — run 'quds migrate' (support removed next release)\n",
                path);
    }
}

bool quds_manifest_find_in_dir(const char *dir, char *out_path, size_t cap, bool *is_legacy_toml) {
    if (!dir || !dir[0] || !out_path || cap == 0) return false;
    char probe[1200];
    snprintf(probe, sizeof(probe), "%s/quds.spec", dir);
    if (mf_file_exists(probe)) {
        copy_cstr(out_path, cap, probe);
        if (is_legacy_toml) *is_legacy_toml = false;
        return true;
    }
    snprintf(probe, sizeof(probe), "%s/quds.toml", dir);
    if (mf_file_exists(probe)) {
        copy_cstr(out_path, cap, probe);
        if (is_legacy_toml) *is_legacy_toml = true;
        return true;
    }
    return false;
}

bool quds_manifest_load_ex(const char *path, QudsManifest *out, QudsDiagList *diags, bool warn_legacy) {
    if (!path || !path[0] || !out) return false;
    QudsSource src;
    if (!quds_source_from_file(&src, path)) return false;

    bool is_toml = ends_with(path, ".toml");
    bool ok = false;
    if (is_toml) {
        ok = parse_legacy_toml_source(&src, out);
        if (ok && warn_legacy) maybe_warn_legacy_toml(path, diags);
    } else {
        QudsDiagList local_diags;
        QudsDiagList *d = diags ? diags : &local_diags;
        if (!diags) quds_diag_init(&local_diags);
        ok = quds_spec_parse_source(&src, out, d);
        if (!diags) {
            if (local_diags.count > 0) quds_diag_print(&local_diags, &src, stderr);
            quds_diag_free(&local_diags);
        }
    }
    quds_source_free(&src);
    return ok;
}

bool quds_manifest_load(const char *path, QudsManifest *out) {
    return quds_manifest_load_ex(path, out, NULL, false);
}

bool quds_manifest_load_dir(const char *dir, QudsManifest *out, QudsDiagList *diags, bool warn_legacy) {
    char mpath[1024];
    bool legacy = false;
    if (!quds_manifest_find_in_dir(dir, mpath, sizeof(mpath), &legacy)) return false;
    return quds_manifest_load_ex(mpath, out, diags, warn_legacy && legacy);
}

/* =========================================================================
 * Canonical Formatter (`quds fmt quds.spec` & `quds migrate` & `quds add`)
 * ========================================================================= */
static bool value_needs_quotes(const char *s, bool for_list_item) {
    if (!s || !s[0]) return true;
    if (s[0] == '"') return true;
    for (size_t i = 0; s[i]; i++) {
        char c = s[i];
        if (c == '#' || c == '\n' || c == '\t' || c == '"') return true;
        if (for_list_item && c == ' ') return true;
    }
    if (!for_list_item && (s[0] == ' ' || s[strlen(s) - 1] == ' ')) return true;
    return false;
}

static void append_formatted_value(QudsBuf *out, const char *s, bool for_list_item) {
    if (!value_needs_quotes(s, for_list_item)) {
        quds_buf_append(out, s);
        return;
    }
    quds_buf_push_char(out, '"');
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '"') quds_buf_append(out, "\\\"");
        else if (s[i] == '\\') quds_buf_append(out, "\\\\");
        else if (s[i] == '\n') quds_buf_append(out, "\\n");
        else if (s[i] == '\t') quds_buf_append(out, "\\t");
        else quds_buf_push_char(out, s[i]);
    }
    quds_buf_push_char(out, '"');
}

static void append_indent(QudsBuf *out, int level) {
    for (int i = 0; i < level * 2; i++) quds_buf_push_char(out, ' ');
}

static void format_str_list(QudsBuf *out, int level, const char *key,
                            const char *base, size_t stride, size_t count, bool prefer_multiline) {
    if (count == 0) return;
    bool use_multi = prefer_multiline && count > 1;
    if (!use_multi) {
        size_t total_len = strlen(key) + 2;
        for (size_t i = 0; i < count; i++) {
            const char *it = base + i * stride;
            total_len += strlen(it) + 1;
            if (value_needs_quotes(it, true)) total_len += 2;
        }
        if (total_len > 78) use_multi = true;
    }
    append_indent(out, level);
    quds_buf_append(out, key);
    quds_buf_push_char(out, ':');
    if (!use_multi) {
        for (size_t i = 0; i < count; i++) {
            quds_buf_push_char(out, ' ');
            append_formatted_value(out, base + i * stride, true);
        }
        quds_buf_push_char(out, '\n');
    } else {
        quds_buf_push_char(out, '\n');
        for (size_t i = 0; i < count; i++) {
            append_indent(out, level + 1);
            quds_buf_append(out, "- ");
            append_formatted_value(out, base + i * stride, false);
            quds_buf_push_char(out, '\n');
        }
    }
}

static void format_deps_block(QudsBuf *out, int level, const QudsManifestDep *deps, size_t count) {
    if (count == 0) return;
    append_indent(out, level);
    quds_buf_append(out, "dependencies:\n");
    for (size_t i = 0; i < count; i++) {
        const QudsManifestDep *d = &deps[i];
        append_indent(out, level + 1);
        quds_buf_append(out, d->name);
        quds_buf_append(out, ":\n");
        if (d->package_name[0] && strcmp(d->package_name, d->name) != 0) {
            append_indent(out, level + 2);
            quds_buf_append(out, "package: ");
            quds_buf_append(out, d->package_name);
            quds_buf_push_char(out, '\n');
        }
        if (d->source_kind == DEP_SRC_PATH) {
            append_indent(out, level + 2);
            quds_buf_append(out, "path: ");
            append_formatted_value(out, d->path, false);
            quds_buf_push_char(out, '\n');
        } else if (d->source_kind == DEP_SRC_GIT) {
            append_indent(out, level + 2);
            quds_buf_append(out, "git: ");
            append_formatted_value(out, d->git_url, false);
            quds_buf_push_char(out, '\n');
            if (d->git_tag[0]) {
                append_indent(out, level + 2);
                quds_buf_append(out, "tag: ");
                append_formatted_value(out, d->git_tag, false);
                quds_buf_push_char(out, '\n');
            } else if (d->git_branch[0]) {
                append_indent(out, level + 2);
                quds_buf_append(out, "branch: ");
                append_formatted_value(out, d->git_branch, false);
                quds_buf_push_char(out, '\n');
            } else if (d->git_rev[0]) {
                append_indent(out, level + 2);
                quds_buf_append(out, "rev: ");
                quds_buf_append(out, d->git_rev);
                quds_buf_push_char(out, '\n');
            }
            if (d->subdir[0]) {
                append_indent(out, level + 2);
                quds_buf_append(out, "subdir: ");
                append_formatted_value(out, d->subdir, false);
                quds_buf_push_char(out, '\n');
            }
        }
    }
}

static bool target_has_any(const QudsTargetConfig *tc) {
    return tc && (tc->cc[0] || tc->link_count || tc->include_dir_count ||
                  tc->c_source_count || tc->asm_source_count ||
                  tc->cflag_count || tc->ldflag_count || tc->dep_count);
}

void quds_spec_format_buf(const QudsManifest *m, const char *leading_comments, QudsBuf *out) {
    if (leading_comments && leading_comments[0]) {
        quds_buf_append(out, leading_comments);
        if (out->len > 0 && out->data[out->len - 1] != '\n') quds_buf_push_char(out, '\n');
        quds_buf_push_char(out, '\n');
    }

    /* 1. package: */
    quds_buf_append(out, "package:\n");
    if (m->name[0]) {
        quds_buf_append(out, "  name: ");
        quds_buf_append(out, m->name);
        quds_buf_push_char(out, '\n');
    }
    if (m->version[0]) {
        quds_buf_append(out, "  version: ");
        quds_buf_append(out, m->version);
        quds_buf_push_char(out, '\n');
    }
    if (m->entry[0]) {
        quds_buf_append(out, "  entry: ");
        append_formatted_value(out, m->entry, false);
        quds_buf_push_char(out, '\n');
    }
    if (m->lib[0]) {
        quds_buf_append(out, "  lib: ");
        append_formatted_value(out, m->lib, false);
        quds_buf_push_char(out, '\n');
    }
    if (m->description[0]) {
        quds_buf_append(out, "  description: ");
        quds_buf_push_char(out, '"');
        for (size_t i = 0; m->description[i]; i++) {
            if (m->description[i] == '"') quds_buf_append(out, "\\\"");
            else if (m->description[i] == '\\') quds_buf_append(out, "\\\\");
            else quds_buf_push_char(out, m->description[i]);
        }
        quds_buf_append(out, "\"\n");
    }
    if (m->license[0]) {
        quds_buf_append(out, "  license: ");
        append_formatted_value(out, m->license, false);
        quds_buf_push_char(out, '\n');
    }
    format_str_list(out, 1, "authors", &m->authors[0][0], sizeof(m->authors[0]), m->author_count, true);
    if (m->quds_min_version[0]) {
        quds_buf_append(out, "  quds: ");
        quds_buf_append(out, m->quds_min_version);
        quds_buf_push_char(out, '\n');
    }

    /* 2. build: */
    bool has_build = m->opt[0] || m->cc[0] || m->has_freestanding || m->has_shared ||
                     m->has_cycle_check || m->linker_script[0] || m->include_dir_count ||
                     m->c_source_count || m->asm_source_count || m->link_count ||
                     m->cflag_count || m->ldflag_count;
    if (has_build) {
        quds_buf_append(out, "\nbuild:\n");
        if (m->opt[0]) {
            quds_buf_append(out, "  opt: ");
            quds_buf_append(out, m->opt);
            quds_buf_push_char(out, '\n');
        }
        if (m->cc[0]) {
            quds_buf_append(out, "  cc: ");
            append_formatted_value(out, m->cc, false);
            quds_buf_push_char(out, '\n');
        }
        if (m->has_freestanding) {
            quds_buf_append(out, m->freestanding ? "  freestanding: true\n" : "  freestanding: false\n");
        }
        if (m->has_shared) {
            quds_buf_append(out, m->shared ? "  shared: true\n" : "  shared: false\n");
        }
        if (m->has_cycle_check) {
            quds_buf_append(out, m->cycle_check ? "  cycle_check: true\n" : "  cycle_check: false\n");
        }
        if (m->linker_script[0]) {
            quds_buf_append(out, "  linker_script: ");
            append_formatted_value(out, m->linker_script, false);
            quds_buf_push_char(out, '\n');
        }
        format_str_list(out, 1, "include_dirs", &m->include_dirs[0][0], sizeof(m->include_dirs[0]), m->include_dir_count, false);
        format_str_list(out, 1, "c_sources", &m->c_sources[0][0], sizeof(m->c_sources[0]), m->c_source_count, true);
        format_str_list(out, 1, "asm_sources", &m->asm_sources[0][0], sizeof(m->asm_sources[0]), m->asm_source_count, true);
        format_str_list(out, 1, "links", &m->links[0][0], sizeof(m->links[0]), m->link_count, false);
        format_str_list(out, 1, "cflags", &m->cflags[0][0], sizeof(m->cflags[0]), m->cflag_count, false);
        format_str_list(out, 1, "ldflags", &m->ldflags[0][0], sizeof(m->ldflags[0]), m->ldflag_count, false);
    }

    /* 3. dependencies: */
    if (m->dep_count > 0) {
        quds_buf_push_char(out, '\n');
        format_deps_block(out, 0, m->deps, m->dep_count);
    }

    /* 4. target <os>: */
    const QudsTargetConfig *targets[5] = {
        &m->target_linux, &m->target_windows, &m->target_macos,
        &m->target_android, &m->target_wasm
    };
    const char *tnames[5] = { "linux", "windows", "macos", "android", "wasm" };
    for (int t = 0; t < 5; t++) {
        const QudsTargetConfig *tc = targets[t];
        if (!target_has_any(tc)) continue;
        quds_buf_append(out, "\ntarget ");
        quds_buf_append(out, tnames[t]);
        quds_buf_append(out, ":\n");
        if (tc->cc[0]) {
            quds_buf_append(out, "  cc: ");
            append_formatted_value(out, tc->cc, false);
            quds_buf_push_char(out, '\n');
        }
        format_str_list(out, 1, "include_dirs", &tc->include_dirs[0][0], sizeof(tc->include_dirs[0]), tc->include_dir_count, false);
        format_str_list(out, 1, "c_sources", &tc->c_sources[0][0], sizeof(tc->c_sources[0]), tc->c_source_count, true);
        format_str_list(out, 1, "asm_sources", &tc->asm_sources[0][0], sizeof(tc->asm_sources[0]), tc->asm_source_count, true);
        format_str_list(out, 1, "links", &tc->links[0][0], sizeof(tc->links[0]), tc->link_count, false);
        format_str_list(out, 1, "cflags", &tc->cflags[0][0], sizeof(tc->cflags[0]), tc->cflag_count, false);
        format_str_list(out, 1, "ldflags", &tc->ldflags[0][0], sizeof(tc->ldflags[0]), tc->ldflag_count, false);
        format_deps_block(out, 1, tc->deps, tc->dep_count);
    }
}

static void extract_leading_comments(const QudsSource *src, QudsBuf *out) {
    for (uint32_t ln = 1; ln <= src->line_count; ln++) {
        QudsStrView lv = quds_source_line(src, ln);
        size_t len = lv.len;
        while (len > 0 && (lv.data[len - 1] == '\r' || lv.data[len - 1] == '\n' || lv.data[len - 1] == ' ')) len--;
        size_t i = 0;
        while (i < len && lv.data[i] == ' ') i++;
        if (i >= len) continue;
        if (lv.data[i] == '#') {
            quds_buf_append_n(out, lv.data + i, len - i);
            quds_buf_push_char(out, '\n');
        } else {
            break;
        }
    }
}

int quds_spec_fmt_file(const char *path, bool write_in_place) {
    QudsSource src;
    if (!quds_source_from_file(&src, path)) {
        fprintf(stderr, "quds fmt: failed to read '%s'\n", path);
        return 1;
    }
    QudsManifest m;
    QudsDiagList diags;
    quds_diag_init(&diags);
    bool ok = quds_spec_parse_source(&src, &m, &diags);
    if (!ok) {
        quds_diag_print(&diags, &src, stderr);
        quds_diag_free(&diags);
        quds_source_free(&src);
        return 1;
    }
    QudsBuf lead, out;
    quds_buf_init(&lead);
    quds_buf_init(&out);
    extract_leading_comments(&src, &lead);
    quds_spec_format_buf(&m, lead.len ? lead.data : NULL, &out);

    int rc = 0;
    if (write_in_place) {
        FILE *fp = fopen(path, "wb");
        if (!fp) {
            fprintf(stderr, "quds fmt: failed to write '%s'\n", path);
            rc = 1;
        } else {
            fwrite(out.data, 1, out.len, fp);
            fclose(fp);
        }
    } else {
        fwrite(out.data, 1, out.len, stdout);
    }

    quds_buf_free(&lead);
    quds_buf_free(&out);
    quds_diag_free(&diags);
    quds_source_free(&src);
    return rc;
}

/* =========================================================================
 * `quds migrate` — Convert `quds.toml` -> Canonical `quds.spec`
 * ========================================================================= */
static void sanitize_pkg_name(char *name, size_t cap) {
    char tmp[256];
    size_t o = 0;
    for (size_t i = 0; name[i] && o + 1 < sizeof(tmp); i++) {
        char c = (char)tolower((unsigned char)name[i]);
        if ((c >= 'a' && c <= 'z') || (o > 0 && c >= '0' && c <= '9') || c == '_') {
            tmp[o++] = c;
        } else if (c == '-') {
            tmp[o++] = '_';
        } else if (c == '.') {
            break; /* e.g. "quds_kernel.elf" -> "quds_kernel" */
        }
    }
    tmp[o] = '\0';
    if (!is_valid_name(tmp)) copy_cstr(name, cap, "quds_app");
    else copy_cstr(name, cap, tmp);
}

static void detect_dep_alias_on_migrate(const char *pkg_dir, QudsManifestDep *deps, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (deps[i].source_kind != DEP_SRC_PATH || deps[i].package_name[0]) continue;
        char dep_dir[1024];
        snprintf(dep_dir, sizeof(dep_dir), "%s/%s", pkg_dir, deps[i].path);
        QudsManifest dm;
        if (quds_manifest_load_dir(dep_dir, &dm, NULL, false) && dm.name[0]) {
            char norm[256];
            copy_cstr(norm, sizeof(norm), dm.name);
            sanitize_pkg_name(norm, sizeof(norm));
            if (strcmp(norm, deps[i].name) != 0) {
                copy_cstr(deps[i].package_name, sizeof(deps[i].package_name), norm);
            }
        }
    }
}

int quds_migrate_run(const char *dir_or_file, bool remove_old_toml) {
    char toml_path[1200];
    char dir[1024];
    if (!dir_or_file || !dir_or_file[0]) {
        snprintf(dir, sizeof(dir), ".");
        snprintf(toml_path, sizeof(toml_path), "./quds.toml");
    } else if (mf_dir_exists(dir_or_file)) {
        copy_cstr(dir, sizeof(dir), dir_or_file);
        snprintf(toml_path, sizeof(toml_path), "%s/quds.toml", dir);
    } else {
        copy_cstr(toml_path, sizeof(toml_path), dir_or_file);
        mf_dirname(toml_path, dir, sizeof(dir));
    }

    QudsSource src;
    if (!quds_source_from_file(&src, toml_path)) {
        fprintf(stderr, "quds migrate: '%s' not found\n", toml_path);
        return 1;
    }

    QudsManifest m;
    parse_legacy_toml_source(&src, &m);

    /* Ensure valid fixed-schema fields */
    if (!m.name[0]) copy_cstr(m.name, sizeof(m.name), "quds_app");
    if (!is_valid_name(m.name)) sanitize_pkg_name(m.name, sizeof(m.name));
    if (!m.version[0] || !parse_semver_triplet(m.version, NULL, NULL, NULL)) {
        copy_cstr(m.version, sizeof(m.version), "0.1.0");
    }
    if (!m.entry[0] && !m.lib[0]) {
        char p_main[1200], p_lib[1200];
        snprintf(p_main, sizeof(p_main), "%s/src/main.quds", dir);
        snprintf(p_lib, sizeof(p_lib), "%s/src/lib.quds", dir);
        if (mf_file_exists(p_lib)) copy_cstr(m.lib, sizeof(m.lib), "src/lib.quds");
        else copy_cstr(m.entry, sizeof(m.entry), "src/main.quds");
    }

    detect_dep_alias_on_migrate(dir, m.deps, m.dep_count);
    detect_dep_alias_on_migrate(dir, m.target_linux.deps, m.target_linux.dep_count);
    detect_dep_alias_on_migrate(dir, m.target_windows.deps, m.target_windows.dep_count);
    detect_dep_alias_on_migrate(dir, m.target_macos.deps, m.target_macos.dep_count);
    detect_dep_alias_on_migrate(dir, m.target_android.deps, m.target_android.dep_count);
    detect_dep_alias_on_migrate(dir, m.target_wasm.deps, m.target_wasm.dep_count);

    QudsBuf lead, out;
    quds_buf_init(&lead);
    quds_buf_init(&out);
    extract_leading_comments(&src, &lead);
    quds_spec_format_buf(&m, lead.len ? lead.data : NULL, &out);

    char spec_path[1200];
    snprintf(spec_path, sizeof(spec_path), "%s/quds.spec", dir);
    FILE *fp = fopen(spec_path, "wb");
    if (!fp) {
        fprintf(stderr, "quds migrate: failed to write '%s'\n", spec_path);
        quds_buf_free(&lead);
        quds_buf_free(&out);
        quds_source_free(&src);
        return 1;
    }
    fwrite(out.data, 1, out.len, fp);
    fclose(fp);

    /* Self-check generated quds.spec with strict parser */
    QudsManifest chk;
    QudsDiagList diags;
    quds_diag_init(&diags);
    if (!quds_manifest_load_ex(spec_path, &chk, &diags, false)) {
        QudsSource gen_src;
        if (quds_source_from_file(&gen_src, spec_path)) {
            quds_diag_print(&diags, &gen_src, stderr);
            quds_source_free(&gen_src);
        }
        quds_diag_free(&diags);
        quds_buf_free(&lead);
        quds_buf_free(&out);
        quds_source_free(&src);
        return 1;
    }
    quds_diag_free(&diags);

    if (remove_old_toml) {
        remove(toml_path);
    }
    printf("Migrated %s -> %s%s\n", toml_path, spec_path, remove_old_toml ? " (removed quds.toml)" : "");

    quds_buf_free(&lead);
    quds_buf_free(&out);
    quds_source_free(&src);
    return 0;
}

/* =========================================================================
 * `quds add` — Add or Update a Dependency in `./quds.spec`
 * ========================================================================= */
int quds_add_run(const char *dep_name, const char *path_val, const char *git_url,
                 const char *tag_val, const char *branch_val, const char *rev_val,
                 const char *subdir_val, const char *pkg_alias, const char *target_os) {
    if (!dep_name || !is_valid_name(dep_name)) {
        fprintf(stderr, "quds add: invalid dependency name '%s'\n", dep_name ? dep_name : "");
        return 1;
    }
    if ((!path_val && !git_url) || (path_val && git_url)) {
        fprintf(stderr, "quds add: specify exactly one of --path <dir> or --git <url>\n");
        return 1;
    }
    QudsSource src;
    if (!quds_source_from_file(&src, "quds.spec")) {
        fprintf(stderr, "quds add: 'quds.spec' not found in current directory\n");
        return 1;
    }
    QudsManifest m;
    QudsDiagList diags;
    quds_diag_init(&diags);
    if (!quds_spec_parse_source(&src, &m, &diags)) {
        quds_diag_print(&diags, &src, stderr);
        quds_diag_free(&diags);
        quds_source_free(&src);
        return 1;
    }

    QudsManifestDep *arr = m.deps;
    size_t *cnt = &m.dep_count;
    size_t cap = 32;
    if (target_os && target_os[0]) {
        QudsTargetConfig *tc = NULL;
        if (strcmp(target_os, "linux") == 0) tc = &m.target_linux;
        else if (strcmp(target_os, "windows") == 0) tc = &m.target_windows;
        else if (strcmp(target_os, "macos") == 0) tc = &m.target_macos;
        else if (strcmp(target_os, "android") == 0) tc = &m.target_android;
        else if (strcmp(target_os, "wasm") == 0) tc = &m.target_wasm;
        else {
            fprintf(stderr, "quds add: unknown target OS '%s'\n", target_os);
            quds_diag_free(&diags);
            quds_source_free(&src);
            return 1;
        }
        tc->present = true;
        arr = tc->deps;
        cnt = &tc->dep_count;
        cap = 16;
    }

    QudsManifestDep *slot = NULL;
    for (size_t i = 0; i < *cnt; i++) {
        if (strcmp(arr[i].name, dep_name) == 0) {
            slot = &arr[i];
            break;
        }
    }
    if (!slot) {
        if (*cnt >= cap) {
            fprintf(stderr, "quds add: too many dependencies (max %zu)\n", cap);
            quds_diag_free(&diags);
            quds_source_free(&src);
            return 1;
        }
        slot = &arr[(*cnt)++];
    }
    memset(slot, 0, sizeof(*slot));
    copy_cstr(slot->name, sizeof(slot->name), dep_name);
    if (pkg_alias && pkg_alias[0]) copy_cstr(slot->package_name, sizeof(slot->package_name), pkg_alias);
    if (path_val) {
        slot->source_kind = DEP_SRC_PATH;
        copy_cstr(slot->path, sizeof(slot->path), path_val);
    } else {
        slot->source_kind = DEP_SRC_GIT;
        copy_cstr(slot->git_url, sizeof(slot->git_url), git_url);
        if (tag_val && tag_val[0]) copy_cstr(slot->git_tag, sizeof(slot->git_tag), tag_val);
        if (branch_val && branch_val[0]) copy_cstr(slot->git_branch, sizeof(slot->git_branch), branch_val);
        if (rev_val && rev_val[0]) copy_cstr(slot->git_rev, sizeof(slot->git_rev), rev_val);
        if (subdir_val && subdir_val[0]) copy_cstr(slot->subdir, sizeof(slot->subdir), subdir_val);
    }

    QudsBuf lead, out;
    quds_buf_init(&lead);
    quds_buf_init(&out);
    extract_leading_comments(&src, &lead);
    quds_spec_format_buf(&m, lead.len ? lead.data : NULL, &out);

    /* Validate formatted spec before overwriting */
    QudsSource test_src;
    quds_source_from_string(&test_src, "quds.spec", out.data, out.len);
    QudsManifest chk;
    quds_diag_free(&diags);
    quds_diag_init(&diags);
    if (!quds_spec_parse_source(&test_src, &chk, &diags)) {
        quds_diag_print(&diags, &test_src, stderr);
        quds_diag_free(&diags);
        quds_source_free(&test_src);
        quds_buf_free(&lead);
        quds_buf_free(&out);
        quds_source_free(&src);
        return 1;
    }
    quds_source_free(&test_src);

    FILE *fp = fopen("quds.spec", "wb");
    if (!fp) {
        fprintf(stderr, "quds add: failed to write 'quds.spec'\n");
        quds_diag_free(&diags);
        quds_buf_free(&lead);
        quds_buf_free(&out);
        quds_source_free(&src);
        return 1;
    }
    fwrite(out.data, 1, out.len, fp);
    fclose(fp);
    printf("Added dependency '%s' to quds.spec\n", dep_name);

    quds_diag_free(&diags);
    quds_buf_free(&lead);
    quds_buf_free(&out);
    quds_source_free(&src);
    return 0;
}
