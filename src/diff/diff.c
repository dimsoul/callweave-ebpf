// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "diff/diff.h"
#include "diff/diff_internal.h"
#include "core/output_stream.h"
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char caution[] =
    "Observed differences, not proof of causation. Use the same workload, capture duration, "
    "filters and probe coverage. Exported details may be filtered, sampled or dropped; "
    "summary counters are not substituted for missing samples. Groups are independent "
    "observations: do not sum across request, callback, wait and I/O groups.";
static int cmp_ns(const void *a, const void *b)
{ uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return (x > y) - (x < y); }
static long double delta(const struct cw_diff_group *g)
{ return cw_diff_mean(g->total[1]) - cw_diff_mean(g->total[0]); }
static bool matched(const struct cw_diff_group *g)
{ return g->total[0].count && g->total[1].count; }
static int cmp_group(const void *a, const void *b)
{
    const struct cw_diff_group *x = *(const struct cw_diff_group *const *)a;
    const struct cw_diff_group *y = *(const struct cw_diff_group *const *)b;
    if (matched(x) != matched(y)) return matched(x) ? -1 : 1;
    if (matched(x) && delta(x) != delta(y)) return delta(x) > delta(y) ? -1 : 1;
    return strcmp(x->key, y->key);
}
static const char *state(const struct cw_diff_group *g)
{ return matched(g) ? "matched" : g->total[1].count ? "candidate only" : "baseline only"; }
static uint64_t percentile(const struct cw_diff_group *g, int side, size_t percent)
{
    size_t count = g->total[side].count;
    return count ? g->samples[side][(count * percent + 99) / 100 - 1] : 0;
}
static bool complete_stage(const struct cw_diff_group *g, size_t index)
{
    return matched(g) && g->stages[index].stats[0].count == g->total[0].count &&
           g->stages[index].stats[1].count == g->total[1].count;
}
static long double stage_delta(const struct cw_diff_stage *s)
{ return cw_diff_mean(s->stats[1]) - cw_diff_mean(s->stats[0]); }
static int largest_stage(const struct cw_diff_group *g)
{
    int best = -1;
    if (!matched(g) || delta(g) <= 0) return -1;
    for (size_t i = 0; i < g->stage_count; i++)
        if (g->stages[i].parent < 0 && complete_stage(g, i) && stage_delta(&g->stages[i]) > 0 &&
            (best < 0 || stage_delta(&g->stages[i]) > stage_delta(&g->stages[best]))) best = (int)i;
    return best;
}
static int largest_detail(const struct cw_diff_group *g, int parent)
{
    int best = -1;
    if (parent < 0) return -1;
    for (size_t i = 0; i < g->stage_count; i++)
        if (g->stages[i].parent == parent && complete_stage(g, i) && stage_delta(&g->stages[i]) > 0 &&
            (best < 0 || stage_delta(&g->stages[i]) > stage_delta(&g->stages[best]))) best = (int)i;
    return best;
}
static void terminal_name(FILE *out, const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; p++)
        fputc(*p < 32 || *p == 127 ? '?' : *p, out);
}
static void html(FILE *out, const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '&') fputs("&amp;", out);
        else if (*p == '<') fputs("&lt;", out);
        else if (*p == '>') fputs("&gt;", out);
        else if (*p == '"') fputs("&quot;", out);
        else if (*p == '\'') fputs("&#39;", out);
        else fputc(*p < 32 && *p != '\n' && *p != '\t' ? '?' : *p, out);
    }
}
static void quoted(FILE *out, const char *text)
{
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
        else if (*p < 32 || *p == '<' || *p == '>' || *p == '&') fprintf(out, "\\u%04x", *p);
        else fputc(*p, out);
    }
    fputc('"', out);
}
static void stats_json(FILE *out, const struct cw_diff_stats *s)
{
    fprintf(out, "{\"count\":%zu,\"mean_ns\":", s->count);
    if (s->count) fprintf(out, "%.6Lf,\"max_ns\":%" PRIu64 "}", cw_diff_mean(*s), s->maximum);
    else fputs("null,\"max_ns\":null}", out);
}
static void write_json(FILE *out, const struct cw_diff *diff, const char *paths[2])
{
    fputs("{\"type\":\"causal_diff\",\"version\":1,\"caution\":", out); quoted(out, caution);
    fputs(",\"inputs\":[", out);
    for (int side = 0; side < 2; side++) {
        const struct cw_diff_input *in = &diff->input[side];
        fprintf(out, "%s{\"path\":", side ? "," : ""); quoted(out, paths[side]);
        fprintf(out, ",\"accepted\":%zu,\"open_excluded\":%zu,\"truncated_excluded\":%zu,"
                "\"unmatched_excluded\":%zu,\"ignored\":%zu}", in->accepted, in->open, in->truncated, in->unmatched, in->ignored);
    }
    fputs("],\"groups\":[", out);
    for (size_t i = 0; i < diff->count && !ferror(out); i++) {
        const struct cw_diff_group *g = diff->groups[i];
        int primary = largest_stage(g), detail = largest_detail(g, primary);
        fprintf(out, "%s{\"title\":", i ? "," : ""); quoted(out, g->title);
        fputs(",\"status\":", out); quoted(out, state(g));
        fputs(",\"baseline\":", out); stats_json(out, &g->total[0]);
        fputs(",\"candidate\":", out); stats_json(out, &g->total[1]);
        fputs(",\"delta_ns\":", out);
        if (matched(g)) fprintf(out, "%.6Lf", delta(g)); else fputs("null", out);
        fputs(",\"p95_ns\":[", out);
        for (int side = 0; side < 2; side++) {
            if (side) fputc(',', out);
            if (g->total[side].count >= 20) fprintf(out, "%" PRIu64, percentile(g, side, 95));
            else fputs("null", out);
        }
        fprintf(out, "],\"largest_stage\":%d,\"largest_detail\":%d,\"stages\":[", primary, detail);
        for (size_t k = 0; k < g->stage_count; k++) {
            const struct cw_diff_stage *s = &g->stages[k];
            fprintf(out, "%s{\"label\":", k ? "," : ""); quoted(out, s->label);
            fprintf(out, ",\"parent\":%d,\"baseline\":", s->parent); stats_json(out, &s->stats[0]);
            fputs(",\"candidate\":", out); stats_json(out, &s->stats[1]);
            fputs(",\"delta_ns\":", out);
            if (s->stats[0].count && s->stats[1].count) fprintf(out, "%.6Lf", stage_delta(s));
            else fputs("null", out);
            fprintf(out, ",\"complete_coverage\":%s}", complete_stage(g, k) ? "true" : "false");
        }
        fputs("]}", out);
    }
    fputs("]}\n", out);
}
static void text_report(FILE *out, const struct cw_diff *diff, const char *paths[2])
{
    fputs("Causal diff (candidate - baseline; all times in ms)\n", out);
    for (int side = 0; side < 2; side++) {
        const struct cw_diff_input *in = &diff->input[side];
        fprintf(out, "  %s: ", side ? "Candidate" : "Baseline "); terminal_name(out, paths[side]);
        fprintf(out, "\n    accepted=%zu open=%zu truncated=%zu unmatched=%zu ignored=%zu\n",
                in->accepted, in->open, in->truncated, in->unmatched, in->ignored);
    }
    fprintf(out, "\n%s\n", caution);
    fputs("Async totals are sums of observed hop phases, not independently measured end-to-end spans.\n"
          "P95 is nearest-rank, available with >=20 samples per group. Small samples are descriptive only.\n", out);
    for (size_t i = 0; i < diff->count && !ferror(out); i++) {
        const struct cw_diff_group *g = diff->groups[i];
        fprintf(out, "\n[%zu] %s: ", i + 1, state(g)); terminal_name(out, g->title); fputc('\n', out);
        fprintf(out, "    samples: %zu -> %zu", g->total[0].count, g->total[1].count);
        if (matched(g)) fprintf(out, "  mean: %.6Lf -> %.6Lf  delta: %+.6Lf\n",
            cw_diff_mean(g->total[0]) / 1e6L, cw_diff_mean(g->total[1]) / 1e6L, delta(g) / 1e6L);
        else fputs("  (no comparable baseline/candidate; not a zero-latency run)\n", out);
        for (int side = 0; side < 2; side++) {
            fprintf(out, "    %s P95: ", side ? "candidate" : "baseline");
            if (g->total[side].count >= 20) fprintf(out, "%.6Lf ms\n", (long double)percentile(g, side, 95) / 1e6L);
            else fputs("n/a (<20 samples)\n", out);
        }
        int primary = largest_stage(g), detail = largest_detail(g, primary);
        if (primary >= 0) {
            fputs("    Largest observed stage increase: ", out); terminal_name(out, g->stages[primary].label);
            fprintf(out, " (%+.6Lf ms)\n", stage_delta(&g->stages[primary]) / 1e6L);
            if (detail >= 0) {
                fputs("    Within that stage: ", out); terminal_name(out, g->stages[detail].label);
                fprintf(out, " (%+.6Lf ms)\n", stage_delta(&g->stages[detail]) / 1e6L);
            }
        }
        fputs("    BASE MEAN    CAND MEAN        DELTA   STAGE (subset rows are not additive)\n", out);
        for (size_t k = 0; k < g->stage_count; k++) {
            const struct cw_diff_stage *s = &g->stages[k];
            for (int side = 0; side < 2; side++) {
                if (s->stats[side].count) fprintf(out, " %12.6Lf", cw_diff_mean(s->stats[side]) / 1e6L);
                else fputs("          n/a", out);
            }
            if (s->stats[0].count && s->stats[1].count) fprintf(out, " %+12.6Lf   ", stage_delta(s) / 1e6L);
            else fputs("          n/a   ", out);
            if (s->parent >= 0) fputs("  [subset] ", out);
            terminal_name(out, s->label);
            if (!complete_stage(g, k)) fprintf(out, " [coverage %zu/%zu -> %zu/%zu]", s->stats[0].count,
                    g->total[0].count, s->stats[1].count, g->total[1].count);
            fputc('\n', out);
        }
    }
}
static void html_report(FILE *out, const struct cw_diff *diff, const char *paths[2])
{
    fputs("<!doctype html><html lang=\"en\"><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Callweave causal diff</title><style>"
        ":root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#0b1020;color:#e8edf7;"
        "font:15px/1.6 system-ui,sans-serif}main{max-width:1300px;margin:48px auto;padding:0 24px}"
        "h1{font-size:36px;letter-spacing:-1px}h2{font-size:19px;overflow-wrap:anywhere}.eyebrow{color:#38bdf8;"
        "letter-spacing:2px;font-size:12px}.muted{color:#9aa8c2}section,.notice{border:1px solid #293650;"
        "background:#121a2d;border-radius:16px;padding:24px;margin:20px 0}.notice{border-left:3px solid #38bdf8}"
        ".cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(240px,1fr));gap:16px}.card{background:#0c1427;"
        "padding:16px;border-radius:10px;overflow-wrap:anywhere}.card b{display:block;font-size:24px}"
        ".pill{font-size:12px;color:#93c5fd}.up{color:#fb7185}.down{color:#34d399}"
        "table{width:100%;border-collapse:collapse;table-layout:fixed}th,td{padding:13px 10px;border-bottom:1px solid #293650;"
        "text-align:right;vertical-align:top;overflow-wrap:anywhere}th{color:#9aa8c2;font-size:12px}"
        "td:first-child,th:first-child{text-align:left;width:43%}.subset td:first-child{padding-left:28px;color:#acb9d5}"
        ".bar{height:5px;border-radius:4px;margin-top:6px;background:currentColor}.table{overflow-x:auto}"
        "table{min-width:680px}.callout{padding:12px 16px;border-left:3px solid #fb7185;background:#221a2c;"
        "overflow-wrap:anywhere}.small{font-size:12px}.coverage{display:block;color:#fbbf24;font-size:12px}"
        "summary{cursor:pointer}footer{color:#9aa8c2;margin:32px 0}a{color:#7dd3fc}"
        "</style><main><div class=\"eyebrow\">CALLWEAVE / OFFLINE COMPARISON</div><h1>What changed between runs?</h1>"
        "<p class=\"muted\">Candidate minus baseline. Comparable function paths and observation boundaries, not process IDs or pointer values.</p>"
        "<div class=\"cards\">", out);
    for (int side = 0; side < 2; side++) {
        const struct cw_diff_input *in = &diff->input[side];
        fprintf(out, "<div class=\"card\"><span class=\"muted\">%s</span><b>%zu samples</b>", side ? "CANDIDATE" : "BASELINE", in->accepted);
        html(out, paths[side]);
        fprintf(out, "<p class=\"small muted\">Excluded: %zu open, %zu truncated, %zu unmatched.<br>Ignored: %zu summary/unsupported records.</p></div>",
                in->open, in->truncated, in->unmatched, in->ignored);
    }
    fputs("</div><div class=\"notice\">", out); html(out, caution);
    fputs("<br><span class=\"small muted\">P95 uses exact nearest-rank samples and requires at least 20. "
          "Async totals sum observed hop phases, not an independently measured end-to-end span. "
          "Missing phases are unavailable, never zero. Subset rows must not be added again.</span></div>", out);
    for (size_t i = 0; i < diff->count && !ferror(out); i++) {
        const struct cw_diff_group *g = diff->groups[i];
        fprintf(out, "<section id=\"group-%zu\"><span class=\"pill\">%s</span><h2>", i + 1, state(g));
        html(out, g->title); fputs("</h2><div class=\"cards\">", out);
        for (int side = 0; side < 2; side++) {
            fprintf(out, "<div class=\"card\"><span class=\"muted\">%s mean</span><b>", side ? "Candidate" : "Baseline");
            if (g->total[side].count) fprintf(out, "%.6Lf ms", cw_diff_mean(g->total[side]) / 1e6L);
            else fputs("n/a", out);
            fprintf(out, "</b><span class=\"small muted\">n=%zu / P95 ", g->total[side].count);
            if (g->total[side].count >= 20) fprintf(out, "%.6Lf ms", (long double)percentile(g, side, 95) / 1e6L);
            else fputs("n/a (&lt;20 samples)", out);
            fputs("</span></div>", out);
        }
        fprintf(out, "<div class=\"card\"><span class=\"muted\">Mean change</span><b class=\"%s\">", delta(g) > 0 ? "up" : "down");
        if (matched(g)) fprintf(out, "%+.6Lf ms", delta(g) / 1e6L); else fputs("not comparable", out);
        fputs("</b><span class=\"small muted\">Different runs are not paired requests.</span></div></div>", out);
        int primary = largest_stage(g), detail = largest_detail(g, primary);
        if (primary >= 0) {
            fputs("<p class=\"callout\">Largest observed stage increase: <strong>", out); html(out, g->stages[primary].label);
            fprintf(out, "</strong> (%+.6Lf ms)", stage_delta(&g->stages[primary]) / 1e6L);
            if (detail >= 0) { fputs("<br>Within that stage: <strong>", out); html(out, g->stages[detail].label);
                fprintf(out, "</strong> (%+.6Lf ms)", stage_delta(&g->stages[detail]) / 1e6L); }
            fputs("</p>", out);
        }
        fputs("<details open><summary>Stage evidence <span class=\"muted\">(means in ms)</span></summary>"
              "<div class=\"table\"><table><thead><tr><th>Stage</th><th>Baseline</th><th>Candidate</th><th>Change</th></tr></thead><tbody>", out);
        long double scale = 1;
        for (size_t k = 0; k < g->stage_count; k++) {
            long double d = stage_delta(&g->stages[k]);
            if (d < 0) d = -d;
            if (complete_stage(g, k) && d > scale) scale = d;
        }
        for (size_t k = 0; k < g->stage_count; k++) {
            const struct cw_diff_stage *s = &g->stages[k];
            fprintf(out, "<tr%s><td>", s->parent >= 0 ? " class=\"subset\"" : "");
            if (s->parent >= 0) fputs("&#8627; ", out);
            html(out, s->label);
            if (s->parent >= 0) fputs(" <span class=\"small muted\">(subset)</span>", out);
            if (!complete_stage(g, k)) fprintf(out, "<span class=\"coverage\">Coverage %zu/%zu &#8594; %zu/%zu; incomplete/unpaired</span>",
                s->stats[0].count, g->total[0].count, s->stats[1].count, g->total[1].count);
            fputs("</td>", out);
            for (int side = 0; side < 2; side++) {
                fputs("<td>", out);
                if (s->stats[side].count) fprintf(out, "%.6Lf", cw_diff_mean(s->stats[side]) / 1e6L);
                else fputs("n/a", out);
                fputs("</td>", out);
            }
            long double d = stage_delta(s), magnitude = d < 0 ? -d : d;
            fprintf(out, "<td class=\"%s\">", d > 0 ? "up" : "down");
            if (s->stats[0].count && s->stats[1].count) fprintf(out, "%+.6Lf", d / 1e6L);
            else fputs("n/a", out);
            if (complete_stage(g, k)) fprintf(out, "<div class=\"bar\" style=\"width:%.2Lf%%\"></div>", 100 * magnitude / scale);
            fputs("</td></tr>", out);
        }
        fputs("</tbody></table></div></details></section>", out);
    }
    fputs("<footer>Generated locally by Callweave. No external scripts or network requests.</footer></main></html>\n", out);
}
static bool same_file(const char *a, const char *b)
{
    struct stat x, y;
    return !stat(a, &x) && !stat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}
int cw_diff_main(int argc, char **argv)
{
    const char *paths[2] = {NULL, NULL}, *report = NULL;
    int path_count = 0, status = 1;
    bool json = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            puts("Usage: callweave diff BASELINE.jsonl CANDIDATE.jsonl [--report PATH] [--format text|json]\n"
                 "Offline, no root/BPF needed. Supports async chains, epoll/libuv/libevent callback details,\n"
                 "epoll waits/I/O dispatch, and io_uring request/callback boundaries. Use --verbose when\n"
                 "capturing epoll/libuv/libevent JSON: --live filters short events; summary-only has no details.");
            return 0;
        } else if (!strcmp(argv[i], "--report") && i + 1 < argc && !report) report = argv[++i];
        else if (!strcmp(argv[i], "--format") && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "json") && strcmp(argv[i], "text")) { fprintf(stderr, "invalid diff format\n"); return 2; }
            json = !strcmp(argv[i], "json");
        } else if (argv[i][0] != '-' && path_count < 2) paths[path_count++] = argv[i];
        else { fprintf(stderr, "invalid diff argument: %s (see diff --help)\n", argv[i]); return 2; }
    }
    if (path_count != 2) { fprintf(stderr, "diff requires baseline and candidate JSONL files\n"); return 2; }
    if (report && (same_file(report, paths[0]) || same_file(report, paths[1]))) {
        fprintf(stderr, "report must not overwrite an input file (including aliases)\n"); return 2;
    }
    struct cw_capture_control control = CW_CAPTURE_CONTROL_INITIALIZER;
    struct cw_output_console console = {0};
    struct cw_diff diff = {.control = &control};
    if (cw_capture_control_init(&control)) return 1;
    if (cw_output_console_init(&console, &control)) goto done;
    if (cw_diff_read(&diff, 0, paths[0]) || cw_diff_read(&diff, 1, paths[1])) goto done;
    if (!diff.input[0].accepted || !diff.input[1].accepted) {
        fputs("no usable completed detail samples in one or both inputs; re-capture epoll/libuv/libevent "
              "with --format json --verbose, not --summary-only (--live filters short events); "
              "async/io_uring captures should use matching, unfiltered detail settings\n", stderr);
        goto done;
    }
    qsort(diff.groups, diff.count, sizeof(*diff.groups), cmp_group);
    for (size_t i = 0; i < diff.count; i++)
        for (int side = 0; side < 2; side++)
            if (diff.groups[i]->total[side].count)
                qsort(diff.groups[i]->samples[side], diff.groups[i]->total[side].count, sizeof(uint64_t), cmp_ns);
    if (report) {
        FILE *out = cw_output_open(report, &control);
        if (!out) { fprintf(stderr, "cannot create diff report: %s\n", strerror(errno)); goto done; }
        html_report(out, &diff, paths);
        bool failed = ferror(out) != 0;
        if (fclose(out)) failed = true;
        if (failed) { fputs("diff report write failed\n", stderr); goto done; }
    }
    if (json) write_json(stdout, &diff, paths); else text_report(stdout, &diff, paths);
    status = fflush(stdout) || ferror(stdout) ? 1 : 0;
done:
    cw_diff_free(&diff);
    if (cw_output_console_destroy(&console)) status = 1;
    cw_capture_control_destroy(&control);
    return status;
}
