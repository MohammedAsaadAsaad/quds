#ifndef QUDS_RT_H
#define QUDS_RT_H

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Phase 1 UTF-8 String view (trailing NUL guaranteed on literals & owned strings) */
typedef struct QudsString {
    const char *data;
    int64_t byte_len;
} QudsString;

static inline QudsString quds_str_lit(const char *data, int64_t byte_len) {
    QudsString s;
    s.data = data;
    s.byte_len = byte_len;
    return s;
}

static inline bool quds_str_eq(QudsString a, QudsString b) {
    if (a.byte_len != b.byte_len) {
        return false;
    }
    if (a.byte_len == 0) {
        return true;
    }
    return memcmp(a.data, b.data, (size_t)a.byte_len) == 0;
}

static inline int quds_str_cmp(QudsString a, QudsString b) {
    int64_t min_len = a.byte_len < b.byte_len ? a.byte_len : b.byte_len;
    int cmp = min_len > 0 ? memcmp(a.data, b.data, (size_t)min_len) : 0;
    if (cmp != 0) {
        return cmp;
    }
    if (a.byte_len < b.byte_len) return -1;
    if (a.byte_len > b.byte_len) return 1;
    return 0;
}

void quds_print_i64(int64_t v);
void quds_print_u64(uint64_t v);
void quds_print_f64(double v);
void quds_print_bool(bool v);
void quds_print_str(QudsString v);

void quds_write_i64(int64_t v);
void quds_write_u64(uint64_t v);
void quds_write_f64(double v);
void quds_write_bool(bool v);
void quds_write_str(QudsString v);

#if defined(__GNUC__) || defined(__clang__)
#define QUDS_UNUSED __attribute__((unused))
#else
#define QUDS_UNUSED
#endif

_Noreturn void quds_panic(const char *file, uint32_t line, QudsString msg);
void quds_check_step(const char *file, uint32_t line, int64_t step);
void quds_check_repeat(const char *file, uint32_t line, int64_t count);
int64_t quds_idiv_i64(const char *file, uint32_t line, int64_t a, int64_t b);
int64_t quds_mod_i64(const char *file, uint32_t line, int64_t a, int64_t b);

#endif /* QUDS_RT_H */
