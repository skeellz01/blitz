// The terminal renders owned snapshots through the client facade; it never
// reads scheduler-owned records directly. Dialog state survives snapshot refreshes.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "tui.h"
#include "update.h"
#include "tui_model.h"
#include "file.h"
#include "browser.h"
#ifdef BLITZ_VT
#include "tui_vt.h"
#else
#include <notcurses/notcurses.h>
#endif
#include <inttypes.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

#define UI_BUTTON_BASE 0x2000000u
#define UI_FILTER_BASE 0x2000100u

#define BG      0x0b1120u
#define PANEL   0x111c2eu
#define SELECT  0x18354au
#define CYAN    0x39d5e5u
#define AMBER   0xf5b84bu
#define WHITE   0xe6edf7u
#define MUTED   0x8293abu
#define BORDER  0x26374fu
#define GREEN   0x65d6a4u
#define RED     0xf38b97u

typedef enum { D_NONE, D_ADD, D_SETTINGS, D_HELP, D_DETAILS, D_QUIT, D_ENABLE_ACTION, D_RECOVERY, D_LINK, D_BROWSER, D_SERVICE } dialog_t;
typedef struct { int y, x, w; uint32_t key; } hit_t;
typedef struct {
    blitz_client_t *context;
    struct notcurses *nc;
    struct ncplane *screen, *modal, *banner;
    struct ncplane *reader;
    downloader_snapshot_t snapshot;
    tui_rate_t rates[DOWNLOAD_ACTIVE_LIMIT];
    size_t *visible, count, offset;
    uint64_t selected, frame, notice_until;
    tui_filter_t filter;
    dialog_t dialog;
    int focus, detail_scroll, rows, cols, list_width, list_height, quitting, small_quit, review_update;
    int modal_y, modal_x, modal_h, modal_w, ascii;
    settings_t settings;
    browser_setup_t browser_setup;
    browser_t browser;
    int browser_registered, service_unavailable;
    db_record_t recovery_record; // Owned copy pins the displayed issue revision.
    char *override;
    char *draft; // Authoritative UTF-8 input; the reader holds only its viewport.
    size_t input_cursor, input_view;
    char notice[512], dialog_error[256];
    uint32_t notice_color;
    hit_t hits[40];
    size_t hit_count;
} ui_t;

static volatile sig_atomic_t interrupted;
static void on_signal(int number) { interrupted = number; }
static const char *filters[] = {"All", "Active", "Waiting", "Completed", "Failed", "Attention"};
static const char* text_or_empty(const char *value) { return value != NULL ? value : ""; }
static const char *phases[] = {"Checking", "Downloading", "Assembling", "Publishing"};

static uint64_t channels(uint32_t fg, uint32_t bg) {
#ifdef BLITZ_VT
    return ((uint64_t)fg << 32) | bg;
#else
    uint64_t c = 0;
    ncchannels_set_fg_rgb(&c, fg); ncchannels_set_bg_rgb(&c, bg);
    return c;
#endif
}

// Clip by terminal columns, never raw bytes. Sanitizing also keeps remote
// filenames, errors and stored URLs from injecting terminal control sequences.
static void clipped(const char *source, char *out, size_t capacity, int width, int ascii) {
    tui_clean_text(source, out, capacity);
    if (width <= 0) { out[0] = 0; return; }
    if (ncstrwidth(out, NULL, NULL) <= width) return;
    size_t len = strlen(out);
    int limit = width - 1;
    while (len && ncstrwidth(out, NULL, NULL) > limit) {
        do { len--; } while (len && ((unsigned char)out[len] & 0xc0) == 0x80);
        out[len] = 0;
    }
    const char *suffix = ascii ? "~" : "…";
    if (len + strlen(suffix) < capacity) strcat(out, suffix);
}

static void text(ui_t *u, struct ncplane *p, int y, int x, int width,
                 uint32_t fg, uint32_t bg, const char *value) {
    int h = (int)ncplane_dim_y(p), w = (int)ncplane_dim_x(p);
    if (y < 0 || y >= h || x < 0 || x >= w || width <= 0) return;
    if (width > w - x) width = w - x;
    char buffer[4096];
    clipped(value, buffer, sizeof(buffer), width, u->ascii);
    ncplane_set_channels(p, channels(fg, bg));
    ncplane_putstr_yx(p, y, x, buffer);
}

static void fmt(ui_t *u, struct ncplane *p, int y, int x, int width,
                uint32_t fg, uint32_t bg, const char *format, ...) {
    char buffer[4096];
    va_list args; va_start(args, format); vsnprintf(buffer, sizeof(buffer), format, args); va_end(args);
    text(u, p, y, x, width, fg, bg, buffer);
}

static void fill(struct ncplane *p, int y, int x, int h, int w, uint32_t color) {
    ncplane_set_channels(p, channels(WHITE, color));
    for (int row = y; row < y + h; row++)
        for (int col = x; col < x + w; col++) ncplane_putchar_yx(p, row, col, ' ');
}

static void box(ui_t *u, struct ncplane *p, int y, int x, int h, int w, const char *title) {
    fill(p, y, x, h, w, PANEL);
    for (int col = x + 1; col < x + w - 1; col++) {
        text(u, p, y, col, 1, BORDER, PANEL, u->ascii ? "-" : "─");
        text(u, p, y + h - 1, col, 1, BORDER, PANEL, u->ascii ? "-" : "─");
    }
    for (int row = y + 1; row < y + h - 1; row++) {
        text(u, p, row, x, 1, BORDER, PANEL, u->ascii ? "|" : "│");
        text(u, p, row, x + w - 1, 1, BORDER, PANEL, u->ascii ? "|" : "│");
    }
    text(u, p, y, x, 1, BORDER, PANEL, u->ascii ? "+" : "╭");
    text(u, p, y, x + w - 1, 1, BORDER, PANEL, u->ascii ? "+" : "╮");
    text(u, p, y + h - 1, x, 1, BORDER, PANEL, u->ascii ? "+" : "╰");
    text(u, p, y + h - 1, x + w - 1, 1, BORDER, PANEL, u->ascii ? "+" : "╯");
    if (title) fmt(u, p, y, x + 2, w - 4, MUTED, PANEL, " %s ", title);
}

static void hit(ui_t *u, int y, int x, int w, uint32_t key) {
    if (u->hit_count < sizeof(u->hits) / sizeof(u->hits[0]))
        u->hits[u->hit_count++] = (hit_t){y, x, w, key};
}

static void button(ui_t *u, struct ncplane *p, int y, int x, const char *label, int focused, uint32_t key) {
    int width = ncstrwidth(label, NULL, NULL) + 4;
    fmt(u, p, y, x, width, focused ? BG : CYAN, focused ? CYAN : SELECT, "  %s  ", label);
    int py = 0, px = 0;
    ncplane_abs_yx(p, &py, &px);
    hit(u, py + y, px + x, width, key);
}

static void size_text(int64_t bytes, char out[48]) {
    if (bytes < 0) { strcpy(out, "unknown"); return; }
    const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    double value = (double)bytes; unsigned unit = 0;
    while (value >= 1024 && unit < 6) { value /= 1024; unit++; }
    snprintf(out, 48, unit ? "%.1f %s" : "%.0f %s", value, units[unit]);
}

static void eta_text(int64_t seconds, char out[48]) {
    if (seconds < 0) strcpy(out, "--:--");
    else if (seconds >= 3600) snprintf(out, 48, "%" PRId64 "h %02" PRId64 "m", seconds / 3600, seconds % 3600 / 60);
    else snprintf(out, 48, "%02" PRId64 ":%02" PRId64, seconds / 60, seconds % 60);
}

static const downloader_progress_t *progress(ui_t *u, uint64_t id) {
    for (size_t i = 0; i < u->snapshot.progress_count; i++)
        if (u->snapshot.progress[i].id == id) return &u->snapshot.progress[i];
    return NULL;
}

static double speed(ui_t *u, uint64_t id) {
    for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++) if (u->rates[i].id == id) return u->rates[i].speed;
    return 0;
}

static db_record_t *selected(ui_t *u) {
    for (size_t i = 0; i < u->snapshot.count; i++)
        if (u->snapshot.records[i].id == u->selected) return &u->snapshot.records[i];
    return NULL;
}

static size_t selected_index(ui_t *u) {
    for (size_t i = 0; i < u->count; i++)
        if (u->snapshot.records[u->visible[i]].id == u->selected) return i;
    return 0;
}

static const char *basename_utf8(const char *path) {
    const char *name = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\') name = p + 1;
    return *name ? name : path;
}

static uint32_t status_color(db_status_t status) {
    return status == DB_ONGOING ? CYAN : status == DB_COMPLETED ? GREEN : status == DB_FAILED ? RED : AMBER;
}

static const char *status_label(ui_t *u, const db_record_t *r) {
    const downloader_progress_t *p = progress(u, r->id);
    return p ? (p->cancel_requested ? "Canceling" : p->pause_requested ? "Pausing" : phases[p->phase]) : r->status == DB_QUEUED ? "Queued" : r->status == DB_PAUSED ? "Paused" :
           r->status == DB_COMPLETED ? "Completed" : r->status == DB_FAILED ? "Failed" : r->status == DB_NEEDS_ATTENTION ? "Needs attention" :
           r->status == DB_CANCELED ? "Canceled" : "Checking";
}

static void notify_ui(ui_t *u, const char *message, uint32_t color) {
    snprintf(u->notice, sizeof(u->notice), "%s", message);
    u->notice_color = color; u->notice_until = actions_monotonic_ms() + 8000;
}

// Keep the previous view until a new snapshot and its filter index can be
// allocated; asynchronous job updates must not leave selection pointing into freed data.
static int refresh(ui_t *u, downloader_error_t *error) {
    downloader_snapshot_t next = {0};
    if (client_history(u->context, &next, error) != 0) return -1;
    size_t *visible = realloc(u->visible, (next.count ? next.count : 1) * sizeof(*visible));
    if (!visible) { downloader_snapshot_clear(&next); snprintf(error->message, sizeof(error->message), "Unable to allocate the download list."); return -1; }
    u->visible = visible;
    downloader_snapshot_clear(&u->snapshot); u->snapshot = next;
    u->count = tui_filter_records(&u->snapshot, u->filter, u->visible, &u->selected);
    // Retire stale rate slots before assigning new jobs to them.
    for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++)
        if (!progress(u, u->rates[i].id)) memset(&u->rates[i], 0, sizeof(u->rates[i]));
    for (size_t i = 0; i < u->snapshot.progress_count; i++) {
        const downloader_progress_t *p = &u->snapshot.progress[i];
        size_t slot = 0;
        while (slot < DOWNLOAD_ACTIVE_LIMIT && u->rates[slot].id != p->id) slot++;
        if (slot == DOWNLOAD_ACTIVE_LIMIT) {
            slot = 0; while (slot < DOWNLOAD_ACTIVE_LIMIT && u->rates[slot].id) slot++;
        }
        if (slot < DOWNLOAD_ACTIVE_LIMIT) tui_rate_update(&u->rates[slot], p);
    }
    downloader_notice_t n;
    while (client_next_notice(u->context, &n, NULL) == 1) {
        const char *message = n.kind == DOWNLOAD_NOTICE_COUNTDOWN ?
            "Queue completed successfully. Press F8 to disable the on-complete action." : n.message;
        if (n.kind == DOWNLOAD_NOTICE_NEEDS_ATTENTION) {
            char warning[512]; snprintf(warning, sizeof(warning), "Download #%" PRIu64 ": %.400s Press r to review.", n.id, message);
            notify_ui(u, warning, AMBER);
        } else notify_ui(u, message, n.kind == DOWNLOAD_NOTICE_ACTION_FAILED ? RED : CYAN);
    }
    if (*u->snapshot.error) {
        snprintf(error->message, sizeof(error->message), "%s", u->snapshot.error); return -1;
    }
    return 0;
}

static void destroy_modal(ui_t *u) {
    if (u->reader) { ncplane_destroy(u->reader); u->reader = NULL; }
    if (u->modal) { ncplane_destroy(u->modal); u->modal = NULL; }
}

static void close_dialog(ui_t *u) {
    destroy_modal(u); u->dialog = D_NONE; u->focus = 0; u->dialog_error[0] = 0;
    db_record_clear(&u->recovery_record);
    settings_clear(&u->settings); free(u->override); u->override = NULL;
    browser_setup_clear(&u->browser_setup); u->browser_registered = 0;
    free(u->draft); u->draft = NULL; u->input_cursor = u->input_view = 0;
}

static int create_modal(ui_t *u) {
    if (u->dialog == D_NONE || u->cols < 80 || u->rows < 24) return 0;
    u->modal_w = u->cols > 100 ? 86 : u->cols - 8;
    u->modal_h = u->dialog == D_RECOVERY || u->dialog == D_SETTINGS ? 22 : u->dialog == D_BROWSER ? 20 : u->dialog == D_HELP || u->dialog == D_DETAILS ? u->rows - 6 : (u->dialog == D_ADD || u->dialog == D_LINK) ? 15 : 12;
    if (u->modal_h > 28) u->modal_h = 28;
    u->modal_y = (u->rows - u->modal_h) / 2;
    u->modal_x = (u->cols - u->modal_w) / 2;
    ncplane_options opts = {.y = u->modal_y, .x = u->modal_x,
        .rows = (unsigned)u->modal_h, .cols = (unsigned)u->modal_w, .name = "blitz-dialog"};
    u->modal = ncplane_create(u->screen, &opts);
    if (!u->modal) return -1;
    if (u->dialog == D_ADD || u->dialog == D_SETTINGS || u->dialog == D_LINK) {
        ncplane_options input = {.y = 5, .x = 3, .rows = 1,
            .cols = (unsigned)u->modal_w - 6, .name = "blitz-input"};
        struct ncplane *p = ncplane_create(u->modal, &input);
        if (!p) return -1;
        ncplane_set_base(p, " ", 0, channels(WHITE, SELECT));
        u->reader = p;
    }
    return 0;
}

static int open_dialog(ui_t *u, dialog_t dialog) {
    close_dialog(u); u->dialog = dialog; u->detail_scroll = 0;
    if (dialog == D_QUIT || dialog == D_ENABLE_ACTION) u->focus = 0; // Stay/cancel is selected.
    if (dialog == D_BROWSER) {
        downloader_error_t e = {0};
        if (browser_setup_open_client(u->context, &u->browser_setup, &e)) {
            close_dialog(u); notify_ui(u, e.message, RED); return 0;
        }
        u->browser = BROWSER_CHROME;
        for (unsigned i = 0; i < BROWSER_COUNT; i++)
            if (u->browser_setup.browsers[i]) { u->browser = (browser_t)i; break; }
    }
    if (dialog == D_SETTINGS || dialog == D_ENABLE_ACTION) {
        downloader_error_t e = {0};
        if (client_get_settings(u->context, &u->settings, &u->override, &e) != 0) {
            close_dialog(u); notify_ui(u, e.message, RED); return 0;
        }
        if (dialog == D_ENABLE_ACTION && u->settings.completion_action != SETTINGS_ACTION_SHUTDOWN &&
            u->settings.completion_action != SETTINGS_ACTION_RESTART) {
            close_dialog(u); notify_ui(u, "Choose Shutdown or Restart in Settings before enabling an on-complete action.", AMBER); return 0;
        }
    }
    if (dialog == D_RECOVERY || dialog == D_LINK) {
        db_record_t *record = selected(u);
        if (record == NULL || record->issue == DB_ISSUE_NONE || db_record_copy(&u->recovery_record, record) != 0) return -1;
    }
    if (dialog == D_ADD || dialog == D_SETTINGS || dialog == D_LINK) {
        u->draft = file_string_copy(dialog == D_SETTINGS ? u->settings.download_directory :
            dialog == D_LINK ? text_or_empty(u->recovery_record.candidate_url) : "");
        if (!u->draft) return -1;
        u->input_cursor = strlen(u->draft);
    }
    return create_modal(u);
}

// Rebuild only terminal planes on resize. Canonical draft text and recovery
// selections live in ui_t, so narrow layouts cannot discard user input.
static int reflow(ui_t *u) {
    if (u->banner) { ncplane_destroy(u->banner); u->banner = NULL; }
    destroy_modal(u);
#ifndef BLITZ_VT
    notcurses_refresh(u->nc, NULL, NULL);
#endif
    u->rows = (int)ncplane_dim_y(u->screen); u->cols = (int)ncplane_dim_x(u->screen);
    u->small_quit = 0;
    return create_modal(u);
}

static void draw_bar(ui_t *u, struct ncplane *p, int y, int x, int width,
                     int64_t live, int64_t total, uint32_t color, uint32_t bg) {
    int filled = total > 0 ? (int)((double)live / (double)total * width) : total == 0 ? width : 0;
    if (filled < 0) filled = 0;
    if (filled > width) filled = width;
    for (int col = 0; col < width; col++)
        text(u, p, y, x + col, 1, col < filled ? color : BORDER, bg,
             u->ascii ? (col < filled ? "=" : "-") : "━");
}

static void draw_downloads(ui_t *u) {
    u->list_width = u->cols >= 110 ? (u->cols - 5) * 62 / 100 : u->cols - 4;
    u->list_height = u->rows - 14;
    box(u, u->screen, 10, 2, u->list_height, u->list_width, "DOWNLOADS");
    size_t capacity = (size_t)(u->list_height - 2) / 4;
    if (!capacity) capacity = 1;
    size_t index = selected_index(u);
    if (index < u->offset) u->offset = index;
    if (index >= u->offset + capacity) u->offset = index - capacity + 1;
    if (u->offset >= u->count) u->offset = 0;
    if (!u->count) {
        int y = 10 + u->list_height / 2;
        text(u, u->screen, y - 1, 5, u->list_width - 6, WHITE, PANEL,
             u->snapshot.count ? "No downloads in this view." : "Your next download starts here.");
        text(u, u->screen, y + 1, 5, u->list_width - 6, MUTED, PANEL,
             u->snapshot.count ? "Use Tab to explore your downloads." : "Press n to add a URL. Built for a faster flow.");
    }
    for (size_t i = u->offset; i < u->count && i < u->offset + capacity; i++) {
        db_record_t *r = &u->snapshot.records[u->visible[i]];
        int y = 11 + (int)(i - u->offset) * 4;
        uint32_t bg = r->id == u->selected ? SELECT : PANEL, color = status_color(r->status);
        fill(u->screen, y, 3, 3, u->list_width - 2, bg);
        text(u, u->screen, y, 4, 1, CYAN, bg, r->id == u->selected ? (u->ascii ? ">" : "▸") : " ");
        text(u, u->screen, y, 6, u->list_width - 23, WHITE, bg, basename_utf8(r->destination));
        text(u, u->screen, y, u->list_width - 14, 15, color, bg, status_label(u, r));
        const downloader_progress_t *p = progress(u, r->id);
        int64_t live = p ? p->live_bytes : r->completed_bytes;
        draw_bar(u, u->screen, y + 1, 6, u->list_width - 15, live, r->total_size, color, bg);
        if (r->total_size >= 0) {
            double percent = r->total_size ? (double)live * 100 / (double)r->total_size : 100;
            if (percent > 100) percent = 100;
            fmt(u, u->screen, y + 1, u->list_width - 8, 7, color, bg, "%5.1f%%", percent);
        } else text(u, u->screen, y + 1, u->list_width - 8, 7, MUTED, bg, "  -- %");
        char done[48], total[48], rate[48], eta[48];
        size_text(live, done); size_text(r->total_size, total);
        size_text((int64_t)speed(u, r->id), rate);
        eta_text(tui_eta(r->total_size, live, speed(u, r->id)), eta);
        if (r->status == DB_ONGOING)
            fmt(u, u->screen, y + 2, 6, u->list_width - 7, MUTED, bg, "%s / %s   %s/s   ETA %s", done, total, rate, eta);
        else fmt(u, u->screen, y + 2, 6, u->list_width - 7, MUTED, bg,
                 "#%" PRIu64 "  %s / %s%s", r->id, done, total, r->status == DB_PAUSED ? "  Resume available" : "");
    }
    fmt(u, u->screen, 10 + u->list_height - 1, 5, u->list_width - 6, MUTED, PANEL,
        " %zu downloads   %zu/%zu ", u->count, u->count ? index + 1 : 0, u->count);
}

// Text wrapping measures codepoints in display columns and consumes combining
// marks with their preceding base character. Control characters are sanitized.
static int wrap(ui_t *u, struct ncplane *p, int y, int x, int width, int top, int bottom,
                uint32_t color, const char *value) {
    char clean[4096]; tui_clean_text(value, clean, sizeof(clean));
    const char *start = clean;
    do {
        size_t bytes = 0; int columns = 0;
        while (start[bytes]) {
            size_t n = 1; unsigned char c = (unsigned char)start[bytes];
            if (c >= 0xc2 && c <= 0xdf) n = 2; else if (c >= 0xe0 && c <= 0xef) n = 3; else if (c >= 0xf0) n = 4;
            char cp[5] = {0}; memcpy(cp, start + bytes, n);
            int w = ncstrwidth(cp, NULL, NULL); if (w < 0) w = 1;
            if (columns + w > width) break;
            bytes += n; columns += w;
        }
        if (!bytes && *start) bytes = 1;
        char line[4096]; memcpy(line, start, bytes); line[bytes] = 0;
        if (y >= top && y < bottom) text(u, p, y, x, width, color, PANEL, line);
        y++; start += bytes;
    } while (*start);
    return y;
}

static void detail_text(ui_t *u, struct ncplane *p, int top, int bottom,
                        int y, int x, int width, uint32_t fg, uint32_t bg, const char *value) {
    if (y >= top && y < bottom) text(u, p, y, x, width, fg, bg, value);
}

static void detail_fmt(ui_t *u, struct ncplane *p, int top, int bottom,
                       int y, int x, int width, uint32_t fg, uint32_t bg, const char *format, ...) {
    if (y < top || y >= bottom) return;
    char buffer[4096]; va_list args;
    va_start(args, format); vsnprintf(buffer, sizeof(buffer), format, args); va_end(args);
    text(u, p, y, x, width, fg, bg, buffer);
}

static void draw_details(ui_t *u, struct ncplane *p, int y, int x, int w, int h, int scroll) {
    db_record_t *r = selected(u);
    if (!r) {
        text(u, p, y + 2, x + 2, w - 4, MUTED, PANEL, "Select a download to see its story."); return;
    }
    int top = y + 1, bottom = y + h - 1, row = y + 2 - scroll;
    row = wrap(u, p, row, x + 2, w - 4, top, bottom, WHITE, basename_utf8(r->destination));
    detail_fmt(u, p, top, bottom, row++, x + 2, w - 4, status_color(r->status), PANEL, "#%" PRIu64 "  %s", r->id, status_label(u, r));
    const downloader_progress_t *pr = progress(u, r->id);
    char done[48], total[48], rate[48], eta[48];
    size_text(pr ? pr->live_bytes : r->completed_bytes, done); size_text(r->total_size, total);
    size_text((int64_t)speed(u, r->id), rate); eta_text(tui_eta(r->total_size, pr ? pr->live_bytes : r->completed_bytes, speed(u, r->id)), eta);
    detail_fmt(u, p, top, bottom, ++row, x + 2, w - 4, CYAN, PANEL, "%s / %s", done, total); row++;
    detail_fmt(u, p, top, bottom, row++, x + 2, w - 4, MUTED, PANEL, "%s/s   ETA %s", rate, eta);
    detail_fmt(u, p, top, bottom, row++, x + 2, w - 4, MUTED, PANEL, "%u workers   %s", pr ? pr->workers : r->worker_count,
        r->checkpoint_size > 0 ? "Checkpointed" : "Single stream");
    if (r->status == DB_QUEUED || r->status == DB_PAUSED) {
        size_t position = 1;
        for (size_t i = 0; i < u->snapshot.count; i++) {
            const db_record_t *other = &u->snapshot.records[i];
            if ((other->status == DB_QUEUED || other->status == DB_PAUSED) && other->queue_order < r->queue_order) position++;
        }
        detail_fmt(u, p, top, bottom, row++, x + 2, w - 4, AMBER, PANEL, "Queue position %zu", position);
    }
    detail_text(u, p, top, bottom, ++row, x + 2, w - 4, MUTED, PANEL, "DESTINATION");
    row = wrap(u, p, row + 1, x + 2, w - 4, top, bottom, WHITE, r->destination);
    detail_text(u, p, top, bottom, ++row, x + 2, w - 4, MUTED, PANEL, "SOURCE URL");
    row = wrap(u, p, row + 1, x + 2, w - 4, top, bottom, WHITE, r->url);
    if (*r->effective_url && strcmp(r->effective_url, r->url)) {
        detail_text(u, p, top, bottom, ++row, x + 2, w - 4, MUTED, PANEL, "RESOLVED URL");
        row = wrap(u, p, row + 1, x + 2, w - 4, top, bottom, WHITE, r->effective_url);
    }
    if (*r->expected_sha256 || *r->actual_sha256) {
        detail_text(u, p, top, bottom, ++row, x + 2, w - 4, MUTED, PANEL, "EXPECTED SHA-256 (server)");
        row = wrap(u, p, row + 1, x + 2, w - 4, top, bottom, WHITE, *r->expected_sha256 ? r->expected_sha256 : "Not supplied");
        detail_text(u, p, top, bottom, ++row, x + 2, w - 4, MUTED, PANEL, "CALCULATED SHA-256");
        row = wrap(u, p, row + 1, x + 2, w - 4, top, bottom, WHITE, r->actual_sha256);
    }
    if (*r->error) {
        detail_text(u, p, top, bottom, ++row, x + 2, w - 4, RED, PANEL, "LAST MESSAGE");
        wrap(u, p, row + 1, x + 2, w - 4, top, bottom, RED, r->error);
    }
}

static size_t next_codepoint(const char *value, size_t at) {
    if (!value[at]) return at;
    at++;
    while (((unsigned char)value[at] & 0xc0) == 0x80) at++;
    return at;
}

static size_t previous_codepoint(const char *value, size_t at) {
    if (!at) return 0;
    at--;
    while (at && ((unsigned char)value[at] & 0xc0) == 0x80) at--;
    return at;
}

static int codepoint_width(const char *value, size_t at) {
    char cp[5] = {0}; size_t end = next_codepoint(value, at);
    if (end - at > 4) return 1;
    memcpy(cp, value + at, end - at);
    int width = ncstrwidth(cp, NULL, NULL);
    return width < 0 ? 1 : width;
}

// Keep canonical input independently of the reader's visible plane: some
// Notcurses 3 releases return only the viewport from ncreader_contents().
// Editing/reflow must never discard the prefix of a long URL or directory.
static void draw_reader(ui_t *u) {
    if (!u->reader || !u->draft) return;
    struct ncplane *plane = u->reader;
    int width = (int)ncplane_dim_x(plane) - 1;
    if (u->input_cursor < u->input_view) u->input_view = u->input_cursor;
    int cursor_columns = 0;
    for (size_t i = u->input_view; i < u->input_cursor; i = next_codepoint(u->draft, i))
        cursor_columns += codepoint_width(u->draft, i);
    while (cursor_columns >= width && u->input_view < u->input_cursor) {
        cursor_columns -= codepoint_width(u->draft, u->input_view);
        u->input_view = next_codepoint(u->draft, u->input_view);
    }
    // Reader writes move the hardware cursor for every glyph. Paint only the
    // backing plane here; draw_modal positions the caret after the text is ready.
    ncplane_erase(plane);
    ncplane_cursor_move_yx(plane, 0, 0);
    ncplane_set_channels(plane, channels(WHITE, SELECT));
    int columns = 0;
    for (size_t i = u->input_view; u->draft[i];) {
        int cw = codepoint_width(u->draft, i);
        if (columns + cw > width) break;
        size_t end = next_codepoint(u->draft, i);
        char glyph[4096];
        while (u->draft[end] && codepoint_width(u->draft, end) == 0 &&
               next_codepoint(u->draft, end) - i < sizeof(glyph))
            end = next_codepoint(u->draft, end);
        memcpy(glyph, u->draft + i, end - i); glyph[end - i] = 0;
        ncplane_putegc(plane, glyph, NULL);
        columns += cw; i = end;
    }
    ncplane_cursor_move_yx(plane, 0, cursor_columns);
}

// Cursor positions are UTF-8 byte offsets, while display widths are columns.
// Move/delete over a base code point and following zero-width combining marks.
static int edit_input(ui_t *u, const ncinput *in) {
    uint32_t key = in->id;
    size_t length = strlen(u->draft), cursor = u->input_cursor;
    int ctrl = ncinput_ctrl_p(in);
    if (key == NCKEY_HOME || key == 1 || (ctrl && (key == 'a' || key == 'A'))) u->input_cursor = 0;
    else if (key == NCKEY_END || key == 5 || (ctrl && (key == 'e' || key == 'E'))) u->input_cursor = length;
    else if (key == 21 || (ctrl && (key == 'u' || key == 'U'))) {
        memmove(u->draft, u->draft + cursor, length - cursor + 1); u->input_cursor = u->input_view = 0;
    } else if (key == 11 || (ctrl && (key == 'k' || key == 'K'))) u->draft[cursor] = 0;
    else if (key == NCKEY_LEFT) {
        size_t at = previous_codepoint(u->draft, cursor);
        while (at && codepoint_width(u->draft, at) == 0) at = previous_codepoint(u->draft, at);
        u->input_cursor = at;
    } else if (key == NCKEY_RIGHT) {
        size_t at = next_codepoint(u->draft, cursor);
        while (u->draft[at] && codepoint_width(u->draft, at) == 0) at = next_codepoint(u->draft, at);
        u->input_cursor = at;
    } else if (key == NCKEY_BACKSPACE || key == 127 || key == 8) {
        size_t at = previous_codepoint(u->draft, cursor);
        while (at && codepoint_width(u->draft, at) == 0) at = previous_codepoint(u->draft, at);
        memmove(u->draft + at, u->draft + cursor, length - cursor + 1); u->input_cursor = at;
    } else if (key == NCKEY_DEL) {
        size_t at = next_codepoint(u->draft, cursor);
        while (u->draft[at] && codepoint_width(u->draft, at) == 0) at = next_codepoint(u->draft, at);
        memmove(u->draft + cursor, u->draft + at, length - at + 1);
    } else if (!ctrl && !ncinput_alt_p(in) && key >= 32 && key < 0x110000) {
        unsigned char utf8[5] = {0};
#ifdef BLITZ_VT
        int bytes = vt_encode(key, utf8);
#else
        int bytes = notcurses_ucs32_to_utf8(&key, 1, utf8, 4);
#endif
        if (bytes <= 0) return 0;
        // Exclude C1 controls and non-scalar values just as display sanitizing does.
        if ((key >= 0x7f && key <= 0x9f) || (key >= 0xd800 && key <= 0xdfff)) return 0;
        if (length > SIZE_MAX - (size_t)bytes - 1) return -1;
        char *grown = realloc(u->draft, length + (size_t)bytes + 1);
        if (!grown) return -1;
        u->draft = grown;
        memmove(grown + cursor + bytes, grown + cursor, length - cursor + 1);
        memcpy(grown + cursor, utf8, (size_t)bytes); u->input_cursor += (size_t)bytes;
    }
    if (u->input_view > u->input_cursor) u->input_view = u->input_cursor;
    return 0;
}

static void draw_modal(ui_t *u) {
    if (!u->modal) return;
    struct ncplane *p = u->modal;
    int w = u->modal_w, h = u->modal_h;
    const char *titles[] = {"", "NEW DOWNLOAD", "SETTINGS", "KEYBOARD & MOUSE", "DOWNLOAD DETAILS", "PAUSE & EXIT", "ENABLE ON-COMPLETE ACTION", "DOWNLOAD RECOVERY", "REPLACEMENT LINK", "BROWSER INTEGRATION", "RESTART BACKGROUND SERVICE"};
    box(u, p, 0, 0, h, w, titles[u->dialog]);
    text(u, p, 1, w - 12, 10, MUTED, PANEL, "Esc  Close");
    if (u->dialog == D_RECOVERY) {
        const db_record_t *r = &u->recovery_record;
        char old_size[48], new_size[48]; size_text(r->total_size, old_size); size_text(r->candidate_size, new_size);
        text(u, p, 2, 3, w - 6, AMBER, PANEL, db_issue_name(r->issue));
        fmt(u, p, 3, 3, w - 6, MUTED, PANEL, "Version tags: %s -> %s", *r->etag ? r->etag : "unavailable",
            *text_or_empty(r->candidate_etag) ? r->candidate_etag : "unavailable");
        fmt(u, p, 4, 3, w - 6, WHITE, PANEL, "Original: %s (%s)", basename_utf8(r->destination), old_size);
        text(u, p, 5, 3, w - 6, MUTED, PANEL, r->effective_url);
        text(u, p, 6, 3, w - 6, MUTED, PANEL, "Original SHA-256");
        text(u, p, 7, 3, w - 6, WHITE, PANEL, *r->expected_sha256 ? r->expected_sha256 : "not supplied by server");
        fmt(u, p, 8, 3, w - 6, WHITE, PANEL, "Current: %s (%s)", basename_utf8(text_or_empty(r->candidate_effective_url)), new_size);
        text(u, p, 9, 3, w - 6, MUTED, PANEL, text_or_empty(r->candidate_effective_url));
        text(u, p, 10, 3, w - 6, MUTED, PANEL, "Current SHA-256");
        text(u, p, 11, 3, w - 6, WHITE, PANEL, *r->candidate_sha256 ? r->candidate_sha256 : "not supplied by server");
        wrap(u, p, 12, 3, w - 6, 12, 14, AMBER, r->error);
        if (r->issue == DB_ISSUE_CHECKSUM_MISMATCH && *r->actual_sha256) {
            text(u, p, 13, 3, w - 6, MUTED, PANEL, "Calculated SHA-256");
            text(u, p, 14, 3, w - 6, RED, PANEL, r->actual_sha256);
        }
        text(u, p, 15, 3, w - 6, MUTED, PANEL, "Restart discards old progress and downloads the current file anew.");
        text(u, p, 16, 3, w - 6, MUTED, PANEL, "Cancel keeps history and parts. Keep for later defers this choice.");
        button(u, p, 17, 3, "Keep for later", u->focus == 0, UI_BUTTON_BASE);
        button(u, p, 17, 24, "Replace link", u->focus == 1, UI_BUTTON_BASE + 1);
        button(u, p, 17, 43, "Restart current", u->focus == 2, UI_BUTTON_BASE + 2);
        button(u, p, 18, 3, "Cancel download", u->focus == 3, UI_BUTTON_BASE + 3);
    } else if (u->dialog == D_LINK) {
        text(u, p, 3, 3, w - 6, WHITE, PANEL, "Provide a link that serves the original file.");
        text(u, p, 4, 3, w - 6, MUTED, PANEL, "REPLACEMENT URL");
        text(u, p, 7, 3, w - 6, MUTED, PANEL, "The original resource/version or whole-file checksum must match.");
        text(u, p, 8, 3, w - 6, MUTED, PANEL, "Your original parts stay safe if verification fails.");
        button(u, p, 11, 3, "Verify & resume", u->focus == 1, UI_BUTTON_BASE + 1);
        button(u, p, 11, 27, "Back", u->focus == 2, UI_BUTTON_BASE + 2);
    } else if (u->dialog == D_ADD) {
        text(u, p, 3, 3, w - 6, WHITE, PANEL, "Paste an HTTP or HTTPS file URL");
        text(u, p, 4, 3, w - 6, MUTED, PANEL, "URL");
        text(u, p, 7, 3, w - 6, MUTED, PANEL, "Add & Start starts every eligible waiting download.");
        text(u, p, 8, 3, w - 6, MUTED, PANEL, "Up to 3 files at once. Your queue starts stopped.");
        button(u, p, 11, 3, "Add to queue", u->focus == 1, (UI_BUTTON_BASE + 1));
        button(u, p, 11, 23, "Add & Start", u->focus == 2, (UI_BUTTON_BASE + 2));
        button(u, p, 11, 45, "Cancel", u->focus == 3, (UI_BUTTON_BASE + 3));
    } else if (u->dialog == D_SETTINGS) {
        text(u, p, 3, 3, w - 6, WHITE, PANEL, "Choose where your next downloads land.");
        text(u, p, 4, 3, w - 6, MUTED, PANEL, "SAVED DOWNLOAD DIRECTORY (absolute path)");
        button(u, p, 7, 3, "Reset to default", u->focus == 1, (UI_BUTTON_BASE + 1));
        button(u, p, 9, 3, settings_action_name(u->settings.completion_action), u->focus == 2, (UI_BUTTON_BASE + 2));
        text(u, p, 10, 3, w - 6, MUTED, PANEL, "Enter/Space cycles the on-complete action.");
        text(u, p, 12, 3, w - 6, AMBER, PANEL, "Shutdown / Restart must be enabled for each queue run.");
        if (u->override && *u->override)
            fmt(u, p, 13, 3, w - 6, AMBER, PANEL, "Session override: %s", u->override);
        else text(u, p, 13, 3, w - 6, MUTED, PANEL, "Directory changes apply only to newly added downloads.");
        button(u, p, 15, 3, "Browser integration", u->focus == 5, UI_BUTTON_BASE + 5);
        if (client_is_remote(u->context)) button(u, p, 15, 30, "Restart service", u->focus == 6, UI_BUTTON_BASE + 6);
        button(u, p, 18, 3, "Save settings", u->focus == 3, (UI_BUTTON_BASE + 3));
        button(u, p, 18, 25, "Cancel", u->focus == 4, (UI_BUTTON_BASE + 4));
    } else if (u->dialog == D_BROWSER) {
        browser_setup_t *s = &u->browser_setup;
        button(u, p, 3, 3, browser_name(u->browser), u->focus == 0, UI_BUTTON_BASE);
        text(u, p, 4, 3, w - 6, MUTED, PANEL, s->browsers[u->browser] ? "Enter/Space cycles browsers. Setup applies only to the selected browser." : "Browser not found. Choose another installed browser.");
        text(u, p, 6, 3, w - 6, u->browser_registered ? GREEN : WHITE, PANEL, u->browser_registered ?
            "Bridge configured - finish installation in your browser." : "Blitz registers its bridge automatically for your user account.");
        if (browser_store_url(u->browser)) {
            text(u, p, 8, 3, w - 6, WHITE, PANEL, "Add extension opens the store page in the selected browser.");
            text(u, p, 9, 3, w - 6, MUTED, PANEL, "Approve installation there, then open the Blitz extension popup.");
        } else {
            text(u, p, 8, 3, w - 6, WHITE, PANEL, "1. Enable Developer mode on the browser's extensions page.");
            text(u, p, 9, 3, w - 6, WHITE, PANEL, "2. Choose Load unpacked and select the folder Blitz opens:");
            wrap(u, p, 10, 3, w - 6, 10, 11, CYAN, s->extension_directory);
        }
        text(u, p, 12, 3, w - 6, MUTED, PANEL, "Open the Blitz popup; Reconnect confirms Blitz connected.");
        if (s->conflicting_queue) {
            text(u, p, 13, 3, w - 6, AMBER, PANEL, "Browser downloads currently use another queue:");
            text(u, p, 14, 3, w - 6, AMBER, PANEL, s->previous_directory);
            text(u, p, 15, 3, w - 6, AMBER, PANEL, "Use this queue switches browser downloads to this Blitz session.");
        }
        button(u, p, 16, 3, s->conflicting_queue ? "Use this queue" : "Add extension", u->focus == 1, UI_BUTTON_BASE + 1);
        button(u, p, 16, 25, "Open browser", u->focus == 2, UI_BUTTON_BASE + 2);
        button(u, p, 16, 45, "Close", u->focus == 3, UI_BUTTON_BASE + 3);
    } else if (u->dialog == D_SERVICE) {
        text(u, p, 3, 3, w - 6, AMBER, PANEL, "Update the background service to enable current download controls.");
        text(u, p, 5, 3, w - 6, WHITE, PANEL, "Current requests finish and checkpoints are saved before restarting.");
        text(u, p, 6, 3, w - 6, MUTED, PANEL, "Active downloads stay paused. Other attached clients may disconnect.");
        text(u, p, 7, 3, w - 6, MUTED, PANEL, "After restarting, press Space on a download to resume it.");
        button(u, p, 9, 3, u->service_unavailable ? "Detach" : "Keep connected", u->focus == 0, UI_BUTTON_BASE);
        button(u, p, 9, 25, "Restart service", u->focus == 1, UI_BUTTON_BASE + 1);
    } else if (u->dialog == D_HELP) {
        const char *lines[] = {
            "NAVIGATE", "Up / Down or j / k    Select download", "Tab / Shift-Tab        Change filter", "Enter                  Open / close details",
            "ACTIONS", "Space  Pause / resume    x  Cancel    r  Retry / resume", "n  Add URL    s  Start queue    ,  Settings", "a  Enable on-complete action    F8 Disable (everywhere)",
            "c Clear completed   b Browser   u Update   q Quit   Esc Close", "Mouse: click filters, downloads and buttons; wheel scrolls.",
            "FORMS", "Tab selects fields/buttons. Enter activates. Esc discards.",
            "In the URL field, Enter queues; Ctrl-S adds and starts.", "Global shortcuts stay out of your typed URLs and paths."};
        for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
            text(u, p, 3 + (int)i, 3, w - 6, i == 0 || i == 4 || i == 10 ? CYAN : WHITE, PANEL, lines[i]);
    } else if (u->dialog == D_DETAILS) {
        draw_details(u, p, 1, 1, w - 2, h - 3, u->detail_scroll);
        text(u, p, h - 2, 3, w - 6, MUTED, PANEL, "Up / Down or mouse wheel to scroll. Enter / Esc to return.");
    } else if (u->dialog == D_QUIT) {
        fmt(u, p, 3, 3, w - 6, WHITE, PANEL, client_is_remote(u->context) ? "%zu active download(s). Detach and keep downloading?" : "%zu active download(s). Pause safely and exit?", u->snapshot.active);
        text(u, p, 5, 3, w - 6, MUTED, PANEL, "Current requests finish before checkpoints are saved.");
        text(u, p, 6, 3, w - 6, MUTED, PANEL, "Downloads can be resumed next time you open Blitz.");
        button(u, p, 9, 3, "Stay", u->focus == 0, (UI_BUTTON_BASE + 0));
        button(u, p, 9, 17, client_is_remote(u->context) ? "Detach" : "Pause & exit", u->focus == 1, (UI_BUTTON_BASE + 1));
    } else if (u->dialog == D_ENABLE_ACTION) {
        fmt(u, p, 3, 3, w - 6, AMBER, PANEL, "Enable %s for this queue run?", settings_action_name(u->settings.completion_action));
        text(u, p, 5, 3, w - 6, MUTED, PANEL, "A fully successful run starts a 60-second countdown.");
        text(u, p, 6, 3, w - 6, MUTED, PANEL, "Press F8 to disable. Saving a preference never enables it.");
        button(u, p, 9, 3, "Cancel", u->focus == 0, (UI_BUTTON_BASE + 0));
        button(u, p, 9, 20, "Enable action", u->focus == 1, (UI_BUTTON_BASE + 1));
    }
    if (*u->dialog_error) text(u, p, h - 2, 3, w - 6, RED, PANEL, u->dialog_error);
    if (u->reader) {
        draw_reader(u);
        struct ncplane *input = u->reader;
        ncplane_move_top(input);
        if (u->focus == 0) {
            unsigned cy, cx; int ay, ax;
            ncplane_cursor_yx(input, &cy, &cx); ncplane_abs_yx(input, &ay, &ax);
            notcurses_cursor_enable(u->nc, ay + (int)cy, ax + (int)cx);
        } else notcurses_cursor_disable(u->nc);
    }
}

static int draw(ui_t *u) {
    u->hit_count = 0;
    ncplane_set_base(u->screen, " ", 0, channels(WHITE, BG)); ncplane_erase(u->screen);
    if (u->cols < 80 || u->rows < 24) {
        text(u, u->screen, u->rows / 2 - 1, 1, u->cols - 2, CYAN, BG, "BLITZ  /  A little more room, please.");
        text(u, u->screen, u->rows / 2 + 1, 1, u->cols - 2, WHITE, BG, "Resize to at least 80 columns x 24 rows.");
        text(u, u->screen, u->rows - 1, 1, u->cols - 2, MUTED, BG, u->small_quit ? (client_is_remote(u->context) ? "q again: detach / F8 Disable action" : "q again: confirm pause & exit / F8 Disable action") : "Downloads continue. q Quit / F8 Disable action");
        if (u->snapshot.countdown_ms >= 0)
            fmt(u, u->screen, 0, 0, u->cols, BG, AMBER, "%s in %" PRId64 "s | F8 DISABLE",
                settings_action_name(u->snapshot.enabled_action), (u->snapshot.countdown_ms + 999) / 1000);
        else if (u->snapshot.enabled_action != SETTINGS_ACTION_NONE)
            text(u, u->screen, 0, 0, u->cols, BG, AMBER, "ON-COMPLETE ACTION ENABLED | F8 DISABLE");
        return notcurses_render(u->nc);
    }
    fmt(u, u->screen, 1, 3, 40, CYAN, BG, "%s  B L I T Z ", u->ascii ? ">>" : "↯");
    text(u, u->screen, 2, 3, 55, MUTED, BG, "DOWNLOAD MANAGER");
    fmt(u, u->screen, 1, u->cols - 27, 24, u->snapshot.queue_running ? GREEN : AMBER, BG,
        "%s  MANUAL %s", u->snapshot.queue_running ? (u->frame % 10 < 5 ? "*" : "+") : "o",
        u->snapshot.queue_running ? "RUNNING" : "STOPPED");
    size_t waiting = 0, completed = 0;
    double aggregate = 0;
    for (size_t i = 0; i < u->snapshot.count; i++) {
        db_status_t status = u->snapshot.records[i].status;
        waiting += status == DB_QUEUED || status == DB_PAUSED; completed += status == DB_COMPLETED;
    }
    for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++) aggregate += u->rates[i].speed;
    int card = (u->cols - 7) / 4;
    const char *labels[] = {"ACTIVE JOBS", "TRANSFER SPEED", "IN THE QUEUE", "COMPLETED"};
    char values[4][64], rate[48]; size_text((int64_t)aggregate, rate);
    snprintf(values[0], 64, "%zu / %d", u->snapshot.active, DOWNLOAD_ACTIVE_LIMIT);
    snprintf(values[1], 64, "%s/s", rate); snprintf(values[2], 64, "%zu waiting", waiting); snprintf(values[3], 64, "%zu files", completed);
    for (int i = 0; i < 4; i++) {
        int x = 2 + i * (card + 1);
        fill(u->screen, 4, x, 4, card, PANEL);
        text(u, u->screen, 4, x + 2, card - 4, MUTED, PANEL, labels[i]);
        text(u, u->screen, 6, x + 2, card - 4, i == 1 ? CYAN : WHITE, PANEL, values[i]);
    }
    int x = 3;
    for (int i = 0; i < TUI_FILTER_COUNT; i++) {
        char label[32]; snprintf(label, sizeof(label), " %s ", filters[i]); int w = (int)strlen(label);
        text(u, u->screen, 9, x, w, u->filter == (tui_filter_t)i ? BG : MUTED, u->filter == (tui_filter_t)i ? CYAN : BG, label);
        if (u->dialog == D_NONE) hit(u, 9, x, w, (uint32_t)(UI_FILTER_BASE + (uint32_t)i));
        x += w + 1;
    }
    draw_downloads(u);
    if (u->cols >= 110) {
        int dx = u->list_width + 3, dw = u->cols - dx - 2;
        box(u, u->screen, 10, dx, u->list_height, dw, "INSPECTOR");
        draw_details(u, u->screen, 10, dx, dw, u->list_height, 0);
        text(u, u->screen, u->rows - 5, dx + 2, dw - 4, MUTED, PANEL, "Enter to inspect full details");
    }
    const char *tag = update_available(client_data_directory(u->context));
    char available[96];
    snprintf(available, sizeof(available), "Blitz %s available. Press u to review the update.", tag);
    const char *notice = actions_monotonic_ms() < u->notice_until ? u->notice :
        *tag ? available : u->snapshot.queue_running ? "Manual queue is running. New downloads join this run." :
        u->snapshot.active ? "Downloads are running. The manual queue is stopped." : "Ready when you are. Add a URL, then start the manual queue.";
    text(u, u->screen, u->rows - 3, 3, u->cols - 6, actions_monotonic_ms() < u->notice_until ? u->notice_color : MUTED, BG, notice);
    db_record_t *current = selected(u);
    const downloader_progress_t *current_progress = current ? progress(u, current->id) : NULL;
    const char *pause_shortcut = current && (current->status == DB_PAUSED || (current_progress && current_progress->pause_requested)) ? "Space Resume" : "Space Pause";
    const char *shortcuts[] = {"n Add", "s Start", pause_shortcut, "x Cancel", "c Clear", u->cols < 110 ? ", Set" : ", Settings", "b Browser", u->cols < 110 ? "a Enable" : "a Enable action", u->cols < 110 ? "F8 Disable" : "F8 Disable action", "u Update", "? Help", "q Quit"};
    const uint32_t keys[] = {'n','s',' ','x','c',',','b','a',NCKEY_F08,'u','?','q'};
    x = 3;
    int shortcut_row = u->rows - 2;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        int w = (int)strlen(shortcuts[i]);
        if (x + w > u->cols - 2) { x = 3; shortcut_row = u->rows - 1; }
        text(u, u->screen, shortcut_row, x, w, CYAN, BG, shortcuts[i]);
        if (u->dialog == D_NONE || keys[i] == NCKEY_F08) hit(u, shortcut_row, x, w, keys[i]);
        x += w + (u->cols < 110 ? 1 : 2);
    }
    if (!u->reader) notcurses_cursor_disable(u->nc);
    draw_modal(u);
    // Countdown sits above the modal stack; F8 always routes before form input.
    if (u->snapshot.countdown_ms >= 0 || u->snapshot.enabled_action != SETTINGS_ACTION_NONE) {
        if (!u->banner) {
            ncplane_options opts = {.y = 0, .x = 0, .rows = 1, .cols = (unsigned)u->cols, .name = "blitz-power"};
            u->banner = ncplane_create(u->screen, &opts);
            if (!u->banner) return -1;
        }
        fill(u->banner, 0, 0, 1, u->cols, AMBER);
        if (u->snapshot.countdown_ms >= 0)
            fmt(u, u->banner, 0, 2, u->cols - 4, BG, AMBER, "%s in %" PRId64 "s  |  F8 DISABLE",
                settings_action_name(u->snapshot.enabled_action), (u->snapshot.countdown_ms + 999) / 1000);
        else fmt(u, u->banner, 0, 2, u->cols - 4, BG, AMBER, "%s ENABLED FOR THIS RUN  |  F8 DISABLE", settings_action_name(u->snapshot.enabled_action));
        ncplane_move_top(u->banner); hit(u, 0, 0, u->cols, NCKEY_F08);
    } else if (u->banner) { ncplane_destroy(u->banner); u->banner = NULL; }
    return notcurses_render(u->nc);
}

static void move_selection(ui_t *u, int direction) {
    if (!u->count) return;
    size_t at = selected_index(u);
    if (direction < 0 && at) at--; else if (direction > 0 && at + 1 < u->count) at++;
    u->selected = u->snapshot.records[u->visible[at]].id;
}

static void action_result(ui_t *u, int result, const downloader_error_t *error, const char *success) {
    notify_ui(u, result ? error->message : success, result ? RED : CYAN);
}

static int activate(ui_t *u, int focus) {
    downloader_error_t error = {0};
    u->dialog_error[0] = 0;
    if (u->dialog == D_RECOVERY || u->dialog == D_LINK) {
        if (u->dialog == D_RECOVERY && focus == 0) { close_dialog(u); return 0; }
        if (u->dialog == D_RECOVERY && focus == 1) return open_dialog(u, D_LINK);
        if (u->dialog == D_LINK && focus == 2) return open_dialog(u, D_RECOVERY);
        if (u->dialog == D_LINK && (!u->draft ||
            (strncmp(u->draft, "http://", 7) && strncmp(u->draft, "https://", 8)) || strpbrk(u->draft, " \t\r\n"))) {
            snprintf(u->dialog_error, sizeof(u->dialog_error), "Enter one HTTP or HTTPS replacement URL."); return 0;
        }
        downloader_recovery_request_t request = {u->recovery_record.id, u->recovery_record.issue_revision,
            u->dialog == D_LINK ? DOWNLOAD_RECOVERY_REPLACE : focus == 2 ? DOWNLOAD_RECOVERY_RESTART : DOWNLOAD_RECOVERY_CANCEL,
            u->dialog == D_LINK ? u->draft : NULL};
        if (client_resolve_issue(u->context, &request, &error) != 0) {
            snprintf(u->dialog_error, sizeof(u->dialog_error), "%s", error.message); return 0;
        }
        int canceled = request.choice == DOWNLOAD_RECOVERY_CANCEL;
        close_dialog(u);
        notify_ui(u, canceled ? "Download canceled. History and parts kept; press r to revisit." :
            "Recovery queued. The source will be verified before continuing. Press s if the queue is stopped.", AMBER);
    } else if (u->dialog == D_ADD) {
        if (focus == 3) { close_dialog(u); return 0; }
        char *url = file_string_copy(u->draft ? u->draft : "");
        if (!url) return -1;
        // Trim surrounding paste whitespace without changing the URL itself.
        size_t n = strlen(url); while (n && (url[n - 1] == ' ' || url[n - 1] == '\r' || url[n - 1] == '\n' || url[n - 1] == '\t')) url[--n] = 0;
        char *start = url; while (*start == ' ' || *start == '\t') start++;
        if ((strncmp(start, "http://", 7) && strncmp(start, "https://", 8)) ||
            strchr(start, '\n') || strchr(start, '\r') || strchr(start, '\t') || strchr(start, ' ')) {
            snprintf(u->dialog_error, sizeof(u->dialog_error), "Enter one HTTP or HTTPS URL, without spaces."); free(url); return 0;
        }
        uint64_t id;
        int result = client_add(u->context, start, &id, &error); free(url);
        if (result) { snprintf(u->dialog_error, sizeof(u->dialog_error), "%s", error.message); return 0; }
        close_dialog(u); u->selected = id; u->filter = TUI_ALL;
        if (focus == 2) action_result(u, client_start_queue(u->context, &error), &error, "Download added. Queue started.");
        else notify_ui(u, "Download added. Press s to start if the queue is stopped.", CYAN);
    } else if (u->dialog == D_SETTINGS) {
        if (focus == 4) { close_dialog(u); return 0; }
        if (focus == 5) return open_dialog(u, D_BROWSER);
        if (focus == 6) return open_dialog(u, D_SERVICE);
        if (focus == 1) {
            settings_t defaults = {0}; settings_error_t detail = {0};
            if (settings_defaults(&defaults, &detail)) { snprintf(u->dialog_error, sizeof(u->dialog_error), "%s", detail.message); return 0; }
            char *contents = file_string_copy(defaults.download_directory); settings_clear(&defaults);
            if (!contents) return -1;
            free(u->draft); u->draft = contents;
            u->input_cursor = strlen(contents); u->input_view = 0;
            return 0;
        }
        if (focus == 2) { u->settings.completion_action = (completion_action_t)((u->settings.completion_action + 1) % 4); return 0; }
        char *directory = file_string_copy(u->draft ? u->draft : ""); if (!directory) return -1;
        free(u->settings.download_directory); u->settings.download_directory = directory;
        if (client_update_settings(u->context, &u->settings, &error)) {
            snprintf(u->dialog_error, sizeof(u->dialog_error), "%s", error.message); return 0;
        }
        close_dialog(u); notify_ui(u, "Settings saved. New jobs use the effective directory. On-complete action disabled.", CYAN);
    } else if (u->dialog == D_BROWSER) {
        if (focus == 0) { u->browser = (browser_t)((u->browser + 1) % BROWSER_COUNT); u->browser_registered = 0; return 0; }
        if (focus == 3) { close_dialog(u); return 0; }
        if (focus == 1) {
            if (browser_setup_register(&u->browser_setup, u->browser, u->browser_setup.conflicting_queue, NULL, &error)) {
                snprintf(u->dialog_error, sizeof(u->dialog_error), "%s", error.message); return 0;
            }
            u->browser_registered = 1;
        }
        if (!u->browser_registered) snprintf(u->dialog_error, sizeof(u->dialog_error), "Choose Add extension to register the bridge first.");
        else if (browser_setup_launch(&u->browser_setup, u->browser, NULL, &error))
            snprintf(u->dialog_error, sizeof(u->dialog_error), "%s", error.message);
    } else if (u->dialog == D_SERVICE) {
        if (focus == 0) { if (u->service_unavailable) u->quitting = 1; else close_dialog(u); return 0; }
        snprintf(u->dialog_error, sizeof(u->dialog_error), "Finishing requests and saving checkpoints. Please wait...");
        draw(u);
        if (client_restart_service(u->context, &error)) {
            downloader_snapshot_t state = {0};
            u->service_unavailable = client_history(u->context, &state, NULL) != 0;
            downloader_snapshot_clear(&state);
            snprintf(u->dialog_error, sizeof(u->dialog_error), "%s", error.message);
        } else {
            u->service_unavailable = 0;
            memset(u->rates, 0, sizeof(u->rates));
            close_dialog(u);
            notify_ui(u, "Service updated. Active downloads are paused; press Space to resume the selected job.", CYAN);
        }
    } else if (u->dialog == D_QUIT) {
        if (focus == 1) u->quitting = 1; else close_dialog(u);
    } else if (u->dialog == D_ENABLE_ACTION) {
        if (focus == 0) close_dialog(u);
        else if (client_enable_on_complete_action(u->context, &error)) snprintf(u->dialog_error, sizeof(u->dialog_error), "%s", error.message);
        else { close_dialog(u); notify_ui(u, "On-complete action enabled for this run. F8 disables it everywhere.", AMBER); }
    } else close_dialog(u);
    return 0;
}

static int handle_input(ui_t *u, ncinput *in) {
    uint32_t key = in->id;
    if (in->evtype == NCTYPE_RELEASE) return 0;
    if (key == NCKEY_RESIZE) return reflow(u);
    if (key == NCKEY_F08) {
        downloader_error_t e = {0}; action_result(u, client_disable_on_complete_action(u->context, &e), &e, "On-complete action disabled."); return 0;
    }
    if (key == NCKEY_EOF || key == (uint32_t)-1) { u->quitting = 1; return 0; }
    if (key == NCKEY_BUTTON1) {
        for (size_t i = u->hit_count; i > 0; i--) {
            hit_t *h = &u->hits[i - 1];
            if (in->y == h->y && in->x >= h->x && in->x < h->x + h->w) {
                ncinput translated = {0}; translated.id = h->key; return handle_input(u, &translated);
            }
        }
        if (u->dialog != D_NONE) {
            if (u->reader && in->y == u->modal_y + 5 && in->x >= u->modal_x + 3 && in->x < u->modal_x + u->modal_w - 3) u->focus = 0;
            return 0;
        }
        if (in->y >= 11 && in->y < 10 + u->list_height - 1 && in->x >= 3 && in->x < u->list_width + 1) {
            size_t at = u->offset + (size_t)(in->y - 11) / 4;
            if (at < u->count) u->selected = u->snapshot.records[u->visible[at]].id;
        }
        return 0;
    }
    if (u->cols < 80 || u->rows < 24) {
        if (key == 'q' || (ncinput_ctrl_p(in) && key == 'c') || key == 3) {
            // No interactive confirmation fits here. A second q explicitly
            // confirms active-job shutdown; resizing restores normal dialogs.
            if (u->snapshot.active && !u->small_quit) u->small_quit = 1;
            else u->quitting = 1;
        }
        return 0;
    }
    if (u->dialog != D_NONE) {
        if (key >= (UI_BUTTON_BASE + 0) && key <= (UI_BUTTON_BASE + 6)) { u->focus = (int)(key - UI_BUTTON_BASE); return activate(u, u->focus); }
        if (key == NCKEY_ESC) { if (u->service_unavailable) u->quitting = 1; else close_dialog(u); return 0; }
        if (u->dialog == D_DETAILS) {
            if (key == NCKEY_ENTER || key == '\r' || key == '\n') close_dialog(u);
            else if (key == NCKEY_DOWN || key == 'j' || key == NCKEY_SCROLL_DOWN) { if (u->detail_scroll < 4096) u->detail_scroll++; }
            else if (key == NCKEY_UP || key == 'k' || key == NCKEY_SCROLL_UP) { if (u->detail_scroll) u->detail_scroll--; }
            return 0;
        }
        if (key == NCKEY_TAB) {
            int count = (u->dialog == D_ADD || u->dialog == D_RECOVERY || u->dialog == D_BROWSER) ? 4 : u->dialog == D_LINK ? 3 : u->dialog == D_SETTINGS ? (client_is_remote(u->context) ? 7 : 6) : u->dialog == D_QUIT || u->dialog == D_ENABLE_ACTION || u->dialog == D_SERVICE ? 2 : 1;
            u->focus = (u->focus + (ncinput_shift_p(in) ? count - 1 : 1)) % count; return 0;
        }
        if ((key == NCKEY_LEFT || key == NCKEY_RIGHT) && !u->reader && (u->dialog == D_QUIT || u->dialog == D_ENABLE_ACTION || u->dialog == D_SERVICE)) { u->focus = !u->focus; return 0; }
        if (key == NCKEY_ENTER || key == '\r' || key == '\n')
            return activate(u, u->reader && u->focus == 0 ? ((u->dialog == D_ADD || u->dialog == D_LINK) ? 1 : 3) : u->focus);
        if (u->dialog == D_ADD && ((ncinput_ctrl_p(in) && key == 's') || key == 19)) return activate(u, 2);
        if (u->reader && u->focus == 0) {
            // Single-line fields: pasted line breaks/control bytes cannot invoke
            // dashboard actions or accidentally submit multiple downloads.
            return edit_input(u, in);
        }
        if (key == ' ') return activate(u, u->focus);
        return 0;
    }
    if (key >= UI_FILTER_BASE && key < UI_FILTER_BASE + TUI_FILTER_COUNT) {
        u->filter = (tui_filter_t)(key - UI_FILTER_BASE); u->offset = 0;
        u->count = tui_filter_records(&u->snapshot, u->filter, u->visible, &u->selected); return 0;
    }
    if (key == NCKEY_DOWN || key == 'j' || key == NCKEY_SCROLL_DOWN) move_selection(u, 1);
    else if (key == NCKEY_UP || key == 'k' || key == NCKEY_SCROLL_UP) move_selection(u, -1);
    else if (key == NCKEY_TAB) {
        u->filter = (tui_filter_t)((u->filter + (ncinput_shift_p(in) ? TUI_FILTER_COUNT - 1 : 1)) % TUI_FILTER_COUNT); u->offset = 0;
        u->count = tui_filter_records(&u->snapshot, u->filter, u->visible, &u->selected);
    } else if (key == NCKEY_ENTER || key == '\r' || key == '\n') { if (selected(u)) return open_dialog(u, selected(u)->issue != DB_ISSUE_NONE ? D_RECOVERY : D_DETAILS); }
    else if (key == ' ') {
        // Holding Space must not repeatedly reverse a pending pause. Read the
        // latest scheduler state so rapid presses do not depend on UI refreshes.
        if (in->evtype == NCTYPE_REPEAT) return 0;
        db_record_t *r = selected(u);
        if (!r) notify_ui(u, "Select a download to pause / resume.", AMBER);
        else if (!client_supports_pause(u->context)) return open_dialog(u, D_SERVICE);
        else {
            downloader_error_t e = {0}; int paused = 0;
            int result = client_toggle_pause(u->context, r->id, &paused, &e);
            action_result(u, result, &e, paused ? "Pause requested. Current requests finish before checkpoints are saved." :
                          "Download resumed. Waiting for an available download slot.");
        }
    }
    else if (key == 'n') return open_dialog(u, D_ADD);
    else if (key == 'x') {
        if (in->evtype == NCTYPE_REPEAT) return 0;
        db_record_t *r = selected(u);
        if (!r) notify_ui(u, "Select a running, queued, or paused download to cancel.", AMBER);
        else if (!client_supports_cancel(u->context)) return open_dialog(u, D_SERVICE);
        else {
            downloader_error_t e = {0};
            action_result(u, client_cancel(u->context, r->id, &e), &e,
                "Download canceled. Transfers are stopping; history and completed checkpoints kept. Press r to retry.");
        }
    }
    else if (key == ',') return open_dialog(u, D_SETTINGS);
    else if (key == 'b') return open_dialog(u, D_BROWSER);
    else if (key == 'u') {
        if (!update_supported()) notify_ui(u, "Install the full Blitz release to enable updates.", AMBER);
        else if (!client_is_remote(u->context) && u->snapshot.active)
            notify_ui(u, "Pause standalone downloads before opening updates.", AMBER);
        else { u->review_update = 1; u->quitting = 1; }
    }
    else if (key == '?') return open_dialog(u, D_HELP);
    else if (key == 'a') return open_dialog(u, D_ENABLE_ACTION);
    else if (key == 'q' || key == 3 || (ncinput_ctrl_p(in) && key == 'c')) {
        if (u->snapshot.active) return open_dialog(u, D_QUIT); else u->quitting = 1;
    } else if (key == 'c') {
        downloader_error_t e = {0}; size_t cleared = 0;
        if (client_clear_completed(u->context, &cleared, &e) != 0) notify_ui(u, e.message, RED);
        else {
            char message[160];
            snprintf(message, sizeof(message), "Cleared %zu completed entries. Files kept. On-complete action disabled.", cleared);
            notify_ui(u, message, CYAN);
        }
    } else if (key == 's') {
        downloader_error_t e = {0}; action_result(u, client_start_queue(u->context, &e), &e, "Queue started. Downloads are on their way.");
    } else if (key == 'r') {
        db_record_t *r = selected(u);
        if (r && r->issue != DB_ISSUE_NONE) return open_dialog(u, D_RECOVERY);
        if (!r || (r->status != DB_PAUSED && r->status != DB_FAILED && r->status != DB_CANCELED)) notify_ui(u, "Select a paused, failed, or canceled download to retry / resume.", AMBER);
        else {
            downloader_error_t e = {0}; action_result(u, client_resume(u->context, r->id, &e), &e, "Download requeued. Press s if the queue is stopped.");
        }
    }
    return 0;
}

#if !defined(_WIN32) && !defined(BLITZ_VT)
// An initialization failure can leave late replies to terminal capability
// queries in stdin after Notcurses has restored canonical mode. Drain those
// briefly before handing input to the line-oriented console fallback.
static void restore_failed_init(const struct termios *saved) {
    struct termios raw = *saved;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0; raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
        uint64_t until = actions_monotonic_ms() + 200;
        for (;;) {
            uint64_t now = actions_monotonic_ms();
            if (now >= until) break;
            struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
            if (poll(&input, 1, (int)(until - now)) <= 0) break;
            char discarded[1024];
            if (read(STDIN_FILENO, discarded, sizeof(discarded)) <= 0) break;
        }
    }
    tcsetattr(STDIN_FILENO, TCSAFLUSH, saved);
}
#endif

int tui_run(blitz_client_t *context, downloader_error_t *error) {
    downloader_error_t local = {0}; if (!error) error = &local;
    if (!context) { snprintf(error->message, sizeof(error->message), "A downloader context is required."); return -2; }
    ui_t u = {0}; u.context = context;
#ifdef BLITZ_VT
    setlocale(LC_CTYPE, "");
    u.nc = vt_open();
    if (!u.nc) {
        snprintf(error->message, sizeof(error->message), "Unable to initialize terminal display");
        return -2;
    }
#else
    notcurses_options options = {.loglevel = NCLOGLEVEL_SILENT,
        .flags = NCOPTION_SUPPRESS_BANNERS | NCOPTION_NO_FONT_CHANGES | NCOPTION_NO_QUIT_SIGHANDLERS};
#ifndef _WIN32
    struct termios saved_terminal;
    int have_terminal = tcgetattr(STDIN_FILENO, &saved_terminal) == 0;
#else
    DWORD saved_mode = 0;
    HANDLE input_handle = GetStdHandle(STD_INPUT_HANDLE);
    int have_terminal = GetConsoleMode(input_handle, &saved_mode);
#endif
    u.nc = notcurses_core_init(&options, stdout);
    if (!u.nc) {
#ifndef _WIN32
        if (have_terminal) restore_failed_init(&saved_terminal);
#else
        if (have_terminal) {
            Sleep(200);
            FlushConsoleInputBuffer(input_handle);
            SetConsoleMode(input_handle, saved_mode);
        }
#endif
        snprintf(error->message, sizeof(error->message), "Unable to initialize Notcurses for this terminal");
        return -2;
    }
    u.ascii = !notcurses_canutf8(u.nc);
    notcurses_mice_enable(u.nc, NCMICE_BUTTON_EVENT);
#endif
    u.screen = notcurses_stdplane(u.nc);
    u.rows = (int)ncplane_dim_y(u.screen); u.cols = (int)ncplane_dim_x(u.screen);
    interrupted = 0;
    void (*old_int)(int) = signal(SIGINT, on_signal);
    void (*old_term)(int) = signal(SIGTERM, on_signal);
    notcurses_cursor_disable(u.nc);
    int result = 0;
    uint64_t next_refresh = 0;
    if (!client_supports_pause(context) && open_dialog(&u, D_SERVICE)) result = -1;
    while (!u.quitting && !result) {
        if (interrupted) { u.quitting = 1; break; }
        uint64_t now = actions_monotonic_ms();
        if (now >= next_refresh && !u.service_unavailable) {
            if (refresh(&u, error)) { result = -1; break; }
            u.frame++; next_refresh = now + 100;
        }
        // Rendering can observe a new geometry before its queued resize event.
        // Recheck the standard plane as well so no event ordering leaves stale
        // modal coordinates or an out-of-date responsive layout.
        if ((int)ncplane_dim_y(u.screen) != u.rows || (int)ncplane_dim_x(u.screen) != u.cols) {
            if (reflow(&u)) { snprintf(error->message, sizeof(error->message), "Unable to resize terminal interface."); result = -1; break; }
        }
        if (draw(&u)) { snprintf(error->message, sizeof(error->message), "Unable to render the terminal interface."); result = -1; break; }
        ncinput input = {0};
#ifdef BLITZ_VT
        input.id = vt_input(u.nc, &input, 100);
#else
        // notcurses_get expects an absolute CLOCK_MONOTONIC deadline.
        struct timespec deadline;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_nsec += 100000000;
        if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
        input.id = notcurses_get(u.nc, &deadline, &input);
#endif
        int input_failed = 0;
        // Bound an input burst so sustained mouse/key events cannot starve
        // progress refreshes, countdowns, or signal handling.
        for (unsigned batch = 0; input.id && batch < 256 && !u.quitting; batch++) {
            if (handle_input(&u, &input)) { input_failed = 1; break; }
            if (batch + 1 < 256) {
                memset(&input, 0, sizeof(input));
#ifdef BLITZ_VT
                input.id = vt_input(u.nc, &input, 0);
#else
                input.id = notcurses_get_nblock(u.nc, &input);
#endif
            }
        }
        if (input_failed) {
            snprintf(error->message, sizeof(error->message), "Unable to allocate terminal interface resources."); result = -1; break;
        }
    }
    if (result == 0 && !u.review_update) {
        close_dialog(&u);
        ncplane_erase(u.screen);
        text(&u, u.screen, u.rows / 2, 3, u.cols - 6, CYAN, BG, client_is_remote(u.context) ? "Detaching. Downloads continue in the background..." : "Saving your place. Finishing requests and checkpointing...");
        notcurses_render(u.nc);
    }
    close_dialog(&u);
    free(u.visible); downloader_snapshot_clear(&u.snapshot);
    signal(SIGINT, old_int); signal(SIGTERM, old_term);
    if (notcurses_stop(u.nc) && result == 0) {
        snprintf(error->message, sizeof(error->message), "Unable to restore terminal state."); result = -1;
    }
    if (!result && u.review_update) return TUI_UPDATE;
    return result;
}
