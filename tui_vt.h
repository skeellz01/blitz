// Built-in VT backend for the subset of plane and input operations used by tui.c.
// The dashboard paints back to front, so planes can be clipped views of one frame.
#ifndef BLITZ_TUI_VT_H
#define BLITZ_TUI_VT_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

enum { NCTYPE_PRESS, NCTYPE_RELEASE, NCTYPE_REPEAT };
enum {
    NCKEY_ESC = 27,
    NCKEY_TAB = 9,
    NCKEY_ENTER = 13,
    NCKEY_BACKSPACE = 8,
    NCKEY_UP = 0x110000,
    NCKEY_DOWN,
    NCKEY_LEFT,
    NCKEY_RIGHT,
    NCKEY_HOME,
    NCKEY_END,
    NCKEY_DEL,
    NCKEY_F08,
    NCKEY_SCROLL_DOWN,
    NCKEY_SCROLL_UP,
    NCKEY_BUTTON1,
    NCKEY_RESIZE,
    NCKEY_EOF
};
typedef struct {
    uint32_t id;
    int evtype, y, x, ctrl, alt, shift;
} ncinput;
static inline int ncinput_ctrl_p(const ncinput *e) { return e->ctrl; }
static inline int ncinput_alt_p(const ncinput *e) { return e->alt; }
static inline int ncinput_shift_p(const ncinput *e) { return e->shift; }
typedef struct {
    int y, x;
    unsigned rows, cols;
    const char *name;
} ncplane_options;
struct ncplane {
    struct notcurses *term;
    int y, x, rows, cols;
    unsigned cursor;
    uint64_t color, base;
};
struct notcurses *vt_open(void);
struct ncplane *notcurses_stdplane(struct notcurses *t);
int notcurses_stop(struct notcurses *t);
int notcurses_render(struct notcurses *t);
uint32_t vt_input(struct notcurses *t, ncinput *event, int timeout);
void notcurses_cursor_enable(struct notcurses *t, int y, int x);
void notcurses_cursor_disable(struct notcurses *t);
int ncstrwidth(const char *s, int *valid, int *width);
int vt_encode(uint32_t cp, unsigned char *out);
struct ncplane *ncplane_create(struct ncplane *parent, const ncplane_options *opts);
void ncplane_erase(struct ncplane *p);
void ncplane_putstr_yx(struct ncplane *p, int y, int x, const char *s);
void ncplane_putchar_yx(struct ncplane *p, int y, int x, char c);
static inline void ncplane_move_top(struct ncplane *p) { (void)p; }
static inline void ncplane_destroy(struct ncplane *p) { free(p); }
static inline int ncplane_dim_y(struct ncplane *p) { return p->rows; }
static inline int ncplane_dim_x(struct ncplane *p) { return p->cols; }
static inline void ncplane_abs_yx(struct ncplane *p, int *y, int *x) {
    *y = p->y;
    *x = p->x;
}
static inline void ncplane_set_channels(struct ncplane *p, uint64_t color) { p->color = color; }
static inline void ncplane_set_base(struct ncplane *p, const char *s, int style, uint64_t color) {
    (void)s;
    (void)style;
    p->base = color;
}
static inline void ncplane_cursor_move_yx(struct ncplane *p, unsigned y, unsigned x) {
    (void)y;
    p->cursor = x;
}
static inline void ncplane_cursor_yx(struct ncplane *p, unsigned *y, unsigned *x) {
    *y = 0;
    *x = p->cursor;
}
static inline void ncplane_putegc(struct ncplane *p, const char *s, void *unused) {
    (void)unused;
    ncplane_putstr_yx(p, 0, p->cursor, s);
    p->cursor += ncstrwidth(s, NULL, NULL);
}
#endif
