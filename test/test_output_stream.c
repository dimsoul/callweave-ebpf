// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "core/output_stream.h"
#include "test_check.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct cw_capture_control control = CW_CAPTURE_CONTROL_INITIALIZER;
    struct cw_output_console console = {0};
    char block[4096];
    int out_flags = fcntl(STDOUT_FILENO, F_GETFL);
    int err_flags = fcntl(STDERR_FILENO, F_GETFL);
    int error = 0;
    FILE *stream;

    CHECK(argc == 3);
    memset(block, 'x', sizeof(block));
    CHECK(cw_capture_control_init(&control) == 0);
    CHECK(cw_output_console_init(&console, &control) == 0);
    CHECK(fcntl(STDOUT_FILENO, F_GETFL) == out_flags);
    CHECK(fcntl(STDERR_FILENO, F_GETFL) == err_flags);
    if (!strcmp(argv[2], "finalizing"))
        cw_capture_request_stop(&control, CW_STOP_DURATION);
    stream = !strcmp(argv[1], "stdout") ? stdout :
             !strcmp(argv[1], "stderr") ? stderr :
             cw_output_open(argv[1], &control);
    if (!stream) {
        error = 1;
    } else {
        for (int i = 0; i < 64; i++) {
            if (fwrite(block, 1, sizeof(block), stream) != sizeof(block)) {
                error = 1;
                break;
            }
        }
        if (fflush(stream))
            error = 1;
        if (stream != stdout && stream != stderr && fclose(stream))
            error = 1;
    }
    if (cw_output_console_destroy(&console))
        error = 1;
    bool cancelled = cw_capture_cancelled(&control);
    cw_capture_control_destroy(&control);
    /* Restoring the original mask must not deliver a pending SIGPIPE. */
    return cancelled ? 2 : error ? 3 : 0;
}
