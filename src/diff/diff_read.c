// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "diff/diff_internal.h"
#include "diff/json.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct sample {
    char key[CW_DIFF_KEY], title[CW_DIFF_KEY];
    struct { char label[CW_DIFF_LABEL]; uint64_t ns; int parent; } stages[CW_DIFF_STAGES];
    size_t count;
    uint64_t total;
    const char *error;
    struct cw_json *json;
};
static int bad(struct sample *s, const char *error) { s->error = error; return -1; }
static const char *string_field(struct sample *s, int obj, const char *name, const char *fallback)
{
    int id = cw_json_get(s->json, obj, name);
    if (id < 0 && fallback) return fallback;
    if (id < 0 || s->json->nodes[id].type != 's' || s->json->nodes[id].length > 512) {
        s->error = name;
        return "";
    }
    return s->json->nodes[id].text;
}
static uint64_t number(struct sample *s, int obj, const char *name, bool optional)
{
    uint64_t x = 0;
    int id = cw_json_get(s->json, obj, name);
    if (id < 0 && optional) return 0;
    if (cw_json_u64(s->json, id, &x)) s->error = name;
    return x;
}
static bool boolean(struct sample *s, int obj, const char *name, bool optional)
{
    int id = cw_json_get(s->json, obj, name);
    if (id < 0 && optional) return false;
    if (id < 0 || (s->json->nodes[id].type != 't' && s->json->nodes[id].type != 'f')) {
        s->error = name;
        return false;
    }
    return s->json->nodes[id].type == 't';
}
static int64_t signed_number(struct sample *s, int obj, const char *name)
{
    int64_t x = 0;
    if (cw_json_i64(s->json, cw_json_get(s->json, obj, name), &x)) s->error = name;
    return x;
}
static void append(struct sample *s, char *out, size_t cap, const char *fmt, ...)
{
    size_t used = strlen(out);
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(out + used, cap - used, fmt, args);
    va_end(args);
    if (n < 0 || (size_t)n >= cap - used) s->error = "label/signature too long";
}
static void key(struct sample *s, const char *text)
{ append(s, s->key, sizeof(s->key), "%zu:%s;", strlen(text), text); }
static int stage(struct sample *s, uint64_t ns, int parent, const char *fmt, ...)
{
    if (s->count == CW_DIFF_STAGES) return bad(s, "too many stages");
    int index = (int)s->count++;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(s->stages[index].label, CW_DIFF_LABEL, fmt, args);
    va_end(args);
    if (n < 0 || n >= CW_DIFF_LABEL) return bad(s, "stage label too long");
    s->stages[index].ns = ns;
    s->stages[index].parent = parent;
    if (parent < 0) {
        if (UINT64_MAX - s->total < ns) return bad(s, "phase total overflow");
        s->total += ns;
    }
    return index;
}
/* Positive results are byte counts, not independent operation identities.
 * Negative errors and multishot MORE/final boundaries remain separate. */
static void result_key(struct sample *s, int obj, bool epoll)
{
    int64_t result = signed_number(s, obj, "result");
    char text[80];
    if (result < 0) snprintf(text, sizeof(text), "result=%" PRId64, result);
    else snprintf(text, sizeof(text), "%s", epoll ? (result ? "ready" : "timeout") : "success");
    key(s, text);
    append(s, s->title, sizeof(s->title), " [%s]", text);
    if (!epoll) {
        uint64_t flags = number(s, obj, "cqe_flags", false);
        key(s, flags & 2 ? "multishot-more" : "final");
        if (flags & 2) append(s, s->title, sizeof(s->title), " [MORE]");
    }
}
/* Return 0 for usable detail, 1 ignored, 2 open, 3 truncated, 4 unmatched. */
static int normalize(struct sample *s)
{
    const char *type = string_field(s, 0, "type", NULL);
    key(s, type);
    if (!strcmp(type, "chain")) {
        const char *kind = string_field(s, 0, "kind", "async");
        const char *status = string_field(s, 0, "status", "complete");
        if (!strcmp(status, "open_at_stop") || number(s, 0, "state", true)) return 2;
        if (strcmp(status, "complete")) return bad(s, "unknown chain status");
        if (number(s, 0, "truncated", true)) return 3;
        /* Native runtime exports use event-specific records. Accepting a second
         * representation of those records would silently double-count. */
        if (strcmp(kind, "async")) return 1;
        key(s, kind);
        append(s, s->title, sizeof(s->title), "async");
        int hops = cw_json_get(s->json, 0, "hops");
        if (hops < 0 || s->json->nodes[hops].type != '[' ||
            s->json->nodes[hops].count < 1 || s->json->nodes[hops].count > 8)
            return bad(s, "hops must contain 1..8 entries");
        int ordinal = 0;
        for (int h = s->json->nodes[hops].child; h >= 0; h = s->json->nodes[h].next, ordinal++) {
            if (s->json->nodes[h].type != '{') return bad(s, "hop must be an object");
            const char *source = string_field(s, h, "source", NULL);
            const char *target = string_field(s, h, "target", NULL);
            bool exit = boolean(s, h, "source_exit", true);
            uint64_t index = number(s, h, "index", false);
            uint64_t kind_id = number(s, h, "handoff_kind", true);
            uint64_t work_kind = number(s, h, "work_kind", true);
            char identity[100];
            snprintf(identity, sizeof(identity), "%" PRIu64 "/%d/%" PRIu64 "/%" PRIu64,
                     index, exit, kind_id, work_kind);
            key(s, identity); key(s, source); key(s, target);
            append(s, s->title, sizeof(s->title), " | %s(%s) -> %s", source, exit ? "exit" : "entry", target);
            uint64_t queue = number(s, h, "queue_ns", false);
            int parent = stage(s, queue, -1, "H%d %s(%s) -> %s: queue/handoff", ordinal,
                               source, exit ? "exit" : "entry", target);
            if (kind_id == 1 && (number(s, h, "handoff_flags", true) & 7) == 7) {
                static const char *fields[] = {"publish_ns", "notify_ns", "loop_ns", "poll_ns", "dispatch_ns"};
                static const char *labels[] = {"completion publish", "uv_async_send", "event-loop active/backlog",
                                               "epoll wait/wakeup", "ready-to-callback dispatch"};
                uint64_t parts[5], remaining = queue;
                bool valid = true;
                for (int k = 0; k < 5; k++) {
                    parts[k] = number(s, h, fields[k], false);
                    if (parts[k] > remaining) valid = false;
                    else remaining -= parts[k];
                }
                /* Zero-filled/unobserved breakdown is NOT a measurement of zero.
                 * Only a fully observed, partitioned handoff enters the stats. */
                if (valid && !remaining)
                    for (int k = 0; k < 5; k++)
                        stage(s, parts[k], parent, "H%d %s", ordinal, labels[k]);
            }
            stage(s, number(s, h, "work_ns", false), -1, "H%d %s: execution", ordinal, target);
        }
    } else if (!strcmp(type, "epoll_callback")) {
        const char *runtime = string_field(s, 0, "runtime", "epoll-family (unspecified)");
        const char *callback = string_field(s, 0, "callback", NULL);
        key(s, runtime); key(s, callback);
        append(s, s->title, sizeof(s->title), "%s: %s (ready -> return)", runtime, callback);
        stage(s, number(s, 0, "ready_to_callback_ns", false), -1, "ready -> %s: dispatch", callback);
        stage(s, number(s, 0, "duration_ns", false), -1, "%s: execution", callback);
    } else if (!strcmp(type, "io_uring") || !strcmp(type, "io_uring_callback")) {
        uint64_t opcode = number(s, 0, "opcode", false);
        if (opcode > 255) return bad(s, "invalid opcode");
        char id[40];
        snprintf(id, sizeof(id), "opcode=%" PRIu64, opcode);
        key(s, id);
        append(s, s->title, sizeof(s->title), "%s %s", type, id);
        result_key(s, 0, false);
        if (!strcmp(type, "io_uring")) {
            uint64_t duration = number(s, 0, "duration_ns", false);
            uint64_t defer = number(s, 0, "defer_delay_ns", false);
            uint64_t wq = number(s, 0, "io_wq_queue_ns", false);
            if (defer > duration || wq > duration - defer) return bad(s, "I/O queue exceeds request duration");
            stage(s, defer, -1, "SQE -> CQE: observed defer delay");
            stage(s, wq, -1, "SQE -> CQE: observed io-wq queue");
            stage(s, duration - defer - wq, -1, "SQE -> CQE: remaining in-flight (not CPU time)");
        } else {
            const char *callback = string_field(s, 0, "callback", NULL);
            key(s, callback);
            append(s, s->title, sizeof(s->title), " -> %s entry", callback);
            stage(s, number(s, 0, "request_duration_ns", false), -1, "SQE -> CQE: request");
            stage(s, number(s, 0, "callback_delay_ns", false), -1, "CQE -> %s entry: dispatch", callback);
        }
    } else if (!strcmp(type, "epoll_wait")) {
        const char *syscall = string_field(s, 0, "syscall", NULL);
        int64_t timeout = signed_number(s, 0, "timeout_ms");
        char id[64];
        snprintf(id, sizeof(id), "timeout=%" PRId64 "ms", timeout);
        key(s, syscall); key(s, id);
        append(s, s->title, sizeof(s->title), "%s %s", syscall, id);
        result_key(s, 0, true);
        stage(s, number(s, 0, "wait_ns", false), -1, "%s: wait (may be intentional idle time)", syscall);
    } else if (!strcmp(type, "epoll_dispatch")) {
        if (!boolean(s, 0, "consumed", false)) return 4;
        const char *evidence = string_field(s, 0, "evidence", NULL);
        if (strcmp(evidence, "ready-to-I/O")) return 1;
        const char *operation = string_field(s, 0, "first_operation", NULL);
        key(s, evidence); key(s, operation);
        append(s, s->title, sizeof(s->title), "epoll ready -> %s (FD/I/O evidence, not callback)", operation);
        stage(s, number(s, 0, "dispatch_ns", false), -1, "ready -> first %s: dispatch", operation);
    } else {
        return 1;
    }
    return s->error ? -1 : 0;
}
static void accumulate(struct cw_diff_stats *s, uint64_t ns)
{ s->count++; s->sum += ns; if (ns > s->maximum) s->maximum = ns; }
static int retain(struct cw_diff *diff, int side, struct sample *s)
{
    if (diff->input[side].accepted >= CW_DIFF_SAMPLES) return bad(s, "200000 sample limit exceeded; use shorter captures");
    size_t i;
    for (i = 0; i < diff->count; i++) if (!strcmp(diff->groups[i]->key, s->key)) break;
    if (i == diff->count) {
        if (diff->count == CW_DIFF_GROUPS) return bad(s, "256 group limit exceeded");
        struct cw_diff_group *group = calloc(1, sizeof(*group));
        if (!group) return bad(s, "out of memory");
        strcpy(group->key, s->key); strcpy(group->title, s->title);
        diff->groups[diff->count++] = group;
    }
    struct cw_diff_group *g = diff->groups[i];
    size_t count = g->total[side].count;
    if (count == g->capacity[side]) {
        size_t cap = g->capacity[side] ? g->capacity[side] * 2 : 32;
        uint64_t *memory = realloc(g->samples[side], cap * sizeof(*memory));
        if (!memory) return bad(s, "out of memory");
        g->samples[side] = memory; g->capacity[side] = cap;
    }
    g->samples[side][count] = s->total;
    accumulate(&g->total[side], s->total);
    int mapped[CW_DIFF_STAGES];
    for (i = 0; i < s->count; i++) {
        size_t k;
        for (k = 0; k < g->stage_count; k++)
            if (!strcmp(g->stages[k].label, s->stages[i].label)) break;
        if (k == g->stage_count) {
            if (k == CW_DIFF_STAGES) return bad(s, "too many stage definitions");
            strcpy(g->stages[k].label, s->stages[i].label);
            g->stages[k].parent = s->stages[i].parent < 0 ? -1 : mapped[s->stages[i].parent];
            g->stage_count++;
        }
        mapped[i] = (int)k;
        accumulate(&g->stages[k].stats[side], s->stages[i].ns);
    }
    diff->input[side].accepted++;
    return 0;
}
int cw_diff_read(struct cw_diff *diff, int side, const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    FILE *file = fd >= 0 ? fdopen(fd, "rb") : NULL;
    struct stat info;
    char *line = NULL;
    size_t capacity = 0, length = 0;
    int status = -1, c;
    if (!file) {
        fprintf(stderr, "%s: %s\n", path, strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    if (fstat(fileno(file), &info) || !S_ISREG(info.st_mode)) {
        fprintf(stderr, "%s: diff requires a regular JSONL file\n", path);
        goto done;
    }
    for (;;) {
        if (cw_capture_drain_signals(diff->control) || !cw_capture_running(diff->control)) goto done;
        length = 0;
        while ((c = fgetc(file)) != EOF && c != '\n') {
            if (length >= 16 * 1024 * 1024) {
                fprintf(stderr, "%s:%zu: line exceeds 16 MiB\n", path, diff->input[side].lines + 1);
                goto done;
            }
            if (length + 1 >= capacity) {
                size_t cap = capacity ? capacity * 2 : 8192;
                char *memory = realloc(line, cap);
                if (!memory) goto done;
                line = memory; capacity = cap;
            }
            line[length++] = (char)c;
        }
        if (ferror(file)) { fprintf(stderr, "%s: read failed\n", path); goto done; }
        if (!length && c == EOF) break;
        diff->input[side].lines++;
        bool blank = true;
        for (size_t i = 0; i < length; i++) if (!strchr(" \t\r", line[i]) || !line[i]) blank = false;
        if (blank) continue;
        line[length] = 0;
        struct cw_json json;
        if (cw_json_parse(&json, line, length)) {
            fprintf(stderr, "%s:%zu: %s\n", path, diff->input[side].lines, json.error);
            cw_json_free(&json); goto done;
        }
        struct sample s = {.json = &json};
        int result = json.nodes[0].type != '{' ? bad(&s, "record must be an object") : normalize(&s);
        if (s.error) result = -1;
        if (!result) result = retain(diff, side, &s);
        if (result < 0) fprintf(stderr, "%s:%zu: invalid record: %s\n", path, diff->input[side].lines, s.error);
        cw_json_free(&json);
        if (result < 0) goto done;
        if (result == 1) diff->input[side].ignored++;
        if (result == 2) diff->input[side].open++;
        if (result == 3) diff->input[side].truncated++;
        if (result == 4) diff->input[side].unmatched++;
    }
    status = 0;
done:
    free(line); fclose(file);
    return status;
}
void cw_diff_free(struct cw_diff *diff)
{
    for (size_t i = 0; i < diff->count; i++) {
        free(diff->groups[i]->samples[0]); free(diff->groups[i]->samples[1]); free(diff->groups[i]);
    }
}
