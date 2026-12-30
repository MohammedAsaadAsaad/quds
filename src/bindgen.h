#ifndef QUDS_BINDGEN_H
#define QUDS_BINDGEN_H

#include <stdbool.h>

/* Parse C prototypes from a .h header and emit a clean .quds `extern "C"` binding module */
int quds_bindgen_run(const char *header_path, const char *include_name, const char *output_path);

#endif /* QUDS_BINDGEN_H */
