// SPDX-License-Identifier: MIT
#include "diff/json.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static int fail(struct cw_json *j, const char *message)
{
    j->error = message;
    return -1;
}
static void space(struct cw_json *j)
{
    while (j->cursor < j->end && strchr(" \t\r\n", *j->cursor) && *j->cursor)
        j->cursor++;
}
static int node(struct cw_json *j, char type)
{
    if (j->count == j->capacity) {
        size_t cap = j->capacity ? j->capacity * 2 : 128;
        if (cap > 1048576)
            return fail(j, "JSON token limit exceeded");
        void *memory = realloc(j->nodes, cap * sizeof(*j->nodes));
        if (!memory)
            return fail(j, "out of memory");
        j->nodes = memory;
        j->capacity = cap;
    }
    int id = (int)j->count++;
    j->nodes[id] = (struct cw_json_node){.type = type, .child = -1, .next = -1};
    return id;
}
static int hex4(struct cw_json *j)
{
    int value = 0;
    for (int i = 0; i < 4; i++) {
        if (j->cursor == j->end)
            return -1;
        unsigned c = (unsigned char)*j->cursor++;
        int digit = c >= '0' && c <= '9' ? (int)c - '0' :
                    c >= 'a' && c <= 'f' ? (int)c - 'a' + 10 :
                    c >= 'A' && c <= 'F' ? (int)c - 'A' + 10 : -1;
        if (digit < 0)
            return -1;
        value = value * 16 + digit;
    }
    return value;
}
static char *utf8(char *out, unsigned cp)
{
    if (cp < 128) {
        *out++ = (char)cp;
    } else if (cp < 2048) {
        *out++ = (char)(0xc0 | (cp >> 6));
        *out++ = (char)(0x80 | (cp & 63));
    } else if (cp < 65536) {
        *out++ = (char)(0xe0 | (cp >> 12));
        *out++ = (char)(0x80 | ((cp >> 6) & 63));
        *out++ = (char)(0x80 | (cp & 63));
    } else {
        *out++ = (char)(0xf0 | (cp >> 18));
        *out++ = (char)(0x80 | ((cp >> 12) & 63));
        *out++ = (char)(0x80 | ((cp >> 6) & 63));
        *out++ = (char)(0x80 | (cp & 63));
    }
    return out;
}
static int string(struct cw_json *j)
{
    int id = node(j, 's');
    if (id < 0)
        return -1;
    char *start = ++j->cursor, *out = start;
    while (j->cursor < j->end) {
        unsigned c = (unsigned char)*j->cursor++;
        if (c == '"') {
            *out = 0;
            j->nodes[id].text = start;
            j->nodes[id].length = (size_t)(out - start);
            return id;
        }
        if (c < 32)
            return fail(j, "control byte in JSON string");
        if (c == '\\') {
            if (j->cursor == j->end)
                break;
            c = (unsigned char)*j->cursor++;
            static const char escapes[] = "\"\\/bfnrt";
            const char *esc = strchr(escapes, (int)c);
            if (c && esc) {
                *out++ = "\"\\/\b\f\n\r\t"[esc - escapes];
            } else if (c == 'u') {
                int cp = hex4(j);
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (j->end - j->cursor < 6 || j->cursor[0] != '\\' || j->cursor[1] != 'u')
                        return fail(j, "unpaired Unicode surrogate");
                    j->cursor += 2;
                    int low = hex4(j);
                    if (low < 0xdc00 || low > 0xdfff)
                        return fail(j, "unpaired Unicode surrogate");
                    cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00;
                }
                if (cp <= 0 || (cp >= 0xdc00 && cp <= 0xdfff))
                    return fail(j, "invalid Unicode escape or embedded NUL");
                out = utf8(out, (unsigned)cp);
            } else {
                return fail(j, "invalid string escape");
            }
        } else if (c < 128) {
            *out++ = (char)c;
        } else {
            unsigned cp = c & (c < 0xe0 ? 31 : c < 0xf0 ? 15 : 7);
            int extra = c >= 0xc2 && c <= 0xdf ? 1 :
                        c >= 0xe0 && c <= 0xef ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : -1;
            if (extra < 0 || j->end - j->cursor < extra)
                return fail(j, "invalid UTF-8");
            for (int k = 0; k < extra; k++) {
                unsigned byte = (unsigned char)*j->cursor++;
                if ((byte & 0xc0) != 0x80)
                    return fail(j, "invalid UTF-8 continuation");
                cp = (cp << 6) | (byte & 63);
            }
            if ((extra == 1 && cp < 128) || (extra == 2 && cp < 2048) ||
                (extra == 3 && cp < 65536) || cp > 0x10ffff ||
                (cp >= 0xd800 && cp <= 0xdfff))
                return fail(j, "invalid UTF-8 code point");
            out = utf8(out, cp);
        }
    }
    return fail(j, "unterminated string");
}
static bool digit(char c) { return c >= '0' && c <= '9'; }
static int value(struct cw_json *j, int depth)
{
    space(j);
    if (depth > 64 || j->cursor == j->end)
        return fail(j, "missing value or excessive nesting");
    char type = *j->cursor;
    if (type == '"')
        return string(j);
    int id = node(j, type);
    if (id < 0)
        return -1;
    if (type == '{' || type == '[') {
        j->cursor++;
        space(j);
        char close = type == '{' ? '}' : ']';
        int last = -1;
        if (j->cursor < j->end && *j->cursor == close) {
            j->cursor++;
            return id;
        }
        for (;;) {
            if (type == '{' && j->nodes[id].count >= 256)
                return fail(j, "object member limit exceeded");
            space(j);
            if (type == '{') {
                if (j->cursor == j->end || *j->cursor != '"')
                    return fail(j, "object key must be a string");
                int key = string(j);
                if (key < 0)
                    return -1;
                for (int old = j->nodes[id].child; old >= 0;
                     old = j->nodes[j->nodes[old].next].next)
                    if (!strcmp(j->nodes[old].text, j->nodes[key].text))
                        return fail(j, "duplicate object key");
                if (last < 0) j->nodes[id].child = key;
                else j->nodes[last].next = key;
                last = key;
                space(j);
                if (j->cursor == j->end || *j->cursor++ != ':')
                    return fail(j, "missing object colon");
            }
            int child = value(j, depth + 1);
            if (child < 0)
                return -1;
            if (last < 0) j->nodes[id].child = child;
            else j->nodes[last].next = child;
            last = child;
            j->nodes[id].count++;
            space(j);
            if (j->cursor == j->end)
                return fail(j, "unterminated container");
            char separator = *j->cursor++;
            if (separator == close)
                return id;
            if (separator != ',')
                return fail(j, "missing separator");
        }
    }
    j->nodes[id].text = j->cursor;
    if (type == '-' || digit(type)) {
        j->nodes[id].type = 'n';
        if (type == '-') j->cursor++;
        if (j->cursor == j->end || !digit(*j->cursor))
            return fail(j, "invalid number");
        if (*j->cursor == '0') j->cursor++;
        else while (j->cursor < j->end && digit(*j->cursor)) j->cursor++;
        if (j->cursor < j->end && *j->cursor == '.') {
            j->cursor++;
            if (j->cursor == j->end || !digit(*j->cursor)) return fail(j, "invalid fraction");
            while (j->cursor < j->end && digit(*j->cursor)) j->cursor++;
        }
        if (j->cursor < j->end && (*j->cursor == 'e' || *j->cursor == 'E')) {
            j->cursor++;
            if (j->cursor < j->end && (*j->cursor == '+' || *j->cursor == '-')) j->cursor++;
            if (j->cursor == j->end || !digit(*j->cursor)) return fail(j, "invalid exponent");
            while (j->cursor < j->end && digit(*j->cursor)) j->cursor++;
        }
    } else {
        const char *literal = type == 't' ? "true" : type == 'f' ? "false" : type == 'n' ? "null" : "";
        size_t length = strlen(literal);
        if (!length || (size_t)(j->end - j->cursor) < length || memcmp(j->cursor, literal, length))
            return fail(j, "invalid value");
        j->nodes[id].type = type == 'n' ? '0' : type;
        j->cursor += length;
    }
    j->nodes[id].length = (size_t)(j->cursor - j->nodes[id].text);
    return id;
}
int cw_json_parse(struct cw_json *j, char *text, size_t length)
{
    *j = (struct cw_json){.cursor = text, .end = text + length};
    if (value(j, 0) < 0) return -1;
    space(j);
    return j->cursor == j->end ? 0 : fail(j, "trailing JSON data");
}
int cw_json_get(const struct cw_json *j, int object, const char *key)
{
    if (object < 0 || j->nodes[object].type != '{') return -1;
    for (int i = j->nodes[object].child; i >= 0;
         i = j->nodes[j->nodes[i].next].next)
        if (!strcmp(j->nodes[i].text, key)) return j->nodes[i].next;
    return -1;
}
int cw_json_u64(const struct cw_json *j, int id, uint64_t *out)
{
    if (id < 0 || j->nodes[id].type != 'n') return -1;
    const struct cw_json_node *n = &j->nodes[id];
    uint64_t result = 0;
    for (size_t k = 0; k < n->length; k++) {
        unsigned c = (unsigned char)n->text[k];
        if (!digit((char)c) || result > (UINT64_MAX - (c - '0')) / 10) return -1;
        result = result * 10 + c - '0';
    }
    *out = result;
    return 0;
}
int cw_json_i64(const struct cw_json *j, int id, int64_t *out)
{
    if (id < 0 || j->nodes[id].type != 'n') return -1;
    struct cw_json_node n = j->nodes[id];
    bool negative = n.text[0] == '-';
    if (negative) { n.text++; n.length--; }
    struct cw_json one = {.nodes = &n};
    uint64_t x;
    if (cw_json_u64(&one, 0, &x) || x > (uint64_t)INT64_MAX + negative) return -1;
    *out = negative ? -(int64_t)(x - (x != 0)) - (x != 0) : (int64_t)x;
    return 0;
}
void cw_json_free(struct cw_json *j) { free(j->nodes); j->nodes = NULL; }
