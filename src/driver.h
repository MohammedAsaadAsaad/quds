#ifndef QUDS_DRIVER_H
#define QUDS_DRIVER_H

#include <stdbool.h>

typedef enum QudsCommand {
    CMD_CHECK = 0,
    CMD_EMIT_C,
    CMD_BUILD,
    CMD_RUN
} QudsCommand;

typedef struct QudsDriverOptions {
    QudsCommand command;
    const char *input_path;
    const char *output_path;
    const char *cc_path;
    const char *runtime_dir;
    bool release;
    bool debug;
    bool sanitize;
    bool keep_c;
    bool emit_line_directives;
    bool memory_report;
    bool leak_check;
} QudsDriverOptions;

int quds_driver_run(const QudsDriverOptions *opts);

#endif /* QUDS_DRIVER_H */
