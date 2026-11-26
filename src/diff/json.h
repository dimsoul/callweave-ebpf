// SPDX-License-Identifier: MIT
#ifndef CW_DIFF_JSON_H
#define CW_DIFF_JSON_H
#include <stddef.h>
#include <stdint.h>

struct cw_json_node {
    char type; /* object, array, string, number, true, false, null */
    char *text;
    size_t length;
    int child, next, count;
};
struct cw_json {
    struct cw_json_node *nodes;
    size_t count, capacity;
    char *cursor, *end;
    const char *error;
};
/* Parses one JSON value, decoding strings in place. Input outlives nodes. */
int cw_json_parse(struct cw_json *json, char *text, size_t length);
int cw_json_get(const struct cw_json *json, int object, const char *key);
int cw_json_u64(const struct cw_json *json, int node, uint64_t *value);
int cw_json_i64(const struct cw_json *json, int node, int64_t *value);
void cw_json_free(struct cw_json *json);
#endif
