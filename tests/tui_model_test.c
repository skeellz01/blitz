#include "tui_model.h"
#include <stdlib.h>
#define CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "Check failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); abort(); \
} } while (0)
#include <locale.h>
#include <string.h>
#include <stdio.h>

int main(void) {
    db_record_t rows[] = {
        {.id=1,.status=DB_QUEUED,.queue_order=5}, {.id=2,.status=DB_PAUSED,.queue_order=1},
        {.id=3,.status=DB_COMPLETED}, {.id=4,.status=DB_FAILED}, {.id=5,.status=DB_ONGOING}
    };
    downloader_snapshot_t snapshot = {.records=rows,.count=5};
    size_t indexes[5]; uint64_t selection = 1;
    CHECK(tui_filter_records(&snapshot, TUI_WAITING, indexes, &selection) == 2);
    CHECK(indexes[0] == 1 && indexes[1] == 0 && selection == 1);
    selection = 999;
    CHECK(tui_filter_records(&snapshot, TUI_FAILED, indexes, &selection) == 1 && selection == 4);
    CHECK(tui_matches(DB_PAUSED, TUI_WAITING) && !tui_matches(DB_PAUSED, TUI_ACTIVE));
    CHECK(tui_matches(DB_ONGOING, TUI_ACTIVE) && tui_matches(DB_COMPLETED, TUI_COMPLETED));
    CHECK(tui_matches(DB_NEEDS_ATTENTION, TUI_ATTENTION) && tui_matches(DB_CANCELED, TUI_ATTENTION));
    CHECK(!tui_matches(DB_CANCELED, TUI_WAITING) && !tui_matches(DB_NEEDS_ATTENTION, TUI_WAITING));
    snapshot.count = 0;
    CHECK(tui_filter_records(&snapshot, TUI_ALL, indexes, &selection) == 0 && selection == 0);
    tui_rate_t rate = {0};
    downloader_progress_t progress = {.id=8,.attempt=1,.sample_ms=1000,.live_bytes=1000000,.phase=DOWNLOAD_TRANSFERRING};
    tui_rate_update(&rate, &progress); CHECK(rate.speed == 0);
    progress.sample_ms += 1000; progress.received_bytes = 2000; progress.live_bytes += 2000;
    tui_rate_update(&rate, &progress); CHECK(rate.speed == 2000); // Reused bytes are excluded.
    progress.sample_ms += 3000; tui_rate_update(&rate, &progress); CHECK(rate.speed == 0);
    progress.attempt++; progress.sample_ms += 1000; progress.received_bytes = 0;
    tui_rate_update(&rate, &progress); CHECK(rate.speed == 0 && rate.count == 1);
    for (int i = 1; i <= 100; i++) {
        progress.sample_ms += 100; progress.received_bytes += 100;
        tui_rate_update(&rate, &progress); CHECK(rate.speed == 1000 && rate.count <= 40);
    }
    progress.phase = DOWNLOAD_ASSEMBLING; progress.sample_ms++;
    tui_rate_update(&rate, &progress); CHECK(rate.speed == 0);
    CHECK(tui_eta(-1, 10, 100) == -1 && tui_eta(100, 0, 0) == -1);
    CHECK(tui_eta(100, 10, 30) == 3 && tui_eta(100, 100, 1) == 0);
    char buffer[64];
    tui_clean_text("文件/e\xcc\x81.zip", buffer, sizeof(buffer)); CHECK(!strcmp(buffer, "文件/e\xcc\x81.zip"));
    tui_clean_text("name\033[31m\nfile\x7f", buffer, sizeof(buffer)); CHECK(!strcmp(buffer,"name [31m file "));
    tui_clean_text("bad\xff\xc0\x80", buffer, sizeof(buffer)); CHECK(!strcmp(buffer,"bad???"));
    tui_clean_text("文件", buffer, 5); CHECK(!strcmp(buffer,"文"));
    puts("TUI filtering, stable selection, rolling speed, ETA and UTF-8 tests passed.");
    return 0;
}
