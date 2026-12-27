#ifndef _WIN32
#define _XOPEN_SOURCE 700
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>
#else
#include <windows.h>
#endif
#include "tui_vt.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t color;
    char glyph[16]; // Empty for the trailing cell of a wide glyph.
} cell_t;

struct notcurses {
    struct ncplane screen;
    cell_t *frame, *previous;
    int cy, cx, dirty, last_y, last_x;
#ifdef _WIN32
    HANDLE input, output;
    DWORD in_mode, out_mode;
    char output_bytes[4096];
    int used;
    WCHAR surrogate;
    int pressed[256];
#else
    struct termios saved;
#endif
};

int vt_encode(uint32_t c, unsigned char *out) {
    if (c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff))
        return 0;
    int n = c < 128 ? 1 : c < 2048 ? 2 : c < 65536 ? 3 : 4;
    for (int i = n - 1; i > 0; --i) {
        out[i] = 0x80 | (c & 63);
        c >>= 6;
    }
    out[0] = (unsigned char)(c | (n == 1 ? 0 : n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0));
    return n;
}

static int utf8_length(unsigned char first) {
    return first < 128 ? 1 : first < 194 ? 0 : first < 224 ? 2 : first < 240 ? 3 : first < 245 ? 4 : 0;
}

static int decode(const char *s, uint32_t *cp) {
    int n = utf8_length((unsigned char)*s);
    if (!n)
        return 0;
    uint32_t c = n == 1 ? (unsigned char)*s : *s & (0x7f >> n);
    for (int i = 1; i < n; ++i) {
        if ((s[i] & 0xc0) != 0x80)
            return 0;
        c = (c << 6) | (s[i] & 63);
    }
    if ((n == 3 && c < 2048) || (n == 4 && c < 65536) || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff))
        return 0;
    *cp = c;
    return n;
}

static int columns(uint32_t c) {
    if (c < 128)
        return 1;
#ifndef _WIN32
    int width = wcwidth((wchar_t)c);
    if (width >= 0)
        return width;
#endif
    if ((c >= 0x300 && c <= 0x36f) || (c >= 0xfe00 && c <= 0xfe0f) || c == 0x200d)
        return 0;
    return 1 + ((c >= 0x1100 && c <= 0x115f) || (c >= 0x2e80 && c <= 0xa4cf) ||
                (c >= 0xac00 && c <= 0xd7a3) || (c >= 0xf900 && c <= 0xfaff) ||
                (c >= 0xff01 && c <= 0xff60) || (c >= 0x1f300 && c <= 0x1faff) ||
                (c >= 0x20000 && c <= 0x3fffd));
}

int ncstrwidth(const char *s, int *valid, int *width) {
    int len = 0, w = 0;
    while (s[len]) {
        uint32_t cp;
        int n = decode(s + len, &cp);
        if (!n)
            return -1;
        w += columns(cp);
        len += n;
    }
    if (valid)
        *valid = len;
    if (width)
        *width = w;
    return w;
}

struct ncplane *notcurses_stdplane(struct notcurses *t) { return &t->screen; }
struct ncplane *ncplane_create(struct ncplane *parent, const ncplane_options *o) {
    if (o->x < 0 || o->y < 0 || o->x + (int)o->cols > parent->cols || o->y + (int)o->rows > parent->rows)
        return NULL;
    struct ncplane *p = calloc(1, sizeof(*p));
    if (p) {
        p->term = parent->term;
        p->y = parent->y + o->y;
        p->x = parent->x + o->x;
        p->rows = o->rows;
        p->cols = o->cols;
    }
    return p;
}

static cell_t *at(struct ncplane *p, int y, int x) {
    return &p->term->frame[(y + p->y) * p->term->screen.cols + x + p->x];
}

void ncplane_putchar_yx(struct ncplane *p, int y, int x, char c) {
    if (x >= 0 && y >= 0 && x < p->cols && y < p->rows)
        *at(p, y, x) = (cell_t){p->color, {c}};
}

void ncplane_erase(struct ncplane *p) {
    for (int y = 0; y < p->rows; y++)
        for (int x = 0; x < p->cols; x++)
            *at(p, y, x) = (cell_t){p->base, " "};
}

void ncplane_putstr_yx(struct ncplane *p, int y, int x, const char *s) {
    if (x < 0 || y < 0 || y >= p->rows)
        return;
    cell_t *last = NULL;
    while (*s) {
        uint32_t cp;
        int n = decode(s, &cp);
        if (!n)
            break;
        int width = columns(cp);
        if (x + width > p->cols)
            break;
        if (width) {
            last = at(p, y, x);
            *last = (cell_t){p->color, ""};
            if (width == 2)
                last[1] = (cell_t){0};
            x += width;
        }
        if (last && cp >= 32 && cp != 127) {
            size_t len = strlen(last->glyph);
            if (len + n < sizeof(last->glyph))
                memcpy(last->glyph + len, s, n);
        }
        s += n;
    }
}

void notcurses_cursor_enable(struct notcurses *t, int y, int x) {
    t->cy = y;
    t->cx = x;
}
void notcurses_cursor_disable(struct notcurses *t) { t->cy = -1; }

// On Windows the narrow CRT can reinterpret UTF-8 through the user's ANSI
// locale, even with CP_UTF8 selected. Write complete glyphs and VT sequences
// together through the Unicode console API, without changing the code page.
static int flush_output(struct notcurses *t) {
#ifdef _WIN32
    if (!t->used)
        return 0;
    WCHAR wide[sizeof(t->output_bytes)];
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, t->output_bytes, t->used,
                                    wide, (int)(sizeof(wide) / sizeof(*wide)));
    t->used = 0;
    if (!count)
        return -1;
    for (DWORD offset = 0; offset < (DWORD)count;) {
        DWORD written;
        if (!WriteConsoleW(t->output, wide + offset, (DWORD)count - offset, &written, NULL) || !written)
            return -1;
        offset += written;
    }
    return 0;
#else
    (void)t;
    return fflush(stdout);
#endif
}

static int emit(struct notcurses *t, const char *text) {
#ifdef _WIN32
    size_t length = strlen(text);
    if (length > sizeof(t->output_bytes))
        return -1;
    if (t->used + length > sizeof(t->output_bytes) && flush_output(t))
        return -1;
    memcpy(t->output_bytes + t->used, text, length);
    t->used += (int)length;
    return 0;
#else
    (void)t;
    return fputs(text, stdout) == EOF ? -1 : 0;
#endif
}

// Redraw only changed rows and hide the caret while painting.
int notcurses_render(struct notcurses *t) {
    int w = t->screen.cols, painting = 0;
    char sequence[80];
    for (int y = 0; y < t->screen.rows; y++) {
        cell_t *row = t->frame + y * w, *old = t->previous + y * w;
        if (!t->dirty && !memcmp(row, old, w * sizeof(*row)))
            continue;
        if (!painting++ && emit(t, "\033[?25l"))
            return -1;
        snprintf(sequence, sizeof(sequence), "\033[%d;1H", y + 1);
        if (emit(t, sequence))
            return -1;
        uint64_t color = UINT64_MAX;
        for (int x = 0; x < w; x++) {
            if (!row[x].glyph[0])
                continue;
            if (row[x].color != color) {
                color = row[x].color;
                unsigned f = (unsigned)(color >> 32), b = (unsigned)color;
                snprintf(sequence, sizeof(sequence), "\033[38;2;%u;%u;%u;48;2;%u;%u;%um",
                         f >> 16, (f >> 8) & 255, f & 255, b >> 16, (b >> 8) & 255, b & 255);
                if (emit(t, sequence))
                    return -1;
            }
            if (emit(t, row[x].glyph))
                return -1;
        }
        memcpy(old, row, w * sizeof(*row));
    }
    if (painting || t->cy != t->last_y || t->cx != t->last_x) {
        if (t->cy >= 0)
            snprintf(sequence, sizeof(sequence), "\033[%d;%dH\033[?25h", t->cy + 1, t->cx + 1);
        if (emit(t, t->cy >= 0 ? sequence : "\033[?25l"))
            return -1;
        t->last_x = t->cx;
        t->last_y = t->cy;
    }
    t->dirty = 0;
    return flush_output(t);
}

static int resize(struct notcurses *t) {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(t->output, &info))
        return -1;
    int h = info.srWindow.Bottom - info.srWindow.Top + 1, w = info.srWindow.Right - info.srWindow.Left + 1;
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws))
        return -1;
    int h = ws.ws_row, w = ws.ws_col;
#endif
    if (w == t->screen.cols && h == t->screen.rows && t->frame)
        return 0;
    if (h <= 0 || w <= 0 || (size_t)h * w > 2000000)
        return -1;
    cell_t *frame = calloc((size_t)h * w * 2, sizeof(*frame));
    if (!frame)
        return -1;
    free(t->frame);
    t->frame = frame;
    t->previous = frame + h * w;
    t->screen = (struct ncplane){t, 0, 0, h, w, 0, 0, 0};
    t->dirty = 1;
    return 1;
}

static int restore(struct notcurses *t) {
#ifdef _WIN32
    int ok = SetConsoleMode(t->input, t->in_mode);
    if (!SetConsoleMode(t->output, t->out_mode))
        ok = 0;
    return ok ? 0 : -1;
#else
    return tcsetattr(STDIN_FILENO, TCSANOW, &t->saved);
#endif
}

int notcurses_stop(struct notcurses *t) {
    int failed = emit(t, "\033[0m\033[?1006l\033[?1000l\033[?7h\033[?25h\033[?1049l") || flush_output(t);
    int result = restore(t);
    if (failed)
        result = -1;
    free(t->frame);
    free(t);
    return result;
}

struct notcurses *vt_open(void) {
    struct notcurses *t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
#ifdef _WIN32
    t->input = GetStdHandle(STD_INPUT_HANDLE);
    t->output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(t->input, &t->in_mode) || !GetConsoleMode(t->output, &t->out_mode))
        goto fail;
    if (!SetConsoleMode(t->output,
                        t->out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING) ||
        !SetConsoleMode(t->input, ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT | ENABLE_EXTENDED_FLAGS)) {
        restore(t);
        goto fail;
    }
#else
    if (tcgetattr(STDIN_FILENO, &t->saved))
        goto fail;
    struct termios mode = t->saved;
    mode.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
    mode.c_iflag &= ~(IXON | ICRNL);
    mode.c_cc[VMIN] = 1;
    mode.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &mode))
        goto fail;
#endif
    if (resize(t) < 0) {
        restore(t);
        goto fail;
    }
    if (emit(t, "\033[?1049h\033[?25l\033[?7l\033[?1000h\033[?1006h") || flush_output(t)) {
        notcurses_stop(t);
        return NULL;
    }
    return t;
fail:
    free(t);
    return NULL;
}

#ifdef _WIN32
static uint32_t read_event(struct notcurses *t, ncinput *e, int timeout) {
    INPUT_RECORD record;
    DWORD count;
    if (WaitForSingleObject(t->input, timeout) == WAIT_TIMEOUT)
        return 0;
    if (!ReadConsoleInputW(t->input, &record, 1, &count) || !count)
        return NCKEY_EOF;
    if (record.EventType == MOUSE_EVENT) {
        MOUSE_EVENT_RECORD m = record.Event.MouseEvent;
        if (m.dwEventFlags == MOUSE_WHEELED)
            return (SHORT)HIWORD(m.dwButtonState) > 0 ? NCKEY_SCROLL_UP : NCKEY_SCROLL_DOWN;
        if (m.dwEventFlags || !(m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED))
            return 0;
        CONSOLE_SCREEN_BUFFER_INFO info;
        if (!GetConsoleScreenBufferInfo(t->output, &info))
            return 0;
        e->x = m.dwMousePosition.X - info.srWindow.Left;
        e->y = m.dwMousePosition.Y - info.srWindow.Top;
        return NCKEY_BUTTON1;
    }
    if (record.EventType != KEY_EVENT)
        return 0;
    KEY_EVENT_RECORD k = record.Event.KeyEvent;
    unsigned vk = k.wVirtualKeyCode;
    if (vk && vk < 256) {
        if (t->pressed[vk])
            e->evtype = NCTYPE_REPEAT;
        t->pressed[vk] = k.bKeyDown;
    }
    if (!k.bKeyDown)
        return 0;
    e->shift = k.dwControlKeyState & SHIFT_PRESSED;
    e->ctrl = k.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED);
    e->alt = k.dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED);
    if (e->ctrl && e->alt && k.uChar.UnicodeChar)
        e->ctrl = e->alt = 0;
    switch (vk) {
    case VK_UP:
        return NCKEY_UP;
    case VK_DOWN:
        return NCKEY_DOWN;
    case VK_LEFT:
        return NCKEY_LEFT;
    case VK_RIGHT:
        return NCKEY_RIGHT;
    case VK_HOME:
        return NCKEY_HOME;
    case VK_END:
        return NCKEY_END;
    case VK_DELETE:
        return NCKEY_DEL;
    case VK_F8:
        return NCKEY_F08;
    case VK_TAB:
        return NCKEY_TAB;
    case VK_BACK:
        return NCKEY_BACKSPACE;
    case VK_RETURN:
        return NCKEY_ENTER;
    case VK_ESCAPE:
        return NCKEY_ESC;
    }
    WCHAR c = k.uChar.UnicodeChar, high = t->surrogate;
    t->surrogate = 0;
    if (c >= 0xd800 && c <= 0xdbff) {
        t->surrogate = c;
        return 0;
    }
    if (c >= 0xdc00 && c <= 0xdfff)
        return high ? 0x10000 + ((high - 0xd800) << 10) + c - 0xdc00 : 0;
    return c;
}
#else
static int read_byte(int timeout) {
    struct pollfd fd = {.fd = STDIN_FILENO, .events = POLLIN};
    if (poll(&fd, 1, timeout) <= 0)
        return -1;
    unsigned char c;
    return read(STDIN_FILENO, &c, 1) == 1 ? c : -2;
}

static uint32_t read_event(struct notcurses *t, ncinput *e, int timeout) {
    (void)t;
    int c = read_byte(timeout);
    if (c < 0)
        return c == -2 ? NCKEY_EOF : 0;
    if (c != 27) {
        if (c < 128)
            return c;
        char utf8[4] = {(char)c};
        int n = utf8_length((unsigned char)c);
        for (int i = 1; i < n; i++) {
            int b = read_byte(30);
            if (b < 0)
                return 0;
            utf8[i] = (char)b;
        }
        uint32_t cp;
        return decode(utf8, &cp) ? cp : 0;
    }
    int next = read_byte(25);
    if (next < 0)
        return NCKEY_ESC;
    if (next != '[' && next != 'O') {
        e->alt = 1;
        return next;
    }
    char seq[48] = {0};
    for (size_t i = 0; i < sizeof(seq) - 1; i++) {
        int b = read_byte(30);
        if (b < 0)
            return 0;
        seq[i] = (char)b;
        if (b >= 64 && b <= 126)
            break;
    }
    if (!strcmp(seq, "A"))
        return NCKEY_UP;
    if (!strcmp(seq, "B"))
        return NCKEY_DOWN;
    if (!strcmp(seq, "C"))
        return NCKEY_RIGHT;
    if (!strcmp(seq, "D"))
        return NCKEY_LEFT;
    if (!strcmp(seq, "H") || !strcmp(seq, "1~"))
        return NCKEY_HOME;
    if (!strcmp(seq, "F") || !strcmp(seq, "4~"))
        return NCKEY_END;
    if (!strcmp(seq, "3~"))
        return NCKEY_DEL;
    if (!strcmp(seq, "19~"))
        return NCKEY_F08;
    if (!strcmp(seq, "Z")) {
        e->shift = 1;
        return NCKEY_TAB;
    }
    int button, x, y;
    char end;
    if (sscanf(seq, "<%4d;%6d;%6d%c", &button, &x, &y, &end) == 4 && end == 'M') {
        e->x = x - 1;
        e->y = y - 1;
        if (button == 0)
            return NCKEY_BUTTON1;
        if (button == 64)
            return NCKEY_SCROLL_UP;
        if (button == 65)
            return NCKEY_SCROLL_DOWN;
    }
    return 0;
}
#endif

uint32_t vt_input(struct notcurses *t, ncinput *e, int timeout) {
    int change = resize(t);
    if (change)
        return change > 0 ? NCKEY_RESIZE : NCKEY_EOF;
    return read_event(t, e, timeout);
}
