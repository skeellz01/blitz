// Keep filtering, telemetry calculations, and display sanitizing independent
// of Notcurses so their behavior can be checked without a terminal.
#include "tui_model.h"
#include <limits.h>
#include <string.h>

int tui_matches(db_status_t status, tui_filter_t filter) {
    return filter == TUI_ALL || (filter == TUI_ACTIVE && status == DB_ONGOING) ||
        (filter == TUI_WAITING && (status == DB_QUEUED || status == DB_PAUSED)) ||
        (filter == TUI_COMPLETED && status == DB_COMPLETED) ||
        (filter == TUI_FAILED && status == DB_FAILED) ||
        (filter == TUI_ATTENTION && (status == DB_NEEDS_ATTENTION || status == DB_CANCELED));
}

// Selection follows stable job IDs, not row numbers. Filtering and FIFO
// reordering may move a row while its job remains the selected download.
size_t tui_filter_records(const downloader_snapshot_t *snapshot, tui_filter_t filter,
                          size_t *indexes, uint64_t *selected) {
    size_t count = 0;
    int found = 0;
    for (size_t i = 0; i < snapshot->count; i++) {
        if (!tui_matches(snapshot->records[i].status, filter)) continue;
        size_t at = count++;
        while (filter == TUI_WAITING && at > 0 &&
               snapshot->records[indexes[at - 1]].queue_order > snapshot->records[i].queue_order) {
            indexes[at] = indexes[at - 1]; at--;
        }
        indexes[at] = i;
        if (snapshot->records[i].id == *selected) found = 1;
    }
    if (!found) *selected = count ? snapshot->records[indexes[0]].id : 0;
    return count;
}

// A retry gets a new attempt identity. Reset the rate window rather than
// treating recovered bytes or counters from an older attempt as new traffic.
void tui_rate_update(tui_rate_t *rate, const downloader_progress_t *progress) {
    if (rate->id != progress->id || rate->attempt != progress->attempt ||
        (rate->count && (progress->sample_ms < rate->samples[rate->count - 1].ms ||
         progress->received_bytes < rate->samples[rate->count - 1].bytes))) {
        memset(rate, 0, sizeof(*rate));
        rate->id = progress->id; rate->attempt = progress->attempt;
    }
    if (rate->count && progress->sample_ms == rate->samples[rate->count - 1].ms) return;
    // Keep the sample immediately before the three-second window as a baseline.
    while (rate->count > 1 && progress->sample_ms - rate->samples[1].ms >= 3000) {
        memmove(rate->samples, rate->samples + 1, (--rate->count) * sizeof(rate->samples[0]));
    }
    if (rate->count == 40) {
        memmove(rate->samples, rate->samples + 1, 39 * sizeof(rate->samples[0])); rate->count--;
    }
    rate->samples[rate->count].ms = progress->sample_ms;
    rate->samples[rate->count++].bytes = progress->received_bytes;
    uint64_t elapsed = progress->sample_ms - rate->samples[0].ms;
    rate->speed = elapsed ? (double)(progress->received_bytes - rate->samples[0].bytes) * 1000.0 / (double)elapsed : 0;
    if (progress->phase != DOWNLOAD_TRANSFERRING) rate->speed = 0;
}

int64_t tui_eta(int64_t total, int64_t live, double speed) {
    if (total < 0 || speed <= 0 || speed != speed) return -1;
    if (live >= total) return 0;
    double seconds = (double)(total - (live < 0 ? 0 : live)) / speed;
    if (seconds >= (double)INT64_MAX) return -1;
    int64_t rounded = (int64_t)seconds;
    return rounded + (seconds > (double)rounded);
}

// URLs and server errors can contain terminal controls or malformed UTF-8.
// Sanitize the displayed copy without changing the stored value used by the downloader.
void tui_clean_text(const char *text, char *out, size_t capacity) {
    size_t used = 0;
    if (!capacity) return;
    const unsigned char *p = (const unsigned char *)(text ? text : "");
    while (*p && used + 1 < capacity) {
        unsigned n = *p < 0x80 ? 1 : *p >= 0xc2 && *p <= 0xdf ? 2 :
                     *p >= 0xe0 && *p <= 0xef ? 3 : *p >= 0xf0 && *p <= 0xf4 ? 4 : 0;
        uint32_t cp = n == 1 ? *p : n ? *p & ((1u << (7 - n)) - 1) : 0;
        int valid = n != 0;
        for (unsigned i = 1; valid && i < n; i++) {
            if (!p[i] || (p[i] & 0xc0) != 0x80) valid = 0;
            else cp = (cp << 6) | (p[i] & 0x3f);
        }
        if (valid && ((n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000) ||
            cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))) valid = 0;
        if (!valid) { out[used++] = '?'; p++; continue; }
        if (cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) ||
            (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069)) {
            out[used++] = ' '; p += n; continue;
        }
        if (used + n >= capacity) break;
        memcpy(out + used, p, n); used += n; p += n;
    }
    out[used] = 0;
}
