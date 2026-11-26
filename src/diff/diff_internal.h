// SPDX-License-Identifier: MIT
#ifndef CW_DIFF_INTERNAL_H
#define CW_DIFF_INTERNAL_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "core/capture_control.h"

#define CW_DIFF_GROUPS 256
#define CW_DIFF_STAGES 64
#define CW_DIFF_SAMPLES 200000
#define CW_DIFF_LABEL 1024
#define CW_DIFF_KEY 16384
struct cw_diff_stats {
    size_t count;
    long double sum;
    uint64_t maximum;
};
struct cw_diff_stage {
    char label[CW_DIFF_LABEL];
    int parent; /* -1 additive stage; otherwise a non-additive breakdown */
    struct cw_diff_stats stats[2];
};
struct cw_diff_group {
    char key[CW_DIFF_KEY], title[CW_DIFF_KEY];
    struct cw_diff_stats total[2];
    uint64_t *samples[2];
    size_t capacity[2];
    struct cw_diff_stage stages[CW_DIFF_STAGES];
    size_t stage_count;
};
struct cw_diff_input {
    size_t lines, accepted, open, truncated, ignored, unmatched;
};
struct cw_diff {
    struct cw_diff_group *groups[CW_DIFF_GROUPS];
    size_t count;
    struct cw_diff_input input[2];
    struct cw_capture_control *control;
};
int cw_diff_read(struct cw_diff *diff, int side, const char *path);
void cw_diff_free(struct cw_diff *diff);
static inline long double cw_diff_mean(struct cw_diff_stats s)
{ return s.count ? s.sum / s.count : 0; }
#endif
