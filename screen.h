/* The terminal, drawn with ratatui: see screen/src/lib.rs. Only the screen thread may call these. */
#ifndef SCREEN_H
#define SCREEN_H
#include <stdbool.h>
#include <stddef.h>

/* an ink: one colour of the terminal's own theme, and any of the styles */
enum { TEXT, GOOD = 2, WARN = 3, ACCENT = 6, BOLD = 16, DIM = 32, REVERSE = 64, UNDERLINE = 128 };

/* keys that are no character */
enum { SCR_BTAB = 0x1000001, SCR_UP, SCR_DOWN, SCR_LEFT, SCR_RIGHT, SCR_HOME, SCR_END, SCR_PGUP, SCR_PGDN, SCR_DEL,
	SCR_RESIZE = 0x1000014, SCR_CLICK, SCR_WHEELUP, SCR_WHEELDOWN };

bool scr_open(void);
void scr_leave(void);                   /* the terminal is somebody else's until scr_back */
void scr_back(void);
void scr_redraw(void);
void scr_begin(int *lines, int *cols);  /* an empty frame of the size of the window */
void scr_end(void);                     /* shows it */
int scr_text(int y, int x, int w, const char *s, size_t n, unsigned ink);      /* returns the columns used */
int scr_width(const char *s, size_t n);
void scr_fill(int y, int x, int h, int w, unsigned ink);
void scr_box(int y, int x, int h, int w, const char *name, const char *note, unsigned ink);
void scr_shade(void);                   /* what is drawn so far steps back */
void scr_bar(int y, int x, int h, int top, int all);
void scr_cursor(int y, int x);
int scr_key(int *y, int *x);            /* a key that is waiting, or -1; where the mouse was */
#endif
