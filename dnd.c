/* $OpenBSD$ */

/*
 * Copyright (c) 2026 jless
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Kitty drag and drop protocol (OSC 72) multiplexing.
 *
 * The outer terminal sees a single program, so tmux registers on behalf of the
 * visible panes and routes each event to one pane: by position for moves,
 * drops and drag gestures, and by the state of the current drag or drop for
 * everything else. Panes are stored as ID + 1 so that zero means none.
 */

#include <sys/types.h>

#include <stdlib.h>
#include <string.h>

#include "tmux.h"

#define DND_PREFIX "\033]72;"
#define DND_PREFIX_LEN 5

/* Largest sequence accepted from the terminal. */
#define DND_LIMIT (1024 * 1024)

/* Metadata of one sequence. */
struct dnd_meta {
	char	t;		/* 0 for a continuation chunk */
	int	x;
	int	y;
	int	X;
	int	Y;
	int	i;
	int	has_o;
};

static void
dnd_parse_meta(const char *s, size_t len, struct dnd_meta *dm)
{
	const char	*end = s + len, *next;
	long		 n;

	memset(dm, 0, sizeof *dm);
	while (s < end) {
		next = memchr(s, ':', end - s);
		if (next == NULL)
			next = end;
		if (next - s >= 3 && s[1] == '=') {
			n = strtol(s + 2, NULL, 10);
			switch (s[0]) {
			case 't':
				dm->t = s[2];
				break;
			case 'x':
				dm->x = n;
				break;
			case 'y':
				dm->y = n;
				break;
			case 'X':
				dm->X = n;
				break;
			case 'Y':
				dm->Y = n;
				break;
			case 'i':
				dm->i = n;
				break;
			case 'o':
				dm->has_o = 1;
				break;
			}
		}
		s = next + 1;
	}
}

static struct window_pane *
dnd_find_pane(u_int id)
{
	if (id == 0)
		return (NULL);
	return (window_pane_find_by_id(id - 1));
}

/* Send a sequence to the outer terminal. */
static void
dnd_to_terminal(struct client *c, const char *meta, size_t metalen,
    const char *payload, size_t len)
{
	struct tty	*tty = &c->tty;

	if (~tty->flags & TTY_STARTED)
		return;
	/* Dropping part of a transfer would corrupt it. */
	tty->flags |= TTY_NOBLOCK;

	tty_puts(tty, DND_PREFIX);
	tty_putn(tty, meta, metalen, 0);
	if (payload != NULL) {
		tty_puts(tty, ";");
		tty_putn(tty, payload, len, 0);
	}
	tty_puts(tty, "\033\\");
}

/*
 * Send a sequence to a pane. The i key belongs to the pane's own registration,
 * so replace any the terminal sent.
 */
/*
 * Copy metadata without the i key, moving the position keys so that they are
 * relative to the cell at (left, top).
 */
static char *
dnd_rewrite(struct client *c, const char *meta, size_t metalen, int left,
    int top)
{
	char	*copy, *p, *tmp = NULL, *out, *joined;
	int	 n, offset;

	copy = xstrndup(meta, metalen);
	out = xstrdup("");
	for (p = strtok_r(copy, ":", &tmp); p != NULL;
	    p = strtok_r(NULL, ":", &tmp)) {
		if (strncmp(p, "i=", 2) == 0)
			continue;
		offset = 0;
		if (c == NULL)
			/* Positions are not being moved. */;
		else if (strncmp(p, "x=", 2) == 0)
			offset = left;
		else if (strncmp(p, "y=", 2) == 0)
			offset = top;
		else if (strncmp(p, "X=", 2) == 0)
			offset = left * (int)c->tty.xpixel;
		else if (strncmp(p, "Y=", 2) == 0)
			offset = top * (int)c->tty.ypixel;
		if (offset != 0) {
			n = strtol(p + 2, NULL, 10) - offset;
			xasprintf(&joined, "%s%s%c=%d", out,
			    *out == '\0' ? "" : ":", p[0], n < 0 ? 0 : n);
		} else {
			xasprintf(&joined, "%s%s%s", out,
			    *out == '\0' ? "" : ":", p);
		}
		free(out);
		out = joined;
	}
	free(copy);
	return (out);
}

static void
dnd_to_pane(struct window_pane *wp, const char *meta, size_t metalen,
    const char *payload, size_t len)
{
	struct evbuffer	*evb;
	char		*clean;

	if (wp == NULL || wp->event == NULL || wp->fd == -1)
		return;
	if ((evb = evbuffer_new()) == NULL)
		fatalx("out of memory");

	clean = dnd_rewrite(NULL, meta, metalen, 0, 0);
	evbuffer_add_printf(evb, DND_PREFIX "%s", clean);
	if (wp->dnd_i != 0) {
		evbuffer_add_printf(evb, "%si=%d", *clean == '\0' ? "" : ":",
		    wp->dnd_i);
	}
	free(clean);
	if (payload != NULL) {
		evbuffer_add(evb, ";", 1);
		evbuffer_add(evb, payload, len);
	}
	evbuffer_add(evb, "\033\\", 2);

	bufferevent_write(wp->event, EVBUFFER_DATA(evb), EVBUFFER_LENGTH(evb));
	evbuffer_free(evb);
}

static void
dnd_replace(char **dst, const char *src, size_t len)
{
	free(*dst);
	if (src == NULL)
		*dst = NULL;
	else
		*dst = xstrndup(src, len);
}

/*
 * Work out what the client's terminal should currently be registered for,
 * from the visible panes of its current window, and tell it if that changed.
 */
void
dnd_client_sync(struct client *c)
{
	struct window_pane	*wp, *drop = NULL, *drag = NULL;
	char			*want_drop = NULL, *want_drag = NULL, *tmp;
	const char		*id;

	if (c->session == NULL || c->session->curw == NULL)
		return;
	if ((c->flags & (CLIENT_CONTROL|CLIENT_READONLY)) ||
	    (~c->tty.flags & TTY_STARTED))
		return;

	/* Prefer the active pane, so its MIME types come first. */
	wp = c->session->curw->window->active;
	if (wp != NULL && wp->dnd_drop != NULL && window_pane_is_visible(wp))
		drop = wp;
	if (wp != NULL && wp->dnd_drag != NULL && window_pane_is_visible(wp))
		drag = wp;
	TAILQ_FOREACH(wp, &c->session->curw->window->panes, entry) {
		if (!window_pane_is_visible(wp))
			continue;
		if (drop == NULL && wp->dnd_drop != NULL)
			drop = wp;
		if (drag == NULL && wp->dnd_drag != NULL)
			drag = wp;
	}

	if (drop != NULL) {
		id = drop->dnd_drop_id != NULL ? drop->dnd_drop_id : "";
		xasprintf(&want_drop, "%s\n%s", drop->dnd_drop, id);
	}
	if (drag != NULL)
		want_drag = xstrdup(drag->dnd_drag);

	if (want_drop == NULL && c->dnd_sent_drop != NULL)
		dnd_to_terminal(c, "t=A", 3, NULL, 0);
	else if (want_drop != NULL && (c->dnd_sent_drop == NULL ||
	    strcmp(want_drop, c->dnd_sent_drop) != 0)) {
		dnd_to_terminal(c, "t=a", 3, drop->dnd_drop,
		    strlen(drop->dnd_drop));
		if (drop->dnd_drop_id != NULL) {
			dnd_to_terminal(c, "t=a:x=1", 7, drop->dnd_drop_id,
			    strlen(drop->dnd_drop_id));
		}
	}

	if (want_drag == NULL && c->dnd_sent_drag != NULL)
		dnd_to_terminal(c, "t=o:x=2", 7, NULL, 0);
	else if (want_drag != NULL && (c->dnd_sent_drag == NULL ||
	    strcmp(want_drag, c->dnd_sent_drag) != 0)) {
		dnd_to_terminal(c, "t=o:x=1", 7, want_drag,
		    strlen(want_drag));
	}

	tmp = c->dnd_sent_drop;
	c->dnd_sent_drop = want_drop;
	free(tmp);
	tmp = c->dnd_sent_drag;
	c->dnd_sent_drag = want_drag;
	free(tmp);
}

/* The terminal is going away or being released: withdraw everything. */
void
dnd_client_stop(struct client *c)
{
	if (c->dnd_sent_drop != NULL)
		tty_raw(&c->tty, DND_PREFIX "t=A\033\\");
	if (c->dnd_sent_drag != NULL)
		tty_raw(&c->tty, DND_PREFIX "t=o:x=2\033\\");
	dnd_client_free(c);
}

void
dnd_client_free(struct client *c)
{
	dnd_replace(&c->dnd_sent_drop, NULL, 0);
	dnd_replace(&c->dnd_sent_drag, NULL, 0);
	dnd_replace(&c->dnd_mimes, NULL, 0);
	c->dnd_hover = c->dnd_target = c->dnd_source = c->dnd_last = 0;
}

/* Forget a pane's registration and abort anything it was doing. */
void
dnd_pane_reset(struct window_pane *wp)
{
	struct client	*c;
	u_int		 id = wp->id + 1;

	TAILQ_FOREACH(c, &clients, entry) {
		if (c->dnd_source == id) {
			dnd_to_terminal(c, "t=E:y=-1", 8, NULL, 0);
			c->dnd_source = 0;
		}
		if (c->dnd_target == id) {
			dnd_to_terminal(c, "t=r:o=0", 7, NULL, 0);
			c->dnd_target = 0;
		}
		if (c->dnd_hover == id) {
			dnd_to_terminal(c, "t=m:o=0", 7, NULL, 0);
			c->dnd_hover = 0;
		}
		if (c->dnd_last == id)
			c->dnd_last = 0;
	}

	dnd_replace(&wp->dnd_drop, NULL, 0);
	dnd_replace(&wp->dnd_drop_id, NULL, 0);
	dnd_replace(&wp->dnd_drag, NULL, 0);
	wp->dnd_i = 0;
	wp->dnd_out = 0;
}

/* Find the client whose current drag or drop belongs to this pane. */
static struct client *
dnd_find_client(struct window_pane *wp, int drag)
{
	struct client	*c;
	u_int		 id = wp->id + 1;

	TAILQ_FOREACH(c, &clients, entry) {
		if (drag && c->dnd_source == id)
			return (c);
		if (!drag && (c->dnd_target == id || c->dnd_hover == id))
			return (c);
	}
	return (NULL);
}

/* Handle OSC 72 from a pane. s is everything after "72;". */
void
dnd_from_pane(struct window_pane *wp, const char *s)
{
	struct dnd_meta	 dm;
	struct client	*c;
	const char	*payload;
	char		*out;
	size_t		 metalen;
	int		 drag;

	payload = strchr(s, ';');
	if (payload != NULL) {
		metalen = payload - s;
		payload++;
	} else
		metalen = strlen(s);
	dnd_parse_meta(s, metalen, &dm);

	switch (dm.t) {
	case 'a':
		wp->dnd_i = dm.i;
		if (dm.x == 1) {
			dnd_replace(&wp->dnd_drop_id, payload,
			    payload == NULL ? 0 : strlen(payload));
		}
		if (dm.x == 1 && wp->dnd_drop != NULL)
			return;
		dnd_replace(&wp->dnd_drop,
		    dm.x == 1 || payload == NULL ? "" : payload,
		    dm.x == 1 || payload == NULL ? 0 : strlen(payload));
		return;
	case 'A':
		dnd_replace(&wp->dnd_drop, NULL, 0);
		dnd_replace(&wp->dnd_drop_id, NULL, 0);
		return;
	case 'o':
		if (dm.x == 1) {
			wp->dnd_i = dm.i;
			dnd_replace(&wp->dnd_drag,
			    payload == NULL ? "" : payload,
			    payload == NULL ? 0 : strlen(payload));
			return;
		}
		if (dm.x == 2) {
			dnd_replace(&wp->dnd_drag, NULL, 0);
			return;
		}
		if (!dm.has_o)
			return;
		drag = 1;
		break;
	case 'p':
	case 'P':
	case 'e':
	case 'E':
	case 'k':
		drag = 1;
		break;
	case 'm':
	case 'r':
		drag = 0;
		break;
	case 0:
		/* A continuation goes the same way as the chunk before it. */
		drag = wp->dnd_out;
		break;
	default:
		return;
	}
	wp->dnd_out = drag;

	if ((c = dnd_find_client(wp, drag)) == NULL)
		return;
	/* The terminal is not given i, routing does not depend on it. */
	out = dnd_rewrite(NULL, s, metalen, 0, 0);
	dnd_to_terminal(c, out, strlen(out), payload,
	    payload == NULL ? 0 : strlen(payload));
	free(out);

	/* A finished drop is no longer owned by anyone. */
	if (dm.t == 'r' && dm.has_o)
		c->dnd_target = c->dnd_hover = 0;
}

/*
 * Find the pane under a terminal cell. On success, set the cell position of
 * the pane's top left corner relative to the terminal.
 */
static struct window_pane *
dnd_pane_at(struct client *c, int x, int y, int *left, int *top)
{
	struct window_pane	*wp;
	u_int			 ox, oy, sx, sy, lines = 0;
	int			 wx, wy;

	if (c->session == NULL || x < 0 || y < 0)
		return (NULL);
	if (status_at_line(c) == 0)
		lines = status_line_size(c);
	if (y < (int)lines)
		return (NULL);
	tty_window_offset(&c->tty, &ox, &oy, &sx, &sy);
	if (x >= (int)sx || y - (int)lines >= (int)sy)
		return (NULL);
	wx = x + ox;
	wy = y - lines + oy;

	wp = window_get_active_at(c->session->curw->window, wx, wy);
	if (wp == NULL || wx < wp->xoff || wx >= wp->xoff + (int)wp->sx ||
	    wy < wp->yoff || wy >= wp->yoff + (int)wp->sy)
		return (NULL);

	*left = wp->xoff - (int)ox;
	*top = wp->yoff - (int)oy + (int)lines;
	return (wp);
}

/* The drag is no longer over the hovered pane. */
static void
dnd_leave(struct client *c)
{
	if (c->dnd_hover == 0)
		return;
	dnd_to_pane(dnd_find_pane(c->dnd_hover), "t=m:x=-1:y=-1", 13, NULL, 0);
	c->dnd_hover = 0;
}

/* A move (t=m) or a drop (t=M). */
static void
dnd_move(struct client *c, struct dnd_meta *dm, const char *meta,
    size_t metalen, const char *payload, size_t len)
{
	struct window_pane	*wp = NULL;
	char			*out;
	int			 left = 0, top = 0, entered;

	if (payload != NULL && len != 0)
		dnd_replace(&c->dnd_mimes, payload, len);

	if (dm->x != -1 || dm->y != -1)
		wp = dnd_pane_at(c, dm->x, dm->y, &left, &top);
	if (wp != NULL && wp->dnd_drop == NULL)
		wp = NULL;

	if (wp == NULL) {
		dnd_leave(c);
		c->dnd_last = 0;
		if (dm->t == 'M')
			dnd_to_terminal(c, "t=r:o=0", 7, NULL, 0);
		else if (dm->x != -1)
			dnd_to_terminal(c, "t=m:o=0", 7, NULL, 0);
		return;
	}

	entered = (c->dnd_hover != wp->id + 1);
	if (entered) {
		if (c->dnd_hover != 0) {
			dnd_leave(c);
			/* Reject until the new pane says otherwise. */
			dnd_to_terminal(c, "t=m:o=0", 7, NULL, 0);
		}
		/* The list is only sent when it changes, so repeat it. */
		if ((payload == NULL || len == 0) && c->dnd_mimes != NULL) {
			payload = c->dnd_mimes;
			len = strlen(payload);
		}
	}

	out = dnd_rewrite(c, meta, metalen, left, top);
	dnd_to_pane(wp, out, strlen(out), payload, len);
	free(out);

	c->dnd_last = wp->id + 1;
	if (dm->t == 'M') {
		c->dnd_target = wp->id + 1;
		c->dnd_hover = 0;
	} else
		c->dnd_hover = wp->id + 1;
}

/* Handle a complete sequence from the outer terminal. */
static void
dnd_from_terminal(struct client *c, const char *meta, size_t metalen,
    const char *payload, size_t len)
{
	struct window_pane	*wp;
	struct dnd_meta		 dm;
	char			*out;
	int			 left, top;
	u_int			 id;

	dnd_parse_meta(meta, metalen, &dm);
	switch (dm.t) {
	case 'm':
	case 'M':
		dnd_move(c, &dm, meta, metalen, payload, len);
		return;
	case 'o':
		wp = dnd_pane_at(c, dm.x, dm.y, &left, &top);
		if (wp == NULL || wp->dnd_drag == NULL)
			return;
		c->dnd_source = c->dnd_last = wp->id + 1;
		out = dnd_rewrite(c, meta, metalen, left, top);
		dnd_to_pane(wp, out, strlen(out), payload, len);
		free(out);
		return;
	case 'r':
	case 'R':
		id = c->dnd_target;
		break;
	case 'e':
	case 'E':
	case 'k':
		id = c->dnd_source;
		break;
	case 0:
		id = c->dnd_last;
		break;
	default:
		return;
	}
	c->dnd_last = id;
	dnd_to_pane(dnd_find_pane(id), meta, metalen, payload, len);
}

/*
 * Parse OSC 72 from the terminal. Returns 0 for success, -1 for failure, 1 for
 * partial.
 */
int
dnd_tty_key(struct tty *tty, const char *buf, size_t len, size_t *size,
    int apply)
{
	const char	*s, *payload;
	size_t		 i, end, term = 0, metalen;

	*size = 0;
	for (i = 0; i < DND_PREFIX_LEN; i++) {
		if (i == len)
			return (1);
		if (buf[i] != DND_PREFIX[i])
			return (-1);
	}

	for (end = DND_PREFIX_LEN; end < len; end++) {
		if (buf[end] == '\007') {
			term = 1;
			break;
		}
		if (buf[end] == '\033') {
			if (end + 1 == len)
				return (1);
			if (buf[end + 1] != '\\')
				return (-1);
			term = 2;
			break;
		}
	}
	if (term == 0)
		return (len < DND_LIMIT ? 1 : -1);
	*size = end + term;
	if (!apply)
		return (0);

	s = buf + DND_PREFIX_LEN;
	end -= DND_PREFIX_LEN;
	payload = memchr(s, ';', end);
	if (payload != NULL) {
		metalen = payload - s;
		payload++;
		dnd_from_terminal(tty->client, s, metalen, payload,
		    end - metalen - 1);
	} else
		dnd_from_terminal(tty->client, s, end, NULL, 0);
	return (0);
}
