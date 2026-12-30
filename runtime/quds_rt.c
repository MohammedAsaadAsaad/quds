#include "quds_rt.h"

void quds_write_i64(int64_t v) {
    printf("%" PRId64, v);
}

void quds_write_u64(uint64_t v) {
    printf("%" PRIu64, v);
}

void quds_write_f64(double v) {
    printf("%.15g", v);
}

void quds_write_bool(bool v) {
    fputs(v ? "true" : "false", stdout);
}

void quds_write_str(QudsString v) {
    if (v.byte_len > 0 && v.data) {
        fwrite(v.data, 1, (size_t)v.byte_len, stdout);
    }
}

void quds_print_i64(int64_t v) {
    quds_write_i64(v);
    fputc('\n', stdout);
}

void quds_print_u64(uint64_t v) {
    quds_write_u64(v);
    fputc('\n', stdout);
}

void quds_print_f64(double v) {
    quds_write_f64(v);
    fputc('\n', stdout);
}

void quds_print_bool(bool v) {
    quds_write_bool(v);
    fputc('\n', stdout);
}

void quds_print_str(QudsString v) {
    quds_write_str(v);
    fputc('\n', stdout);
}

_Noreturn void quds_panic(const char *file, uint32_t line, QudsString msg) {
    fprintf(stderr, "panic at %s:%u: ", file ? file : "<unknown>", line);
    if (msg.byte_len > 0 && msg.data) {
        fwrite(msg.data, 1, (size_t)msg.byte_len, stderr);
    }
    fputc('\n', stderr);
    exit(1);
}

void quds_check_step(const char *file, uint32_t line, int64_t step) {
    if (step == 0) {
        quds_panic(file, line, quds_str_lit("range step cannot be 0", 22));
    }
}

void quds_check_repeat(const char *file, uint32_t line, int64_t count) {
    if (count < 0) {
        quds_panic(file, line, quds_str_lit("repeat count cannot be negative", 31));
    }
}

int64_t quds_idiv_i64(const char *file, uint32_t line, int64_t a, int64_t b) {
    if (b == 0) {
        quds_panic(file, line, quds_str_lit("integer division by zero", 24));
    }
    if (a == INT64_MIN && b == -1) {
        quds_panic(file, line, quds_str_lit("integer division overflow", 25));
    }
    return a / b;
}

int64_t quds_mod_i64(const char *file, uint32_t line, int64_t a, int64_t b) {
    if (b == 0) {
        quds_panic(file, line, quds_str_lit("integer modulo by zero", 22));
    }
    if (a == INT64_MIN && b == -1) {
        return 0;
    }
    return a % b;
}
