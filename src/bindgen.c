#include "bindgen.h"

#include "arena.h"
#include "source.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void trim_slice(const char **start, const char **end) {
    while (*start < *end && isspace((unsigned char)**start)) (*start)++;
    while (*end > *start && isspace((unsigned char)(*(*end - 1)))) (*end)--;
}

static bool map_c_type_to_quds(const char *start, const char *end, QudsBuf *out) {
    trim_slice(&start, &end);
    /* Strip leading const/extern/static/inline qualifiers */
    for (;;) {
        size_t len = (size_t)(end - start);
        if (len > 6 && strncmp(start, "const ", 6) == 0) { start += 6; trim_slice(&start, &end); }
        else if (len > 7 && strncmp(start, "extern ", 7) == 0) { start += 7; trim_slice(&start, &end); }
        else if (len > 7 && strncmp(start, "static ", 7) == 0) { start += 7; trim_slice(&start, &end); }
        else if (len > 7 && strncmp(start, "inline ", 7) == 0) { start += 7; trim_slice(&start, &end); }
        else break;
    }

    size_t len = (size_t)(end - start);
    if (len == 0) return false;

    /* Pointer types */
    if (end[-1] == '*') {
        const char *inner_end = end - 1;
        trim_slice(&start, &inner_end);
        QudsBuf inner;
        quds_buf_init(&inner);
        if (inner_end > start && strncmp(start, "char", 4) == 0 && (size_t)(inner_end - start) == 4) {
            quds_buf_append(out, "Ptr<u8>");
        } else if (inner_end > start && strncmp(start, "void", 4) == 0 && (size_t)(inner_end - start) == 4) {
            quds_buf_append(out, "Ptr<u8>");
        } else if (map_c_type_to_quds(start, inner_end, &inner)) {
            quds_buf_appendf(out, "Ptr<%s>", inner.data);
        } else {
            quds_buf_free(&inner);
            return false;
        }
        quds_buf_free(&inner);
        return true;
    }

    QudsStrView sv = quds_sv_from_parts(start, len);
    if (quds_sv_eq_cstr(sv, "void")) { quds_buf_append(out, "void"); return true; }
    if (quds_sv_eq_cstr(sv, "bool") || quds_sv_eq_cstr(sv, "_Bool")) { quds_buf_append(out, "bool"); return true; }
    if (quds_sv_eq_cstr(sv, "int8_t") || quds_sv_eq_cstr(sv, "signed char")) { quds_buf_append(out, "i8"); return true; }
    if (quds_sv_eq_cstr(sv, "int16_t") || quds_sv_eq_cstr(sv, "short")) { quds_buf_append(out, "i16"); return true; }
    if (quds_sv_eq_cstr(sv, "int32_t") || quds_sv_eq_cstr(sv, "int")) { quds_buf_append(out, "i32"); return true; }
    if (quds_sv_eq_cstr(sv, "int64_t") || quds_sv_eq_cstr(sv, "long") || quds_sv_eq_cstr(sv, "long long")) {
        quds_buf_append(out, "int");
        return true;
    }
    if (quds_sv_eq_cstr(sv, "uint8_t") || quds_sv_eq_cstr(sv, "unsigned char") || quds_sv_eq_cstr(sv, "char")) {
        quds_buf_append(out, "u8");
        return true;
    }
    if (quds_sv_eq_cstr(sv, "uint16_t") || quds_sv_eq_cstr(sv, "unsigned short")) { quds_buf_append(out, "u16"); return true; }
    if (quds_sv_eq_cstr(sv, "uint32_t") || quds_sv_eq_cstr(sv, "unsigned int") || quds_sv_eq_cstr(sv, "unsigned")) {
        quds_buf_append(out, "u32");
        return true;
    }
    if (quds_sv_eq_cstr(sv, "uint64_t") || quds_sv_eq_cstr(sv, "unsigned long") || quds_sv_eq_cstr(sv, "unsigned long long")) {
        quds_buf_append(out, "u64");
        return true;
    }
    if (quds_sv_eq_cstr(sv, "size_t")) { quds_buf_append(out, "usize"); return true; }
    if (quds_sv_eq_cstr(sv, "ptrdiff_t") || quds_sv_eq_cstr(sv, "ssize_t")) { quds_buf_append(out, "isize"); return true; }
    if (quds_sv_eq_cstr(sv, "float")) { quds_buf_append(out, "f32"); return true; }
    if (quds_sv_eq_cstr(sv, "double")) { quds_buf_append(out, "double"); return true; }
    return false;
}

static const char *find_last_char(const char *s, const char *e, char ch) {
    while (e > s) {
        e--;
        if (*e == ch) return e;
    }
    return NULL;
}

static bool parse_c_prototype_line(const char *line, size_t len, QudsBuf *out) {
    const char *s = line;
    const char *e = line + len;
    trim_slice(&s, &e);
    if (s >= e || *s == '#' || (e - s >= 2 && s[0] == '/' && (s[1] == '/' || s[1] == '*'))) return false;
    if (e[-1] != ';') return false;
    e--; /* strip ';' */
    trim_slice(&s, &e);

    const char *lp = (const char *)memchr(s, '(', (size_t)(e - s));
    const char *rp = find_last_char(s, e, ')');
    if (!lp || !rp || rp < lp) return false;
    /* Skip typedefs / structs */
    if ((size_t)(lp - s) >= 7 && strncmp(s, "typedef", 7) == 0) return false;

    /* Extract function name right before '(' */
    const char *name_end = lp;
    while (name_end > s && isspace((unsigned char)name_end[-1])) name_end--;
    const char *name_start = name_end;
    while (name_start > s && (isalnum((unsigned char)name_start[-1]) || name_start[-1] == '_')) name_start--;
    if (name_start == name_end) return false;

    QudsBuf ret_ty;
    quds_buf_init(&ret_ty);
    if (!map_c_type_to_quds(s, name_start, &ret_ty)) {
        quds_buf_free(&ret_ty);
        return false;
    }

    QudsBuf params_out;
    quds_buf_init(&params_out);
    const char *p = lp + 1;
    const char *pend = rp;
    trim_slice(&p, &pend);

    bool ok = true;
    int param_idx = 0;
    if (!(pend - p == 4 && strncmp(p, "void", 4) == 0) && p < pend) {
        while (p < pend) {
            const char *comma = (const char *)memchr(p, ',', (size_t)(pend - p));
            const char *seg_end = comma ? comma : pend;
            const char *seg_start = p;
            trim_slice(&seg_start, &seg_end);
            if (seg_end - seg_start == 3 && strncmp(seg_start, "...", 3) == 0) {
                ok = false; /* variadics skipped in Phase 3 bindgen */
                break;
            }
            /* Split param type and optional param name */
            const char *pname_end = seg_end;
            const char *pname_start = pname_end;
            while (pname_start > seg_start && (isalnum((unsigned char)pname_start[-1]) || pname_start[-1] == '_')) {
                pname_start--;
            }
            QudsBuf pt;
            quds_buf_init(&pt);
            const char *actual_name_start = pname_start;
            size_t actual_name_len = (size_t)(pname_end - pname_start);
            if (pname_start > seg_start && map_c_type_to_quds(seg_start, pname_start, &pt)) {
                /* parsed both type and name */
            } else {
                quds_buf_clear(&pt);
                if (!map_c_type_to_quds(seg_start, seg_end, &pt)) {
                    quds_buf_free(&pt);
                    ok = false;
                    break;
                }
                actual_name_start = NULL;
                actual_name_len = 0;
            }
            if (param_idx > 0) quds_buf_append(&params_out, ", ");
            if (actual_name_start && actual_name_len > 0) {
                quds_buf_appendf(&params_out, "%.*s: %s", (int)actual_name_len, actual_name_start, pt.data);
            } else {
                quds_buf_appendf(&params_out, "arg%d: %s", param_idx, pt.data);
            }
            quds_buf_free(&pt);
            param_idx++;
            p = comma ? comma + 1 : pend;
        }
    }

    if (ok) {
        quds_buf_appendf(out, "  %.*s(%s)",
                         (int)(name_end - name_start), name_start,
                         params_out.data ? params_out.data : "");
        if (strcmp(ret_ty.data, "void") != 0) {
            quds_buf_appendf(out, " -> %s", ret_ty.data);
        }
        quds_buf_push_char(out, '\n');
    }

    quds_buf_free(&ret_ty);
    quds_buf_free(&params_out);
    return ok;
}

int quds_bindgen_run(const char *header_path, const char *include_name, const char *output_path) {
    QudsSource src;
    if (!quds_source_from_file(&src, header_path)) {
        fprintf(stderr, "quds bindgen: failed to read header '%s'\n", header_path);
        return 1;
    }

    const char *inc = include_name ? include_name : header_path;
    size_t inc_len = strlen(inc);
    if (inc_len >= 2 && inc[0] == '"' && inc[inc_len - 1] == '"') {
        inc++;
        inc_len -= 2;
    }
    QudsBuf out;
    quds_buf_init(&out);
    quds_buf_appendf(&out, "# Auto-generated by `quds bindgen` from %s\n", header_path);
    quds_buf_appendf(&out, "extern \"C\" header \"%.*s\":\n", (int)inc_len, inc);

    size_t bound_count = 0;
    for (uint32_t line = 1; line <= src.line_count; line++) {
        QudsStrView lv = quds_source_line(&src, line);
        if (parse_c_prototype_line(lv.data, lv.len, &out)) {
            bound_count++;
        }
    }

    int rc = 0;
    if (output_path) {
        FILE *fp = fopen(output_path, "wb");
        if (!fp) {
            fprintf(stderr, "quds bindgen: failed to write '%s'\n", output_path);
            rc = 1;
        } else {
            fwrite(out.data, 1, out.len, fp);
            fclose(fp);
        }
    } else {
        fwrite(out.data, 1, out.len, stdout);
    }

    fprintf(stderr, "quds bindgen: generated %zu C function bindings from '%s'\n", bound_count, header_path);
    quds_buf_free(&out);
    quds_source_free(&src);
    return rc;
}
