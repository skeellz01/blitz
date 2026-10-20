#ifndef BLITZ_TUI_MODEL_H
#define BLITZ_TUI_MODEL_H
#include "downloader.h"

typedef enum { TUI_ALL, TUI_ACTIVE, TUI_WAITING, TUI_COMPLETED, TUI_FAILED, TUI_ATTENTION, TUI_FILTER_COUNT } tui_filter_t;
typedef struct {
    uint64_t id, attempt;
    struct { uint64_t ms; int64_t bytes; } samples[40];
    size_t count;
    double speed;
} tui_rate_t;

int tui_matches(db_status_t status, tui_filter_t filter);
// Caller owns indexes. Selection survives refresh by ID; missing selections
// choose the first visible record. Waiting is always sorted in FIFO order.
size_t tui_filter_records(const downloader_snapshot_t *snapshot, tui_filter_t filter,
                          size_t *indexes, uint64_t *selected);
void tui_rate_update(tui_rate_t *rate, const downloader_progress_t *progress);
int64_t tui_eta(int64_t total, int64_t live, double speed);
// Replace terminal controls and malformed UTF-8, preserving valid Unicode.
void tui_clean_text(const char *text, char *out, size_t capacity);
#endif
