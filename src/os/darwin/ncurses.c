#define _GNU_SOURCE
#include "os/darwin/libsystem.h"
#include "core/base/endian.h"
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define NC_WIN_VA_BASE (C64_DARWIN_DATA_BASE + UINT64_C(0x8e00))

enum {
	NC_MAX_WINS = 32u,
	NC_MAX_PAIRS = 64u,
	NC_A_STANDOUT = 0x00010000u,
	NC_A_UNDERLINE = 0x00020000u,
	NC_A_REVERSE = 0x00040000u,
	NC_A_BOLD = 0x00200000u,
	NC_KEY_DOWN = 0402,
	NC_KEY_UP = 0403,
	NC_KEY_LEFT = 0404,
	NC_KEY_RIGHT = 0405
};

typedef struct {
	uint32_t ch;
	uint32_t attr;
} nc_cell;

typedef struct {
	bool used;
	int y;
	int x;
	int h;
	int w;
	int cy;
	int cx;
	uint32_t attr;
	uint32_t bkgd;
	int timeout_ms;
	bool keypad;
	nc_cell *cells;
} nc_win;

typedef struct {
	int16_t fg;
	int16_t bg;
} nc_pair;

typedef struct {
	bool active;
	bool tty_saved;
	struct termios orig_tio;
	int lines;
	int cols;
	bool color_on;
	bool default_colors;
	nc_pair pairs[NC_MAX_PAIRS];
	nc_win wins[NC_MAX_WINS];
} nc_state;

static nc_state *nc_get(c64_darwin_process *p, bool create) {
	if (!p->ncurses && create)
		p->ncurses = calloc(1u, sizeof(nc_state));
	return (nc_state *)p->ncurses;
}

static uint64_t nc_win_va(int slot) {
	return NC_WIN_VA_BASE + (uint64_t)slot * 16u;
}

static int nc_win_slot(uint64_t va) {
	if (va < NC_WIN_VA_BASE || (va - NC_WIN_VA_BASE) % 16u != 0)
		return -1;
	uint64_t idx = (va - NC_WIN_VA_BASE) / 16u;
	return idx < NC_MAX_WINS ? (int)idx : -1;
}

static void nc_write_globals(c64_darwin_process *p, const nc_state *st) {
	uint8_t raw[8];
	c64_store_le32(raw, (uint32_t)st->lines);
	(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_NC_LINES, raw, 4u, nullptr);
	c64_store_le32(raw, (uint32_t)st->cols);
	(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_NC_COLS, raw, 4u, nullptr);
	c64_store_le64(raw, nc_win_va(0));
	(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_NC_STDSCR, raw, 8u, nullptr);
}

static void nc_win_clear(nc_win *win) {
	if (!win || !win->cells)
		return;
	uint32_t bgch = (win->bkgd & 0xffu) ? (win->bkgd & 0xffu) : (uint32_t)' ';
	uint32_t bgattr = win->bkgd & ~0xffu;
	size_t n = (size_t)win->h * (size_t)win->w;
	for (size_t i = 0; i < n; ++i)
		win->cells[i] = (nc_cell){.ch = bgch, .attr = bgattr};
	win->cy = 0;
	win->cx = 0;
}

static bool nc_win_resize_buf(nc_win *win, int h, int w) {
	if (h < 1)
		h = 1;
	if (w < 1)
		w = 1;
	if (h > 256)
		h = 256;
	if (w > 512)
		w = 512;
	nc_cell *nc = calloc((size_t)h * (size_t)w, sizeof(*nc));
	if (!nc)
		return false;
	free(win->cells);
	win->cells = nc;
	win->h = h;
	win->w = w;
	nc_win_clear(win);
	return true;
}

static void nc_query_size(int *out_lines, int *out_cols) {
	struct winsize ws = {0};
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
		*out_lines = ws.ws_row;
		*out_cols = ws.ws_col;
	} else {
		*out_lines = 24;
		*out_cols = 80;
	}
}

static void nc_enter_tty(c64_darwin_process *p, nc_state *st) {
	if (!p->config.desktop)
		return;
	if (!st->tty_saved && isatty(STDIN_FILENO)) {
		if (tcgetattr(STDIN_FILENO, &st->orig_tio) == 0) {
			st->tty_saved = true;
			struct termios raw = st->orig_tio;
			raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
			raw.c_cc[VMIN] = 1;
			raw.c_cc[VTIME] = 0;
			(void)tcsetattr(STDIN_FILENO, TCSANOW, &raw);
		}
	}
	if (!st->active) {
		st->active = true;
		const char *seq = "\033[?1049h\033[2J\033[H";
		(void)c64_darwin_write_std(p, 1u, seq, strlen(seq));
	}
}

static void nc_leave_tty(c64_darwin_process *p, nc_state *st) {
	if (st->active) {
		st->active = false;
		const char *seq = "\033[0m\033[?25h\033[?1049l";
		(void)c64_darwin_write_std(p, 1u, seq, strlen(seq));
	}
	if (st->tty_saved) {
		(void)tcsetattr(STDIN_FILENO, TCSANOW, &st->orig_tio);
		st->tty_saved = false;
	}
}

void c64_darwin_ncurses_destroy(c64_darwin_process *p) {
	nc_state *st = (nc_state *)p->ncurses;
	if (!st)
		return;
	nc_leave_tty(p, st);
	for (size_t i = 0; i < NC_MAX_WINS; ++i)
		free(st->wins[i].cells);
	free(st);
	p->ncurses = nullptr;
}

static void nc_put_cell(nc_win *win, uint32_t ch_with_attr) {
	if (!win || !win->cells)
		return;
	uint32_t ch = ch_with_attr & 0xffu;
	uint32_t attr = (ch_with_attr & ~0xffu) | win->attr | (win->bkgd & ~0xffu);
	if (ch == '\n') {
		win->cx = 0;
		if (win->cy + 1 < win->h)
			++win->cy;
		return;
	}
	if (ch == '\r') {
		win->cx = 0;
		return;
	}
	if (win->cy >= 0 && win->cy < win->h && win->cx >= 0 && win->cx < win->w)
		win->cells[(size_t)win->cy * (size_t)win->w + (size_t)win->cx] = (nc_cell){ch, attr};
	++win->cx;
	if (win->cx >= win->w) {
		win->cx = 0;
		if (win->cy + 1 < win->h)
			++win->cy;
	}
}

static void nc_refresh_win(c64_darwin_process *p, nc_state *st, nc_win *win) {
	if (!win || !win->cells)
		return;
	size_t cap = (size_t)win->h * (size_t)win->w * 20u + 256u;
	char *buf = malloc(cap);
	if (!buf)
		return;
	size_t len = 0;
	uint32_t last_attr = UINT32_MAX;
	for (int row = 0; row < win->h; ++row) {
		int sy = win->y + row;
		if (sy < 0 || sy >= st->lines)
			continue;
		int sx = win->x < 0 ? 0 : win->x;
		if (sx >= st->cols)
			continue;
		len += (size_t)snprintf(buf + len, cap - len, "\033[%d;%dH", sy + 1, sx + 1);
		for (int col = 0; col < win->w; ++col) {
			if (win->x + col < 0 || win->x + col >= st->cols)
				continue;
			nc_cell cell = win->cells[(size_t)row * (size_t)win->w + (size_t)col];
			if (cell.attr != last_attr) {
				last_attr = cell.attr;
				len += (size_t)snprintf(buf + len, cap - len, "\033[0");
				if (cell.attr & NC_A_BOLD)
					len += (size_t)snprintf(buf + len, cap - len, ";1");
				if (cell.attr & NC_A_UNDERLINE)
					len += (size_t)snprintf(buf + len, cap - len, ";4");
				if (cell.attr & (NC_A_REVERSE | NC_A_STANDOUT))
					len += (size_t)snprintf(buf + len, cap - len, ";7");
				unsigned pair = (cell.attr >> 8) & 0xffu;
				if (st->color_on && pair > 0 && pair < NC_MAX_PAIRS) {
					int16_t fg = st->pairs[pair].fg;
					int16_t bg = st->pairs[pair].bg;
					if (fg >= 0 && fg <= 7)
						len += (size_t)snprintf(buf + len, cap - len, ";%d", 30 + fg);
					if (bg >= 0 && bg <= 7)
						len += (size_t)snprintf(buf + len, cap - len, ";%d", 40 + bg);
				}
				buf[len++] = 'm';
			}
			char c = (cell.ch >= 0x20u && cell.ch < 0x7fu) ? (char)cell.ch : ' ';
			if (len + 4u < cap)
				buf[len++] = c;
		}
	}
	if (len + 8u < cap)
		len += (size_t)snprintf(buf + len, cap - len, "\033[0m");
	(void)c64_darwin_write_std(p, 1u, buf, len);
	free(buf);
}

static int nc_read_key(const nc_win *win) {
	int timeout = win ? win->timeout_ms : -1;
	struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
	int r = poll(&pfd, 1u, timeout);
	if (r <= 0 || !(pfd.revents & POLLIN))
		return -1;
	unsigned char ch = 0;
	if (read(STDIN_FILENO, &ch, 1u) != 1)
		return -1;
	if (ch == 0x1bu && win && win->keypad) {
		struct pollfd p2 = {.fd = STDIN_FILENO, .events = POLLIN};
		if (poll(&p2, 1u, 15) > 0) {
			unsigned char seq[2] = {0};
			if (read(STDIN_FILENO, &seq[0], 1u) == 1 && seq[0] == '[' &&
				poll(&p2, 1u, 15) > 0 && read(STDIN_FILENO, &seq[1], 1u) == 1) {
				if (seq[1] == 'A')
					return NC_KEY_UP;
				if (seq[1] == 'B')
					return NC_KEY_DOWN;
				if (seq[1] == 'C')
					return NC_KEY_RIGHT;
				if (seq[1] == 'D')
					return NC_KEY_LEFT;
			}
		}
	}
	return (int)ch;
}

bool c64_darwin_ncurses_call(c64_darwin_process *p, uint16_t sym_id) {
	c64_guest_context *c = &p->engine->context;
	nc_state *st = nc_get(p, true);
	if (!st) {
		c->x[0] = 0u;
		return true;
	}
	switch (sym_id) {
	case DSYM_NC_INITSCR:
	case DSYM_NC_NEWTERM: {
		nc_query_size(&st->lines, &st->cols);
		st->wins[0].used = true;
		st->wins[0].y = 0;
		st->wins[0].x = 0;
		st->wins[0].timeout_ms = -1;
		(void)nc_win_resize_buf(&st->wins[0], st->lines, st->cols);
		nc_enter_tty(p, st);
		nc_write_globals(p, st);
		c->x[0] = nc_win_va(0);
		return true;
	}
	case DSYM_NC_ENDWIN:
		nc_leave_tty(p, st);
		c->x[0] = 0u;
		return true;
	case DSYM_NC_SET_TERM:
		c->x[0] = c->x[0];
		return true;
	case DSYM_NC_DELSCREEN:
		return true;
	case DSYM_NC_NEWWIN:
	case DSYM_NC_NEWPAD: {
		int h = (int)(int32_t)c->x[0];
		int w = (int)(int32_t)c->x[1];
		int y = sym_id == DSYM_NC_NEWWIN ? (int)(int32_t)c->x[2] : 0;
		int x = sym_id == DSYM_NC_NEWWIN ? (int)(int32_t)c->x[3] : 0;
		if (h <= 0)
			h = st->lines > 0 ? st->lines : 24;
		if (w <= 0)
			w = st->cols > 0 ? st->cols : 80;
		int slot = -1;
		for (int i = 1; i < (int)NC_MAX_WINS; ++i) {
			if (!st->wins[i].used) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			c->x[0] = 0u;
			return true;
		}
		st->wins[slot] = (nc_win){.used = true, .y = y, .x = x, .timeout_ms = -1};
		if (!nc_win_resize_buf(&st->wins[slot], h, w)) {
			st->wins[slot].used = false;
			c->x[0] = 0u;
			return true;
		}
		c->x[0] = nc_win_va(slot);
		return true;
	}
	case DSYM_NC_DELWIN: {
		int slot = nc_win_slot(c->x[0]);
		if (slot > 0 && st->wins[slot].used) {
			free(st->wins[slot].cells);
			st->wins[slot] = (nc_win){0};
		}
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_MVWIN: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used) {
			st->wins[slot].y = (int)(int32_t)c->x[1];
			st->wins[slot].x = (int)(int32_t)c->x[2];
			c->x[0] = 0u;
		} else {
			c->x[0] = (uint64_t)(int64_t)-1;
		}
		return true;
	}
	case DSYM_NC_WRESIZE: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used) {
			(void)nc_win_resize_buf(&st->wins[slot], (int)(int32_t)c->x[1], (int)(int32_t)c->x[2]);
			c->x[0] = 0u;
		} else {
			c->x[0] = (uint64_t)(int64_t)-1;
		}
		return true;
	}
	case DSYM_NC_RESIZETERM: {
		st->lines = (int)(int32_t)c->x[0];
		st->cols = (int)(int32_t)c->x[1];
		if (st->wins[0].used)
			(void)nc_win_resize_buf(&st->wins[0], st->lines, st->cols);
		nc_write_globals(p, st);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_CURS_SET: {
		int vis = (int)(int32_t)c->x[0];
		const char *seq = vis == 0 ? "\033[?25l" : "\033[?25h";
		if (p->config.desktop)
			(void)c64_darwin_write_std(p, 1u, seq, strlen(seq));
		c->x[0] = 1u;
		return true;
	}
	case DSYM_NC_NODELAY: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			st->wins[slot].timeout_ms = c->x[1] ? 0 : -1;
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WTIMEOUT: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			st->wins[slot].timeout_ms = (int)(int32_t)c->x[1];
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_KEYPAD: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			st->wins[slot].keypad = c->x[1] != 0;
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_START_COLOR:
		st->color_on = true;
		c->x[0] = 0u;
		return true;
	case DSYM_NC_HAS_COLORS:
		c->x[0] = 1u;
		return true;
	case DSYM_NC_USE_DEFAULT_COLORS:
		st->default_colors = true;
		c->x[0] = 0u;
		return true;
	case DSYM_NC_INIT_PAIR: {
		int pair = (int)(int16_t)c->x[0];
		if (pair > 0 && pair < (int)NC_MAX_PAIRS) {
			st->pairs[pair].fg = (int16_t)c->x[1];
			st->pairs[pair].bg = (int16_t)c->x[2];
		}
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WATTR_ON: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			st->wins[slot].attr |= (uint32_t)c->x[1];
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WATTR_OFF: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			st->wins[slot].attr &= ~(uint32_t)c->x[1];
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WATTRSET: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			st->wins[slot].attr = (uint32_t)c->x[1];
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WBKGDSET: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			st->wins[slot].bkgd = (uint32_t)c->x[1];
		return true;
	}
	case DSYM_NC_WMOVE: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used) {
			st->wins[slot].cy = (int)(int32_t)c->x[1];
			st->wins[slot].cx = (int)(int32_t)c->x[2];
			c->x[0] = 0u;
		} else {
			c->x[0] = (uint64_t)(int64_t)-1;
		}
		return true;
	}
	case DSYM_NC_WADDCH: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			nc_put_cell(&st->wins[slot], (uint32_t)c->x[1]);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WADDNSTR: {
		int slot = nc_win_slot(c->x[0]);
		int limit = (int)(int32_t)c->x[2];
		char *s = c64_darwin_read_cstr(p->vm, c->x[1], 65536u);
		if (slot >= 0 && st->wins[slot].used && s) {
			for (size_t i = 0; s[i] && (limit < 0 || (int)i < limit); ++i)
				nc_put_cell(&st->wins[slot], (uint8_t)s[i]);
		}
		free(s);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_MVWPRINTW: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used) {
			st->wins[slot].cy = (int)(int32_t)c->x[1];
			st->wins[slot].cx = (int)(int32_t)c->x[2];
			char *out = nullptr;
			size_t len = 0;
			if (c64_darwin_vsnprintf_guest(p, &out, &len, c->x[3], c->sp) >= 0 && out) {
				for (size_t i = 0; i < len; ++i)
					nc_put_cell(&st->wins[slot], (uint8_t)out[i]);
			}
			free(out);
		}
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WCLEAR:
	case DSYM_NC_WERASE: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			nc_win_clear(&st->wins[slot]);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WBORDER: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used) {
			nc_win *w = &st->wins[slot];
			uint32_t ls = (c->x[1] & 0xffu) ? (uint32_t)(c->x[1] & 0xffu) : '|';
			uint32_t rs = (c->x[2] & 0xffu) ? (uint32_t)(c->x[2] & 0xffu) : '|';
			uint32_t ts = (c->x[3] & 0xffu) ? (uint32_t)(c->x[3] & 0xffu) : '-';
			uint32_t bs = (c->x[4] & 0xffu) ? (uint32_t)(c->x[4] & 0xffu) : '-';
			uint32_t tl = (c->x[5] & 0xffu) ? (uint32_t)(c->x[5] & 0xffu) : '+';
			uint32_t tr = (c->x[6] & 0xffu) ? (uint32_t)(c->x[6] & 0xffu) : '+';
			uint32_t bl = (c->x[7] & 0xffu) ? (uint32_t)(c->x[7] & 0xffu) : '+';
			uint32_t br = '+';
			uint32_t at = w->attr | (w->bkgd & ~0xffu);
			for (int x = 1; x < w->w - 1; ++x) {
				w->cells[x] = (nc_cell){ts, at};
				w->cells[(size_t)(w->h - 1) * (size_t)w->w + (size_t)x] = (nc_cell){bs, at};
			}
			for (int y = 1; y < w->h - 1; ++y) {
				w->cells[(size_t)y * (size_t)w->w] = (nc_cell){ls, at};
				w->cells[(size_t)y * (size_t)w->w + (size_t)(w->w - 1)] = (nc_cell){rs, at};
			}
			w->cells[0] = (nc_cell){tl, at};
			w->cells[w->w - 1] = (nc_cell){tr, at};
			w->cells[(size_t)(w->h - 1) * (size_t)w->w] = (nc_cell){bl, at};
			w->cells[(size_t)(w->h - 1) * (size_t)w->w + (size_t)(w->w - 1)] = (nc_cell){br, at};
		}
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_COPYWIN: {
		int sslot = nc_win_slot(c->x[0]);
		int dslot = nc_win_slot(c->x[1]);
		int sminr = (int)(int32_t)c->x[2], sminc = (int)(int32_t)c->x[3];
		int dminr = (int)(int32_t)c->x[4], dminc = (int)(int32_t)c->x[5];
		int dmaxr = (int)(int32_t)c->x[6], dmaxc = (int)(int32_t)c->x[7];
		if (sslot >= 0 && dslot >= 0 && st->wins[sslot].used && st->wins[dslot].used) {
			nc_win *sw = &st->wins[sslot];
			nc_win *dw = &st->wins[dslot];
			for (int dr = dminr, sr = sminr; dr <= dmaxr && dr < dw->h && sr < sw->h; ++dr, ++sr) {
				if (dr < 0 || sr < 0)
					continue;
				for (int dc = dminc, sc = sminc; dc <= dmaxc && dc < dw->w && sc < sw->w; ++dc, ++sc) {
					if (dc < 0 || sc < 0)
						continue;
					dw->cells[(size_t)dr * (size_t)dw->w + (size_t)dc] =
						sw->cells[(size_t)sr * (size_t)sw->w + (size_t)sc];
				}
			}
		}
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WREFRESH:
	case DSYM_NC_REDRAWWIN: {
		int slot = nc_win_slot(c->x[0]);
		if (slot >= 0 && st->wins[slot].used)
			nc_refresh_win(p, st, &st->wins[slot]);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_WGETCH: {
		int slot = nc_win_slot(c->x[0]);
		int k = (slot >= 0 && st->wins[slot].used && p->config.desktop)
					? nc_read_key(&st->wins[slot])
					: -1;
		c->x[0] = (uint64_t)(int64_t)k;
		return true;
	}
	case DSYM_NC_NAPMS: {
		int ms = (int)(int32_t)c->x[0];
		if (ms > 0) {
			struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
			(void)nanosleep(&ts, nullptr);
		}
		c->x[0] = 0u;
		return true;
	}
	case DSYM_NC_CBREAK:
	case DSYM_NC_NOECHO:
	case DSYM_NC_NONL:
	case DSYM_NC_LEAVEOK:
	case DSYM_NC_CLEAROK:
	case DSYM_NC_SAVETTY:
	case DSYM_NC_RESETTY:
		c->x[0] = 0u;
		return true;
	default:
		return false;
	}
}
