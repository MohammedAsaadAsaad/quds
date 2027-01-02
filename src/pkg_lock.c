#define _XOPEN_SOURCE 700
#include "manifest.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* =========================================================================
 * Small Utility Helpers
 * ========================================================================= */
static void pl_copy_cstr(char *dst, size_t cap, const char *src) {
    if (cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    if (n > 0) memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool pl_file_exists(const char *p) {
    struct stat st;
    return p && p[0] && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static bool pl_dir_exists(const char *p) {
    struct stat st;
    return p && p[0] && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool pl_mkdir_p(const char *dir) {
    if (!dir || !dir[0]) return false;
    if (pl_dir_exists(dir)) return true;
    char tmp[1024];
    pl_copy_cstr(tmp, sizeof(tmp), dir);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (!pl_dir_exists(tmp)) {
                if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
            }
            tmp[i] = '/';
        }
    }
    if (!pl_dir_exists(tmp)) {
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
    }
    return true;
}

static void pl_shell_quote(QudsBuf *out, const char *s) {
    quds_buf_push_char(out, '\'');
    for (size_t i = 0; s && s[i]; i++) {
        if (s[i] == '\'') quds_buf_append(out, "'\\''");
        else quds_buf_push_char(out, s[i]);
    }
    quds_buf_push_char(out, '\'');
}

static int pl_run_capture(const char *cmd, char *out_buf, size_t out_cap) {
    if (out_buf && out_cap > 0) out_buf[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    size_t used = 0;
    char chunk[512];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
        if (out_buf && out_cap > 1 && used + 1 < out_cap) {
            size_t avail = out_cap - 1 - used;
            size_t take = n < avail ? n : avail;
            memcpy(out_buf + used, chunk, take);
            used += take;
            out_buf[used] = '\0';
        }
    }
    int st = pclose(fp);
    if (st == -1) return -1;
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return 1;
}

static void pl_trim_right(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

static QudsSpan pl_span1(void) {
    QudsSpan sp;
    sp.offset = 0;
    sp.length = 1;
    sp.line = 1;
    sp.col = 1;
    return sp;
}

static void pl_report_error(QudsDiagList *diags, const char *code, const char *msg) {
    if (diags) {
        quds_diag_errorf(diags, pl_span1(), code, "%s", msg);
    } else {
        fprintf(stderr, "quds: error[%s]: %s\n", code, msg);
    }
}

/* =========================================================================
 * Pure C11 FIPS 180-4 SHA-256
 * ========================================================================= */
typedef struct Sha256Ctx {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} Sha256Ctx;

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t sha256_rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(Sha256Ctx *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sha256_rotr(w[i - 15], 7) ^ sha256_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = sha256_rotr(w[i - 2], 17) ^ sha256_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = sha256_rotr(e, 6) ^ sha256_rotr(e, 11) ^ sha256_rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = sha256_rotr(a, 2) ^ sha256_rotr(a, 13) ^ sha256_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(Sha256Ctx *ctx) {
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
}

static void sha256_update(Sha256Ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = p[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void sha256_final(Sha256Ctx *ctx, uint8_t hash[32]) {
    size_t i = ctx->datalen;
    ctx->bitlen += (uint64_t)ctx->datalen * 8u;
    ctx->data[i++] = 0x80u;
    if (i > 56) {
        while (i < 64) ctx->data[i++] = 0;
        sha256_transform(ctx, ctx->data);
        i = 0;
    }
    while (i < 56) ctx->data[i++] = 0;
    for (int k = 7; k >= 0; k--) {
        ctx->data[56 + (7 - k)] = (uint8_t)((ctx->bitlen >> (k * 8)) & 0xffu);
    }
    sha256_transform(ctx, ctx->data);
    for (int k = 0; k < 8; k++) {
        hash[k * 4]     = (uint8_t)((ctx->state[k] >> 24) & 0xffu);
        hash[k * 4 + 1] = (uint8_t)((ctx->state[k] >> 16) & 0xffu);
        hash[k * 4 + 2] = (uint8_t)((ctx->state[k] >> 8) & 0xffu);
        hash[k * 4 + 3] = (uint8_t)(ctx->state[k] & 0xffu);
    }
}

static void sha256_hex(const uint8_t digest[32], char out_hex[65]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2]     = hex[(digest[i] >> 4) & 0xf];
        out_hex[i * 2 + 1] = hex[digest[i] & 0xf];
    }
    out_hex[64] = '\0';
}

bool quds_sha256_bytes(const void *data, size_t len, char out_hex[65]) {
    if (!out_hex) return false;
    Sha256Ctx ctx;
    sha256_init(&ctx);
    if (data && len > 0) sha256_update(&ctx, data, len);
    uint8_t digest[32];
    sha256_final(&ctx, digest);
    sha256_hex(digest, out_hex);
    return true;
}

typedef struct TreeFileList {
    char **rel_paths;
    size_t count;
    size_t cap;
} TreeFileList;

static bool tree_list_push(TreeFileList *list, const char *rel) {
    if (list->count >= list->cap) {
        size_t nc = list->cap ? list->cap * 2 : 32;
        char **next = (char **)realloc(list->rel_paths, sizeof(char *) * nc);
        if (!next) return false;
        list->rel_paths = next;
        list->cap = nc;
    }
    size_t n = strlen(rel);
    char *copy = (char *)malloc(n + 1);
    if (!copy) return false;
    memcpy(copy, rel, n + 1);
    list->rel_paths[list->count++] = copy;
    return true;
}

static void tree_list_free(TreeFileList *list) {
    for (size_t i = 0; i < list->count; i++) free(list->rel_paths[i]);
    free(list->rel_paths);
    list->rel_paths = NULL;
    list->count = 0;
    list->cap = 0;
}

static bool tree_collect_recursive(const char *root, const char *rel_prefix, TreeFileList *list) {
    char cur_dir[1536];
    if (rel_prefix && rel_prefix[0]) {
        snprintf(cur_dir, sizeof(cur_dir), "%s/%s", root, rel_prefix);
    } else {
        pl_copy_cstr(cur_dir, sizeof(cur_dir), root);
    }
    DIR *dp = opendir(cur_dir);
    if (!dp) return false;
    struct dirent *de;
    bool ok = true;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (strcmp(name, ".git") == 0 || strcmp(name, ".quds_cache") == 0 ||
            strcmp(name, "build") == 0) continue;

        char next_rel[1536];
        if (rel_prefix && rel_prefix[0]) {
            snprintf(next_rel, sizeof(next_rel), "%s/%s", rel_prefix, name);
        } else {
            pl_copy_cstr(next_rel, sizeof(next_rel), name);
        }

        char full[2048];
        snprintf(full, sizeof(full), "%s/%s", root, next_rel);
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (!tree_collect_recursive(root, next_rel, list)) { ok = false; break; }
        } else if (S_ISREG(st.st_mode)) {
            if (!tree_list_push(list, next_rel)) { ok = false; break; }
        }
    }
    closedir(dp);
    return ok;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

bool quds_sha256_package_tree(const char *pkg_dir, char out_hex[65]) {
    if (!pkg_dir || !pkg_dir[0] || !out_hex || !pl_dir_exists(pkg_dir)) return false;
    TreeFileList files;
    memset(&files, 0, sizeof(files));
    if (!tree_collect_recursive(pkg_dir, "", &files)) {
        tree_list_free(&files);
        return false;
    }
    if (files.count > 1) {
        qsort(files.rel_paths, files.count, sizeof(char *), cmp_cstr_ptr);
    }

    Sha256Ctx ctx;
    sha256_init(&ctx);
    bool ok = true;
    uint8_t buf[4096];
    for (size_t i = 0; i < files.count; i++) {
        const char *rel = files.rel_paths[i];
        char full[2048];
        snprintf(full, sizeof(full), "%s/%s", pkg_dir, rel);
        struct stat st;
        if (stat(full, &st) != 0) { ok = false; break; }
        FILE *fp = fopen(full, "rb");
        if (!fp) { ok = false; break; }

        /* Hash: path NUL decimal_length NUL bytes */
        sha256_update(&ctx, rel, strlen(rel) + 1);
        char len_str[32];
        int ln = snprintf(len_str, sizeof(len_str), "%llu", (unsigned long long)st.st_size);
        sha256_update(&ctx, len_str, (size_t)ln + 1);

        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
            sha256_update(&ctx, buf, n);
        }
        fclose(fp);
    }
    tree_list_free(&files);
    if (!ok) return false;

    uint8_t digest[32];
    sha256_final(&ctx, digest);
    sha256_hex(digest, out_hex);
    return true;
}

/* =========================================================================
 * `quds.lock` Reader & Deterministic Writer
 * ========================================================================= */
static size_t lk_trim_line(const char *s, size_t len) {
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        len--;
    }
    return len;
}

static void lk_parse_val(const char *s, size_t len, char *out, size_t cap) {
    size_t i = 0;
    while (i < len && s[i] == ' ') i++;
    size_t end = len;
    while (end > i && s[end - 1] == ' ') end--;
    if (end > i + 1 && s[i] == '"' && s[end - 1] == '"') {
        i++;
        end--;
    }
    size_t n = end > i ? end - i : 0;
    if (n >= cap) n = cap - 1;
    if (n > 0) memcpy(out, s + i, n);
    out[n] = '\0';
}

static void lk_parse_inline_deps(const char *s, size_t len, QudsLockEntry *e) {
    size_t i = 0;
    while (i < len && e->dep_count < 32) {
        while (i < len && s[i] == ' ') i++;
        if (i >= len) break;
        size_t start = i;
        while (i < len && s[i] != ' ') i++;
        size_t n = i - start;
        if (n > 0) {
            if (n >= sizeof(e->deps[0])) n = sizeof(e->deps[0]) - 1;
            memcpy(e->deps[e->dep_count], s + start, n);
            e->deps[e->dep_count][n] = '\0';
            e->dep_count++;
        }
    }
}

bool quds_lock_load(const char *lock_path, QudsLockFile *out) {
    if (!lock_path || !out) return false;
    memset(out, 0, sizeof(*out));
    QudsSource src;
    if (!quds_source_from_file(&src, lock_path)) return false;

    QudsLockEntry *cur = NULL;
    bool in_deps_list = false;

    for (uint32_t ln = 1; ln <= src.line_count; ln++) {
        QudsStrView lv = quds_source_line(&src, ln);
        size_t len = lk_trim_line(lv.data, lv.len);
        size_t indent = 0;
        while (indent < len && lv.data[indent] == ' ') indent++;
        if (indent >= len || lv.data[indent] == '#') continue;

        const char *p = lv.data + indent;
        size_t plen = len - indent;

        if (indent == 0) {
            in_deps_list = false;
            if (plen > 13 && memcmp(p, "lock_version:", 13) == 0) {
                char vbuf[32];
                lk_parse_val(p + 13, plen - 13, vbuf, sizeof(vbuf));
                out->lock_version = atoi(vbuf);
                cur = NULL;
            } else if (plen > 8 && memcmp(p, "package ", 8) == 0 && p[plen - 1] == ':') {
                if (out->entry_count < 128) {
                    cur = &out->entries[out->entry_count++];
                    memset(cur, 0, sizeof(*cur));
                    size_t nlen = plen - 9;
                    while (nlen > 0 && p[8 + nlen - 1] == ' ') nlen--;
                    if (nlen >= sizeof(cur->name)) nlen = sizeof(cur->name) - 1;
                    memcpy(cur->name, p + 8, nlen);
                    cur->name[nlen] = '\0';
                } else {
                    cur = NULL;
                }
            }
        } else if (indent == 2 && cur) {
            in_deps_list = false;
            if (plen >= 8 && memcmp(p, "version:", 8) == 0) {
                lk_parse_val(p + 8, plen - 8, cur->version, sizeof(cur->version));
            } else if (plen >= 7 && memcmp(p, "source:", 7) == 0) {
                lk_parse_val(p + 7, plen - 7, cur->source, sizeof(cur->source));
            } else if (plen >= 7 && memcmp(p, "commit:", 7) == 0) {
                lk_parse_val(p + 7, plen - 7, cur->commit, sizeof(cur->commit));
            } else if (plen >= 9 && memcmp(p, "checksum:", 9) == 0) {
                lk_parse_val(p + 9, plen - 9, cur->checksum, sizeof(cur->checksum));
            } else if (plen >= 13 && memcmp(p, "dependencies:", 13) == 0) {
                size_t rest = plen - 13;
                size_t ri = 0;
                while (ri < rest && p[13 + ri] == ' ') ri++;
                if (ri < rest) {
                    lk_parse_inline_deps(p + 13 + ri, rest - ri, cur);
                } else {
                    in_deps_list = true;
                }
            }
        } else if (indent == 4 && cur && in_deps_list && plen >= 2 && p[0] == '-' && p[1] == ' ') {
            if (cur->dep_count < 32) {
                lk_parse_val(p + 2, plen - 2, cur->deps[cur->dep_count], sizeof(cur->deps[0]));
                if (cur->deps[cur->dep_count][0]) cur->dep_count++;
            }
        }
    }

    quds_source_free(&src);
    return out->lock_version == 1;
}

static const QudsLockFile *g_sort_lock_ref = NULL;
static int cmp_lock_idx(const void *a, const void *b) {
    size_t ia = *(const size_t *)a;
    size_t ib = *(const size_t *)b;
    return strcmp(g_sort_lock_ref->entries[ia].name, g_sort_lock_ref->entries[ib].name);
}

static void lock_format_entry_deps(QudsBuf *out, const QudsLockEntry *e) {
    if (e->dep_count == 0) return;
    const char *sorted[32];
    for (size_t i = 0; i < e->dep_count; i++) sorted[i] = e->deps[i];
    if (e->dep_count > 1) qsort(sorted, e->dep_count, sizeof(const char *), cmp_cstr_ptr);

    size_t total = 15;
    for (size_t i = 0; i < e->dep_count; i++) total += strlen(sorted[i]) + 1;

    if (total <= 78) {
        quds_buf_append(out, "  dependencies:");
        for (size_t i = 0; i < e->dep_count; i++) {
            quds_buf_push_char(out, ' ');
            quds_buf_append(out, sorted[i]);
        }
        quds_buf_push_char(out, '\n');
    } else {
        quds_buf_append(out, "  dependencies:\n");
        for (size_t i = 0; i < e->dep_count; i++) {
            quds_buf_append(out, "    - ");
            quds_buf_append(out, sorted[i]);
            quds_buf_push_char(out, '\n');
        }
    }
}

static void lock_format_buf(const QudsLockFile *lock, QudsBuf *out) {
    quds_buf_appendf(out, "# Generated by quds %s — do not edit.\n", QUDS_COMPILER_VERSION);
    quds_buf_appendf(out, "lock_version: %d\n", lock->lock_version ? lock->lock_version : 1);

    size_t order[128];
    for (size_t i = 0; i < lock->entry_count; i++) order[i] = i;
    if (lock->entry_count > 1) {
        g_sort_lock_ref = lock;
        qsort(order, lock->entry_count, sizeof(size_t), cmp_lock_idx);
        g_sort_lock_ref = NULL;
    }

    for (size_t k = 0; k < lock->entry_count; k++) {
        const QudsLockEntry *e = &lock->entries[order[k]];
        quds_buf_appendf(out, "\npackage %s:\n", e->name);
        quds_buf_appendf(out, "  version: %s\n", e->version[0] ? e->version : "0.0.0");
        if (strchr(e->source, ' ') != NULL) {
            quds_buf_appendf(out, "  source: \"%s\"\n", e->source);
        } else {
            quds_buf_appendf(out, "  source: %s\n", e->source);
        }
        if (e->commit[0]) {
            quds_buf_appendf(out, "  commit: %s\n", e->commit);
        }
        if (e->checksum[0]) {
            quds_buf_appendf(out, "  checksum: %s\n", e->checksum);
        }
        lock_format_entry_deps(out, e);
    }
}

bool quds_lock_write(const char *lock_path, const QudsLockFile *lock) {
    if (!lock_path || !lock) return false;
    QudsBuf buf;
    quds_buf_init(&buf);
    lock_format_buf(lock, &buf);
    FILE *fp = fopen(lock_path, "wb");
    if (!fp) {
        quds_buf_free(&buf);
        return false;
    }
    size_t expected = buf.len;
    size_t written = expected > 0 ? fwrite(buf.data, 1, expected, fp) : 0;
    fclose(fp);
    quds_buf_free(&buf);
    return written == expected;
}

static const QudsLockEntry *lock_find_entry(const QudsLockFile *lock, const char *name) {
    if (!lock || !name) return NULL;
    for (size_t i = 0; i < lock->entry_count; i++) {
        if (strcmp(lock->entries[i].name, name) == 0) return &lock->entries[i];
    }
    return NULL;
}

static bool lock_entries_equal(const QudsLockEntry *a, const QudsLockEntry *b) {
    if (strcmp(a->name, b->name) != 0) return false;
    if (strcmp(a->version, b->version) != 0) return false;
    if (strcmp(a->source, b->source) != 0) return false;
    if (strcmp(a->commit, b->commit) != 0) return false;
    if (strcmp(a->checksum, b->checksum) != 0) return false;
    if (a->dep_count != b->dep_count) return false;
    const char *sa[32], *sb[32];
    for (size_t i = 0; i < a->dep_count; i++) {
        sa[i] = a->deps[i];
        sb[i] = b->deps[i];
    }
    if (a->dep_count > 1) {
        qsort(sa, a->dep_count, sizeof(const char *), cmp_cstr_ptr);
        qsort(sb, b->dep_count, sizeof(const char *), cmp_cstr_ptr);
    }
    for (size_t i = 0; i < a->dep_count; i++) {
        if (strcmp(sa[i], sb[i]) != 0) return false;
    }
    return true;
}

static bool locks_semantically_equal(const QudsLockFile *a, const QudsLockFile *b) {
    if (a->lock_version != b->lock_version) return false;
    if (a->entry_count != b->entry_count) return false;
    for (size_t i = 0; i < a->entry_count; i++) {
        const QudsLockEntry *other = lock_find_entry(b, a->entries[i].name);
        if (!other || !lock_entries_equal(&a->entries[i], other)) return false;
    }
    return true;
}

/* =========================================================================
 * Git Cache & Dependency Resolution
 * ========================================================================= */
static void get_cache_root(char *out, size_t cap) {
    const char *override = getenv("QUDS_HOME_CACHE");
    if (override && override[0]) {
        pl_copy_cstr(out, cap, override);
        return;
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(out, cap, "%s/.quds", home);
        return;
    }
    snprintf(out, cap, "/tmp/.quds");
}

static void format_git_lock_source(const QudsManifestDep *d, char *out, size_t cap) {
    QudsBuf b;
    quds_buf_init(&b);
    quds_buf_append(&b, "git+");
    quds_buf_append(&b, d->git_url);
    if (d->git_tag[0]) {
        quds_buf_append(&b, "?tag=");
        quds_buf_append(&b, d->git_tag);
    } else if (d->git_branch[0]) {
        quds_buf_append(&b, "?branch=");
        quds_buf_append(&b, d->git_branch);
    } else if (d->git_rev[0]) {
        quds_buf_append(&b, "?rev=");
        quds_buf_append(&b, d->git_rev);
    }
    if (d->subdir[0]) {
        quds_buf_push_char(&b, '#');
        quds_buf_append(&b, d->subdir);
    }
    pl_copy_cstr(out, cap, b.data ? b.data : "");
    quds_buf_free(&b);
}

static bool is_full_sha40(const char *s) {
    if (!s || strlen(s) != 40) return false;
    for (int i = 0; i < 40; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static bool git_rev_parse_in_db(const char *db_dir, const char *ref_expr, char out_sha[41]) {
    QudsBuf cmd;
    quds_buf_init(&cmd);
    quds_buf_append(&cmd, "git --git-dir=");
    pl_shell_quote(&cmd, db_dir);
    quds_buf_append(&cmd, " rev-parse --verify --quiet ");
    pl_shell_quote(&cmd, ref_expr);
    quds_buf_append(&cmd, " 2>/dev/null");

    char buf[128];
    int rc = pl_run_capture(cmd.data, buf, sizeof(buf));
    quds_buf_free(&cmd);
    if (rc != 0) return false;
    pl_trim_right(buf);
    if (!is_full_sha40(buf)) return false;
    memcpy(out_sha, buf, 41);
    return true;
}

static bool git_resolve_ref_in_db(const char *db_dir, const QudsManifestDep *d,
                                  const char *locked_commit, char out_sha[41]) {
    char expr[320];
    if (locked_commit && locked_commit[0]) {
        snprintf(expr, sizeof(expr), "%s^{commit}", locked_commit);
        return git_rev_parse_in_db(db_dir, expr, out_sha);
    }
    if (d->git_tag[0]) {
        snprintf(expr, sizeof(expr), "refs/tags/%s^{commit}", d->git_tag);
        if (git_rev_parse_in_db(db_dir, expr, out_sha)) return true;
        snprintf(expr, sizeof(expr), "%s^{commit}", d->git_tag);
        return git_rev_parse_in_db(db_dir, expr, out_sha);
    }
    if (d->git_branch[0]) {
        snprintf(expr, sizeof(expr), "refs/heads/%s^{commit}", d->git_branch);
        if (git_rev_parse_in_db(db_dir, expr, out_sha)) return true;
        snprintf(expr, sizeof(expr), "refs/remotes/origin/%s^{commit}", d->git_branch);
        return git_rev_parse_in_db(db_dir, expr, out_sha);
    }
    if (d->git_rev[0]) {
        snprintf(expr, sizeof(expr), "%s^{commit}", d->git_rev);
        return git_rev_parse_in_db(db_dir, expr, out_sha);
    }
    if (git_rev_parse_in_db(db_dir, "HEAD^{commit}", out_sha)) return true;
    if (git_rev_parse_in_db(db_dir, "refs/heads/main^{commit}", out_sha)) return true;
    if (git_rev_parse_in_db(db_dir, "refs/heads/master^{commit}", out_sha)) return true;
    return false;
}

static bool git_ensure_checkout(const char *db_dir, const char *commit,
                                const char *checkout_dir, QudsDiagList *diags) {
    if (pl_dir_exists(checkout_dir)) return true;

    char parent[1024];
    pl_copy_cstr(parent, sizeof(parent), checkout_dir);
    char *sl = strrchr(parent, '/');
    if (sl) {
        *sl = '\0';
        if (!pl_mkdir_p(parent)) {
            pl_report_error(diags, "E340", "failed to create git checkout cache directory");
            return false;
        }
    }

    char tmp_dir[1152];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s.tmp.%ld", checkout_dir, (long)getpid());
    if (!pl_mkdir_p(tmp_dir)) {
        pl_report_error(diags, "E340", "failed to create temporary git checkout directory");
        return false;
    }

    QudsBuf cmd;
    quds_buf_init(&cmd);
    quds_buf_append(&cmd, "git --git-dir=");
    pl_shell_quote(&cmd, db_dir);
    quds_buf_append(&cmd, " archive ");
    pl_shell_quote(&cmd, commit);
    quds_buf_append(&cmd, " | tar -x -C ");
    pl_shell_quote(&cmd, tmp_dir);
    quds_buf_append(&cmd, " 2>&1");

    char err_out[512];
    int rc = pl_run_capture(cmd.data, err_out, sizeof(err_out));
    quds_buf_free(&cmd);
    if (rc != 0) {
        char msg[768];
        pl_trim_right(err_out);
        snprintf(msg, sizeof(msg), "failed to extract git commit %.12s: %s", commit, err_out);
        pl_report_error(diags, "E340", msg);
        return false;
    }

    if (rename(tmp_dir, checkout_dir) != 0 && !pl_dir_exists(checkout_dir)) {
        pl_report_error(diags, "E340", "failed to finalize git checkout directory");
        return false;
    }
    return true;
}

static bool resolve_git_dep(const QudsManifestDep *d, const QudsLockFile *existing_lock,
                            bool has_existing_lock, const QudsResolveOptions *ropts,
                            char out_pkg_dir[1024], char out_source[768],
                            char out_commit[64], char out_checksum[80],
                            QudsDiagList *diags) {
    format_git_lock_source(d, out_source, 768);
    const char *pkg_key = d->package_name[0] ? d->package_name : d->name;

    /* Check if lockfile already pins this exact git source */
    const QudsLockEntry *locked = NULL;
    if (has_existing_lock) {
        const QudsLockEntry *cand = lock_find_entry(existing_lock, pkg_key);
        if (!cand) cand = lock_find_entry(existing_lock, d->name);
        if (cand && strcmp(cand->source, out_source) == 0 && is_full_sha40(cand->commit)) {
            bool updating_this = ropts->force_update &&
                                 (!ropts->update_pkg || !ropts->update_pkg[0] ||
                                  strcmp(ropts->update_pkg, d->name) == 0 ||
                                  strcmp(ropts->update_pkg, pkg_key) == 0);
            if (!updating_this) locked = cand;
        }
    }

    char cache_root[512];
    get_cache_root(cache_root, sizeof(cache_root));

    char url_sha[65];
    quds_sha256_bytes(d->git_url, strlen(d->git_url), url_sha);
    char db_parent[768], db_dir[832], db_head[864];
    snprintf(db_parent, sizeof(db_parent), "%s/git/db", cache_root);
    snprintf(db_dir, sizeof(db_dir), "%s/%.16s", db_parent, url_sha);
    snprintf(db_head, sizeof(db_head), "%s/HEAD", db_dir);

    char commit[41] = {0};
    char checkout_dir[1024] = {0};

    /* Fast path: locked commit checkout already on disk! */
    if (locked) {
        pl_copy_cstr(commit, sizeof(commit), locked->commit);
        snprintf(checkout_dir, sizeof(checkout_dir), "%s/git/checkouts/%s-%.12s",
                 cache_root, pkg_key, commit);
    }

    if (!checkout_dir[0] || !pl_dir_exists(checkout_dir)) {
        bool db_exists = pl_file_exists(db_head);
        bool fetched_online = false;

        if (!db_exists) {
            if (ropts->offline) {
                char msg[768];
                snprintf(msg, sizeof(msg),
                         "dependency '%s' (%s) is not cached and --offline was specified",
                         d->name, d->git_url);
                pl_report_error(diags, "E342", msg);
                return false;
            }
            if (!pl_mkdir_p(db_parent)) {
                pl_report_error(diags, "E340", "failed to create git cache db directory");
                return false;
            }
            QudsBuf cmd;
            quds_buf_init(&cmd);
            quds_buf_append(&cmd, "GIT_TERMINAL_PROMPT=0 git clone --bare --quiet ");
            pl_shell_quote(&cmd, d->git_url);
            quds_buf_push_char(&cmd, ' ');
            pl_shell_quote(&cmd, db_dir);
            quds_buf_append(&cmd, " 2>&1");

            char err_out[512];
            int rc = pl_run_capture(cmd.data, err_out, sizeof(err_out));
            quds_buf_free(&cmd);
            if (rc != 0) {
                pl_trim_right(err_out);
                char msg[1408];
                snprintf(msg, sizeof(msg), "git fetch failed for '%s' (%s): %s",
                         d->name, d->git_url, err_out);
                pl_report_error(diags, "E340", msg);
                return false;
            }
            fetched_online = true;
        } else {
            bool need_fetch = false;
            if (ropts->force_update &&
                (!ropts->update_pkg || !ropts->update_pkg[0] ||
                 strcmp(ropts->update_pkg, d->name) == 0 ||
                 strcmp(ropts->update_pkg, pkg_key) == 0)) {
                need_fetch = true;
            } else if (!git_resolve_ref_in_db(db_dir, d, locked ? locked->commit : NULL, commit)) {
                need_fetch = true;
            }

            if (need_fetch) {
                if (ropts->offline) {
                    char msg[1024];
                    snprintf(msg, sizeof(msg),
                             "git ref for dependency '%s' (%s) is not in local cache (--offline)",
                             d->name, d->git_url);
                    pl_report_error(diags, "E342", msg);
                    return false;
                }
                QudsBuf cmd;
                quds_buf_init(&cmd);
                quds_buf_append(&cmd, "GIT_TERMINAL_PROMPT=0 git --git-dir=");
                pl_shell_quote(&cmd, db_dir);
                quds_buf_append(&cmd,
                                " fetch --quiet --tags --force origin "
                                "\"+refs/heads/*:refs/heads/*\" \"+refs/tags/*:refs/tags/*\" 2>&1");

                char err_out[512];
                int rc = pl_run_capture(cmd.data, err_out, sizeof(err_out));
                quds_buf_free(&cmd);
                if (rc != 0) {
                    pl_trim_right(err_out);
                    char msg[1408];
                    snprintf(msg, sizeof(msg), "git fetch failed for '%s' (%s): %s",
                             d->name, d->git_url, err_out);
                    pl_report_error(diags, "E340", msg);
                    return false;
                }
                fetched_online = true;
            }
        }

        if (!commit[0] || fetched_online) {
            if (!git_resolve_ref_in_db(db_dir, d, locked ? locked->commit : NULL, commit)) {
                const char *want = d->git_tag[0] ? d->git_tag :
                                   d->git_branch[0] ? d->git_branch :
                                   d->git_rev[0] ? d->git_rev : "HEAD";
                char msg[768];
                snprintf(msg, sizeof(msg), "git ref '%s' not found in repository '%s'",
                         want, d->git_url);
                pl_report_error(diags, ropts->offline ? "E342" : "E344", msg);
                return false;
            }
        }

        snprintf(checkout_dir, sizeof(checkout_dir), "%s/git/checkouts/%s-%.12s",
                 cache_root, pkg_key, commit);
        if (!git_ensure_checkout(db_dir, commit, checkout_dir, diags)) {
            return false;
        }
    }

    char pkg_dir[1408];
    if (d->subdir[0]) {
        snprintf(pkg_dir, sizeof(pkg_dir), "%s/%s", checkout_dir, d->subdir);
        if (!pl_dir_exists(pkg_dir)) {
            char msg[1408];
            snprintf(msg, sizeof(msg), "subdir '%s' not found in git package '%s' at %.12s",
                     d->subdir, d->name, commit);
            pl_report_error(diags, "E344", msg);
            return false;
        }
    } else {
        pl_copy_cstr(pkg_dir, sizeof(pkg_dir), checkout_dir);
    }

    char hex[65];
    if (!quds_sha256_package_tree(pkg_dir, hex)) {
        pl_report_error(diags, "E340", "failed to compute SHA-256 checksum for git package tree");
        return false;
    }
    snprintf(out_checksum, 80, "sha256:%s", hex);

    if (locked && locked->checksum[0] && strcmp(locked->checksum, out_checksum) != 0) {
        char msg[768];
        snprintf(msg, sizeof(msg),
                 "checksum mismatch for package '%s': lockfile expects %s, computed %s",
                 pkg_key, locked->checksum, out_checksum);
        pl_report_error(diags, "E343", msg);
        return false;
    }

    pl_copy_cstr(out_pkg_dir, 1024, pkg_dir);
    pl_copy_cstr(out_commit, 64, commit);
    return true;
}

/* =========================================================================
 * Dependency Graph Resolver (`quds_manifest_resolve_deps`)
 * ========================================================================= */
static char g_res_pool[256][1024];
static size_t g_res_pool_used = 0;

static const char *res_pool_dup(const char *s) {
    if (!s || g_res_pool_used >= 256) return s;
    char *slot = g_res_pool[g_res_pool_used++];
    pl_copy_cstr(slot, 1024, s);
    return slot;
}

typedef struct VisitNode {
    char canon_dir[1024];
    char pkg_name[128];
    int state; /* 1 = visiting, 2 = done */
} VisitNode;

typedef struct ResolveCtx {
    char root_canon[1024];
    const QudsResolveOptions *ropts;
    QudsLockFile existing_lock;
    bool has_existing_lock;
    QudsLockFile new_lock;
    VisitNode nodes[128];
    size_t node_count;
    char stack_names[64][128];
    size_t stack_depth;
    QudsDepSpec *out_deps;
    size_t *out_dep_count;
    size_t max_deps;
    QudsDiagList *diags;
} ResolveCtx;

static const QudsTargetConfig *pick_target_cfg(const QudsManifest *m, int active_os) {
    if (active_os == 1) return &m->target_windows;
    if (active_os == 2) return &m->target_macos;
    if (active_os == 3) return &m->target_android;
    if (active_os == 4) return &m->target_wasm;
    return &m->target_linux;
}

static int find_visit_node(const ResolveCtx *ctx, const char *canon_dir) {
    for (size_t i = 0; i < ctx->node_count; i++) {
        if (strcmp(ctx->nodes[i].canon_dir, canon_dir) == 0) return (int)i;
    }
    return -1;
}

static QudsLockEntry *lock_get_or_add(QudsLockFile *lock, const char *name) {
    for (size_t i = 0; i < lock->entry_count; i++) {
        if (strcmp(lock->entries[i].name, name) == 0) return &lock->entries[i];
    }
    if (lock->entry_count >= 128) return NULL;
    QudsLockEntry *e = &lock->entries[lock->entry_count++];
    memset(e, 0, sizeof(*e));
    pl_copy_cstr(e->name, sizeof(e->name), name);
    return e;
}

static void lock_entry_add_dep(QudsLockEntry *e, const char *dep_pkg_name) {
    if (!e || !dep_pkg_name || !dep_pkg_name[0]) return;
    for (size_t i = 0; i < e->dep_count; i++) {
        if (strcmp(e->deps[i], dep_pkg_name) == 0) return;
    }
    if (e->dep_count < 32) {
        pl_copy_cstr(e->deps[e->dep_count++], sizeof(e->deps[0]), dep_pkg_name);
    }
}

static void record_out_dep(ResolveCtx *ctx, const char *import_name, const char *dir_path) {
    if (!ctx->out_deps || !ctx->out_dep_count) return;
    for (size_t i = 0; i < *ctx->out_dep_count; i++) {
        if (strcmp(ctx->out_deps[i].name, import_name) == 0) return;
    }
    if (*ctx->out_dep_count < ctx->max_deps) {
        ctx->out_deps[*ctx->out_dep_count].name = res_pool_dup(import_name);
        ctx->out_deps[*ctx->out_dep_count].path = res_pool_dup(dir_path);
        (*ctx->out_dep_count)++;
    }
}

static bool resolve_pkg_recursive(ResolveCtx *ctx, const char *pkg_dir,
                                  const QudsManifest *m, QudsLockEntry *parent_lock_entry) {
    const QudsTargetConfig *tc = pick_target_cfg(m, ctx->ropts->active_os);

    const QudsManifestDep *all_deps[48];
    size_t total = 0;
    for (size_t i = 0; i < m->dep_count && total < 48; i++) all_deps[total++] = &m->deps[i];
    if (tc) {
        for (size_t i = 0; i < tc->dep_count && total < 48; i++) all_deps[total++] = &tc->deps[i];
    }

    for (size_t i = 0; i < total; i++) {
        const QudsManifestDep *d = all_deps[i];
        char child_dir[1024] = {0};
        char child_canon[1024] = {0};
        char lock_src[768] = {0};
        char commit[64] = {0};
        char checksum[80] = {0};

        if (d->source_kind == DEP_SRC_PATH) {
            char joined[1536];
            if (d->path[0] == '/') {
                pl_copy_cstr(joined, sizeof(joined), d->path);
            } else {
                snprintf(joined, sizeof(joined), "%s/%s", pkg_dir, d->path);
            }
            char real_buf[4096];
            if (!realpath(joined, real_buf) || !pl_dir_exists(real_buf)) {
                char msg[768];
                snprintf(msg, sizeof(msg), "dependency '%s' path '%s' does not exist",
                         d->name, d->path);
                pl_report_error(ctx->diags, "E300", msg);
                return false;
            }
            pl_copy_cstr(child_dir, sizeof(child_dir), real_buf);
            pl_copy_cstr(child_canon, sizeof(child_canon), real_buf);
            snprintf(lock_src, sizeof(lock_src), "path+%s", d->path);
        } else if (d->source_kind == DEP_SRC_GIT) {
            if (!resolve_git_dep(d, &ctx->existing_lock, ctx->has_existing_lock,
                                 ctx->ropts, child_dir, lock_src, commit, checksum, ctx->diags)) {
                return false;
            }
            char real_buf[4096];
            if (realpath(child_dir, real_buf)) {
                pl_copy_cstr(child_canon, sizeof(child_canon), real_buf);
            } else {
                pl_copy_cstr(child_canon, sizeof(child_canon), child_dir);
            }
        } else {
            continue;
        }

        /* Cycle check (E319) */
        int existing_idx = find_visit_node(ctx, child_canon);
        if (existing_idx >= 0 && ctx->nodes[existing_idx].state == 1) {
            QudsBuf cyc;
            quds_buf_init(&cyc);
            quds_buf_append(&cyc, "dependency cycle detected: ");
            for (size_t s = 0; s < ctx->stack_depth; s++) {
                quds_buf_append(&cyc, ctx->stack_names[s]);
                quds_buf_append(&cyc, " -> ");
            }
            quds_buf_append(&cyc, ctx->nodes[existing_idx].pkg_name[0]
                                      ? ctx->nodes[existing_idx].pkg_name
                                      : d->name);
            pl_report_error(ctx->diags, "E319", cyc.data ? cyc.data : "dependency cycle detected");
            quds_buf_free(&cyc);
            return false;
        }

        /* Load dependency manifest if present */
        QudsManifest child_m;
        memset(&child_m, 0, sizeof(child_m));
        char child_mpath[1200];
        bool child_legacy = false;
        bool has_child_m = false;
        if (quds_manifest_find_in_dir(child_canon, child_mpath, sizeof(child_mpath), &child_legacy)) {
            if (!quds_manifest_load_ex(child_mpath, &child_m, ctx->diags, false)) {
                return false;
            }
            has_child_m = true;
        }

        /* Strict package.name match (E317) when parent uses quds.spec */
        const char *expected_name = d->package_name[0] ? d->package_name : d->name;
        if (has_child_m && child_m.name[0] && !m->is_legacy_toml) {
            if (strcmp(child_m.name, expected_name) != 0) {
                char msg[1024];
                snprintf(msg, sizeof(msg),
                         "dependency '%s' points to package '%s' (expected '%s'; add 'package: %s' to alias)",
                         d->name, child_m.name, expected_name, child_m.name);
                pl_report_error(ctx->diags, "E317", msg);
                return false;
            }
        }

        const char *real_pkg_name = (has_child_m && child_m.name[0]) ? child_m.name : expected_name;
        record_out_dep(ctx, d->name, child_dir);

        if (parent_lock_entry) {
            lock_entry_add_dep(parent_lock_entry, real_pkg_name);
        }

        QudsLockEntry *child_lock = lock_get_or_add(&ctx->new_lock, real_pkg_name);
        if (child_lock) {
            if (!child_lock->version[0]) {
                pl_copy_cstr(child_lock->version, sizeof(child_lock->version),
                             (has_child_m && child_m.version[0]) ? child_m.version : "0.1.0");
            }
            if (!child_lock->source[0]) {
                pl_copy_cstr(child_lock->source, sizeof(child_lock->source), lock_src);
            }
            if (!child_lock->commit[0] && commit[0]) {
                pl_copy_cstr(child_lock->commit, sizeof(child_lock->commit), commit);
            }
            if (!child_lock->checksum[0] && checksum[0]) {
                pl_copy_cstr(child_lock->checksum, sizeof(child_lock->checksum), checksum);
            }
        }

        if (existing_idx < 0 && has_child_m) {
            if (ctx->node_count >= 128) continue;
            size_t ni = ctx->node_count++;
            pl_copy_cstr(ctx->nodes[ni].canon_dir, sizeof(ctx->nodes[ni].canon_dir), child_canon);
            pl_copy_cstr(ctx->nodes[ni].pkg_name, sizeof(ctx->nodes[ni].pkg_name), real_pkg_name);
            ctx->nodes[ni].state = 1;

            if (ctx->stack_depth < 64) {
                pl_copy_cstr(ctx->stack_names[ctx->stack_depth++], 128, real_pkg_name);
            }
            bool ok = resolve_pkg_recursive(ctx, child_canon, &child_m, child_lock);
            if (ctx->stack_depth > 0) ctx->stack_depth--;
            ctx->nodes[ni].state = 2;
            if (!ok) return false;
        }
    }

    return true;
}

bool quds_manifest_resolve_deps(const char *root_dir, const QudsManifest *root_manifest,
                                const QudsResolveOptions *ropts,
                                QudsDepSpec *out_deps, size_t *out_dep_count, size_t max_deps,
                                QudsDiagList *diags) {
    if (!root_dir || !root_manifest) return false;
    g_res_pool_used = 0;
    if (out_dep_count) *out_dep_count = 0;

    QudsResolveOptions def_opts;
    if (!ropts) {
        memset(&def_opts, 0, sizeof(def_opts));
        ropts = &def_opts;
    }

    ResolveCtx *ctx = (ResolveCtx *)calloc(1, sizeof(ResolveCtx));
    if (!ctx) return false;

    char real_buf[4096];
    if (realpath(root_dir, real_buf)) {
        pl_copy_cstr(ctx->root_canon, sizeof(ctx->root_canon), real_buf);
    } else {
        pl_copy_cstr(ctx->root_canon, sizeof(ctx->root_canon), root_dir);
    }
    ctx->ropts = ropts;
    ctx->new_lock.lock_version = 1;
    ctx->out_deps = out_deps;
    ctx->out_dep_count = out_dep_count;
    ctx->max_deps = max_deps;
    ctx->diags = diags;

    char lock_path[1200];
    snprintf(lock_path, sizeof(lock_path), "%s/quds.lock", ctx->root_canon);
    ctx->has_existing_lock = quds_lock_load(lock_path, &ctx->existing_lock);

    /* Mark root package as visiting on DFS stack so direct or indirect self-cycles fail (E319) */
    ctx->node_count = 1;
    pl_copy_cstr(ctx->nodes[0].canon_dir, sizeof(ctx->nodes[0].canon_dir), ctx->root_canon);
    pl_copy_cstr(ctx->nodes[0].pkg_name, sizeof(ctx->nodes[0].pkg_name),
                 root_manifest->name[0] ? root_manifest->name : "<root>");
    ctx->nodes[0].state = 1;
    ctx->stack_depth = 1;
    pl_copy_cstr(ctx->stack_names[0], 128, ctx->nodes[0].pkg_name);

    bool ok = resolve_pkg_recursive(ctx, ctx->root_canon, root_manifest, NULL);
    ctx->nodes[0].state = 2;

    if (ok) {
        bool has_deps = ctx->new_lock.entry_count > 0;
        bool changed = !ctx->has_existing_lock ||
                       !locks_semantically_equal(&ctx->existing_lock, &ctx->new_lock);

        if (ropts->locked) {
            if (has_deps && changed) {
                pl_report_error(diags, "E341",
                                "quds.lock is missing or out of date (command run with --locked)");
                ok = false;
            }
        } else if (has_deps && (!root_manifest->is_legacy_toml || ropts->force_update)) {
            if (changed || ropts->force_update) {
                if (!quds_lock_write(lock_path, &ctx->new_lock)) {
                    pl_report_error(diags, "E300", "failed to write quds.lock");
                    ok = false;
                }
            }
        }
    }

    free(ctx);
    return ok;
}

/* =========================================================================
 * `quds update [name]`
 * ========================================================================= */
int quds_update_run(const char *pkg_name, bool offline, int active_os) {
    QudsManifest m;
    char mpath[1024];
    bool is_legacy = false;
    if (!quds_manifest_find_in_dir(".", mpath, sizeof(mpath), &is_legacy)) {
        fprintf(stderr, "quds update: error[E300]: no quds.spec found in current directory\n");
        return 1;
    }
    if (!quds_manifest_load_ex(mpath, &m, NULL, true)) {
        return 1;
    }

    QudsResolveOptions ropts;
    memset(&ropts, 0, sizeof(ropts));
    ropts.offline = offline;
    ropts.force_update = true;
    ropts.update_pkg = pkg_name;
    ropts.active_os = active_os;

    QudsDepSpec deps[64];
    size_t dep_count = 0;
    if (!quds_manifest_resolve_deps(".", &m, &ropts, deps, &dep_count, 64, NULL)) {
        return 1;
    }

    if (pkg_name && pkg_name[0]) {
        printf("Updated dependency '%s' in quds.lock (%zu total dependencies)\n", pkg_name, dep_count);
    } else {
        printf("Updated quds.lock (%zu dependencies resolved)\n", dep_count);
    }
    return 0;
}
