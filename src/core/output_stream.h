// SPDX-License-Identifier: MIT
#ifndef CALLWEAVE_OUTPUT_STREAM_H
#define CALLWEAVE_OUTPUT_STREAM_H

#include <stdio.h>
#include "core/capture_control.h"

struct cw_output_console {
    FILE *original_stdout;
    FILE *original_stderr;
};

/* Control must outlive every stream. Pipes/terminals/sockets wait on both sink
 * readiness and capture signals; ordinary filesystem writes retain OS semantics.
 * Cookie streams are write-only and deliberately do not expose a fileno(). */
FILE *cw_output_open(const char *path, struct cw_capture_control *control);
int cw_output_console_init(struct cw_output_console *console,
                           struct cw_capture_control *control);
int cw_output_console_destroy(struct cw_output_console *console);

#endif
