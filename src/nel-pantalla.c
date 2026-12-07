// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: windows fit the screen again after it is rotated or changes resolution.
 *
 * Every output remembers its box in the layout from the last time all views were arranged (output->nel_caja).
 * When a view is arranged and its output has a different size now, the view keeps its relative position
 * (its centre at the same fraction of the screen), is shrunk to the usable area if it is too big (with its
 * decorations, never below the minimum the app asks for) and is pushed fully inside the usable area.
 * Only sizes count: a change of the usable area alone (the bar appears or hides) does not move anything.
 * labwc re-applies the geometry from before a layout change (view->last_layout_geometry) at every later
 * arrange; Nel WM remembers which output size it was for (view->nel_caja_layout) and fits it in too while the
 * screen is still rotated, so the window does not jump back half outside when the bar restarts.
 */
#include "nel-pantalla.h"
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>
#include "labwc.h"
#include "ssd.h"
#include "view.h"

#define HUECO 12	/* px left free at each side of a window that had to shrink */

static int
dentro(int pos, int largo, int min, int max)
{
	/* pos so that [pos, pos + largo] is inside [min, max]; if it does not fit, at min */
	if (pos + largo > max) {
		pos = max - largo;
	}
	return pos < min ? min : pos;
}

bool
nel_pantalla_encajar(struct view *view, const struct wlr_box *desde, struct wlr_box *geo)
{
	struct output *output = view->output;
	if (!output_is_usable(output) || wlr_box_empty(geo)) {
		return false;
	}
	struct wlr_box antes = desde ? *desde : output->nel_caja;
	struct wlr_box ahora;
	wlr_output_layout_get_box(view->server->output_layout, output->wlr_output, &ahora);
	if (wlr_box_empty(&antes) || wlr_box_empty(&ahora)
			|| (antes.width == ahora.width && antes.height == ahora.height)) {
		return false;
	}

	struct wlr_box util = output_usable_area_in_layout_coords(output);
	struct border m = ssd_get_margin(view->ssd);
	struct view_size_hints hints = view_get_size_hints(view);
	int max_w = util.width - m.left - m.right;
	int max_h = util.height - m.top - m.bottom;
	if (geo->width > max_w) {
		max_w -= 2 * HUECO;
	}
	if (geo->height > max_h) {
		max_h -= 2 * HUECO;
	}

	int w = geo->width > max_w ? max_w : geo->width;
	int h = geo->height > max_h ? max_h : geo->height;
	if (w < hints.min_width) {
		w = hints.min_width;
	}
	if (h < hints.min_height) {
		h = hints.min_height;
	}

	/* the centre at the same fraction of the screen as before */
	double fx = (geo->x + geo->width / 2.0 - antes.x) / antes.width;
	double fy = (geo->y + geo->height / 2.0 - antes.y) / antes.height;
	fx = fx < 0 ? 0 : fx > 1 ? 1 : fx;
	fy = fy < 0 ? 0 : fy > 1 ? 1 : fy;
	int x = ahora.x + (int)(fx * ahora.width) - w / 2;
	int y = ahora.y + (int)(fy * ahora.height) - h / 2;

	int hx = w + m.left + m.right < util.width ? HUECO : 0;
	int hy = h + m.top + m.bottom < util.height ? HUECO : 0;
	if (w + m.left + m.right + 2 * hx > util.width) {
		hx = 0;
	}
	if (h + m.top + m.bottom + 2 * hy > util.height) {
		hy = 0;
	}
	x = dentro(x, w + m.right + hx, util.x + m.left + hx, util.x + util.width);
	y = dentro(y, h + m.bottom + hy, util.y + m.top + hy, util.y + util.height);

	wlr_log(WLR_DEBUG, "nel-pantalla: %dx%d -> %dx%d: ventana %d,%d %dx%d -> %d,%d %dx%d",
		antes.width, antes.height, ahora.width, ahora.height,
		geo->x, geo->y, geo->width, geo->height, x, y, w, h);
	bool cambia = x != geo->x || y != geo->y || w != geo->width || h != geo->height;
	*geo = (struct wlr_box){x, y, w, h};
	return cambia;
}

void
nel_pantalla_recordar(struct server *server)
{
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output_is_usable(output)) {
			wlr_output_layout_get_box(server->output_layout, output->wlr_output, &output->nel_caja);
		}
	}
}
