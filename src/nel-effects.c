// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: efectos visuales sobre SceneFX.
 *
 * Esquinas: con decoración del servidor (barra de título de Nel) la barra ya trae
 * las esquinas superiores redondeadas (theme cornerRadius); aquí se redondean las
 * inferiores del contenido con el mismo radio. Sin barra de título pero con SSD,
 * las cuatro. Las ventanas con decoración propia (CSD: GTK4, Firefox…) no se tocan:
 * traen sus propias esquinas y sombras.
 */
#include <scenefx/types/wlr_scene.h>
#include "config/rcxml.h"
#include "nel-effects.h"
#include "view.h"

int
nel_shadow_level(void)
{
	if (rc.nel_shadows >= 0) {
		return rc.nel_shadows;
	}
	return rc.shadows_enabled ? 1 : 0;
}

bool
nel_view_rounded(struct view *view)
{
	if (!view || view->fullscreen || rc.corner_radius <= 0) {
		return false;
	}
	/* en mosaico, cuadradas (como labwc); maximizadas, según <nel><roundMaximized> */
	if (view_is_tiled(view)) {
		return false;
	}
	if (view->maximized == VIEW_AXIS_BOTH && !rc.nel_round_maximized) {
		return false;
	}
	return true;
}

struct corners_ctx {
	int width, height, radius;
	bool titlebar;	/* la barra de título ya redondea las de arriba */
};

static void
round_buffer(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
	struct corners_ctx *c = data;
	enum corner_location loc = CORNER_LOCATION_NONE;

	if (c->radius > 0) {
		int w = buffer->dst_width;
		int h = buffer->dst_height;
		if (w <= 0 && buffer->buffer) {
			w = buffer->buffer->width;
		}
		if (h <= 0 && buffer->buffer) {
			h = buffer->buffer->height;
		}
		/* solo las esquinas que tocan las de la ventana (tolerancia 1 px) */
		bool left = sx <= 1;
		bool right = sx + w >= c->width - 1;
		bool top = sy <= 1;
		bool bottom = sy + h >= c->height - 1;
		if (bottom && left) {
			loc |= CORNER_LOCATION_BOTTOM_LEFT;
		}
		if (bottom && right) {
			loc |= CORNER_LOCATION_BOTTOM_RIGHT;
		}
		if (!c->titlebar && top && left) {
			loc |= CORNER_LOCATION_TOP_LEFT;
		}
		if (!c->titlebar && top && right) {
			loc |= CORNER_LOCATION_TOP_RIGHT;
		}
	}
	wlr_scene_buffer_set_corner_radius(buffer,
		loc != CORNER_LOCATION_NONE ? c->radius : 0, loc);
}

void
nel_view_update_corners(struct view *view)
{
	if (!view || !view->content_tree) {
		return;
	}
	struct corners_ctx c = {
		.width = view->current.width,
		.height = view->current.height,
		.radius = 0,
		.titlebar = view->ssd_enabled && !view->ssd_titlebar_hidden,
	};
	if (view->ssd_enabled && nel_view_rounded(view)) {
		c.radius = rc.corner_radius;
	}
	wlr_scene_node_for_each_buffer(&view->content_tree->node, round_buffer, &c);
}
