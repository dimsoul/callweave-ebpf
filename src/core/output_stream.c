// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "core/output_stream.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

struct output_sink {
    int fd;
    int staging[2];
    size_t staged;
    int error;
    bool socket;
    struct cw_capture_control *control;
};

static ssize_t sink_write(void *cookie, const char *data, size_t size)
{
    struct output_sink *sink = cookie;
    size_t done = 0;

    while (done < size && !sink->error) {
        ssize_t written;

        if (cw_capture_cancelled(sink->control)) {
            sink->error = ECANCELED;
            break;
        }
        if (sink->staging[0] >= 0) {
            /* Some inherited pipes cannot be reopened (e.g. created by another
             * UID). splice's NONBLOCK flag handles both pipe endpoints without
             * changing the shared destination's file status flags. */
            if (!sink->staged) {
                size_t chunk = size - done < 4096 ? size - done : 4096;
                written = write(sink->staging[1], data + done, chunk);
                if (written <= 0) {
                    sink->error = written < 0 ? errno : EIO;
                    break;
                }
                sink->staged = (size_t)written;
            }
            written = splice(sink->staging[0], NULL, sink->fd, NULL,
                             sink->staged, SPLICE_F_NONBLOCK);
            if (written > 0)
                sink->staged -= (size_t)written;
        } else {
            written = sink->socket ?
                send(sink->fd, data + done, size - done, MSG_DONTWAIT | MSG_NOSIGNAL) :
                write(sink->fd, data + done, size - done);
        }
        if (written > 0) {
            done += (size_t)written;
            continue;
        }
        if (written < 0 && errno == EINTR)
            continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd fds[] = {
                {.fd = sink->fd, .events = POLLOUT},
                {.fd = cw_capture_signal_fd(sink->control), .events = POLLIN},
            };
            int result;

            do {
                result = poll(fds, 2, -1);
            } while (result < 0 && errno == EINTR);
            if (result < 0)
                sink->error = errno;
            else if ((fds[0].revents | fds[1].revents) & POLLNVAL)
                sink->error = EBADF;
            /* Retry write on HUP/ERR to obtain the real sink error. A signal
             * wakes poll even if the consumer never reads another byte. */
            continue;
        }
        sink->error = written < 0 ? errno : EIO;
    }
    if (sink->error) {
        errno = sink->error;
        if (sink->error != ECANCELED)
            cw_capture_request_stop(sink->control, CW_STOP_OUTPUT_ERROR);
    }
    return (ssize_t)done;
}

static int sink_close(void *cookie)
{
    struct output_sink *sink = cookie;
    int error = sink->error;

    if (close(sink->fd) && !error)
        error = errno;
    if (sink->staging[0] >= 0) {
        close(sink->staging[0]);
        close(sink->staging[1]);
    }
    free(sink);
    if (error)
        errno = error;
    return error ? -1 : 0;
}

/* Takes ownership of fd, including on failure. */
static FILE *sink_open(int fd, bool socket, bool pipe_bridge,
                       struct cw_capture_control *control)
{
    cookie_io_functions_t functions = {.write = sink_write, .close = sink_close};
    struct output_sink *sink = calloc(1, sizeof(*sink));
    FILE *stream;
    int error;

    if (!sink) {
        close(fd);
        return NULL;
    }
    sink->fd = fd;
    sink->staging[0] = sink->staging[1] = -1;
    sink->socket = socket;
    sink->control = control;
    if (pipe_bridge && pipe2(sink->staging, O_NONBLOCK | O_CLOEXEC)) {
        error = errno;
        sink_close(sink);
        errno = error;
        return NULL;
    }
    stream = fopencookie(sink, "w", functions);
    if (!stream) {
        error = errno;
        sink_close(sink);
        errno = error;
    }
    return stream;
}

static FILE *console_stream(int original_fd, struct cw_capture_control *control)
{
    struct stat info;
    bool pipe_bridge = false;
    int fd;

    if (fstat(original_fd, &info))
        return NULL;
    if (S_ISFIFO(info.st_mode) || S_ISCHR(info.st_mode)) {
        char path[64];

        /* dup()+F_SETFL would change the caller's shared open-file description
         * (and any --exec child). Reopen for independent nonblocking flags. */
        snprintf(path, sizeof(path), "/proc/self/fd/%d", original_fd);
        fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
        if (fd < 0 && S_ISFIFO(info.st_mode)) {
            fd = fcntl(original_fd, F_DUPFD_CLOEXEC, 3);
            pipe_bridge = true;
        }
    } else {
        fd = fcntl(original_fd, F_DUPFD_CLOEXEC, 3);
    }
    if (fd < 0)
        return NULL;
    return sink_open(fd, S_ISSOCK(info.st_mode), pipe_bridge, control);
}

FILE *cw_output_open(const char *path, struct cw_capture_control *control)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NONBLOCK, 0666);

    if (fd < 0)
        return NULL;
    return sink_open(fd, false, false, control);
}

int cw_output_console_init(struct cw_output_console *console,
                           struct cw_capture_control *control)
{
    FILE *out = console_stream(STDOUT_FILENO, control), *err;

    if (!out)
        return -errno;
    err = console_stream(STDERR_FILENO, control);
    if (!err) {
        int error = errno;
        fclose(out);
        return -error;
    }
    setvbuf(err, NULL, _IONBF, 0);
    if (isatty(STDOUT_FILENO))
        setvbuf(out, NULL, _IOLBF, 0);
    console->original_stdout = stdout;
    console->original_stderr = stderr;
    stdout = out;
    stderr = err;
    return 0;
}

int cw_output_console_destroy(struct cw_output_console *console)
{
    int error = 0;

    if (console->original_stdout) {
        if (fclose(stdout))
            error = errno;
        stdout = console->original_stdout;
        console->original_stdout = NULL;
    }
    if (console->original_stderr) {
        if (fclose(stderr) && !error)
            error = errno;
        stderr = console->original_stderr;
        console->original_stderr = NULL;
    }
    return -error;
}
