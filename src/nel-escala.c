// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: cambiar el tamaño de una ventana EN PROPORCIÓN, sin ir a las esquinas (acción ResizeScale).
 *
 *   100 % = el máximo: la caja más grande con la proporción de la ventana que cabe en el 90 % del área útil
 *           de su pantalla (sin la barra ni el dock).
 *    40 % = el mínimo (del máximo). Nunca por debajo del mínimo que declara la app ni más grande que la pantalla.
 *
 * La ventana crece y encoge desde su centro y se empuja para no salirse del área útil. La proporción se toma al
 * empezar y se conserva mientras nadie más cambie el tamaño (así los redondeos no la deforman paso a paso).
 * Los cambios se agrupan: como mucho uno cada 16 ms (la rueda del ratón manda muchos seguidos).
 * Fuera: maximizadas, pantalla completa, diálogos y ventanas de tamaño fijo.
 */
#include "nel-escala.h"
#include <math.h>
#include <stdlib.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include "config/rcxml.h"
#include "labwc.h"
#include "nel-modos.h"
#include "ssd.h"
#include "view.h"

#define NEL_ESCALA_MAX 0.90		/* el 100 % = el 90 % del área útil */
#define NEL_ESCALA_MIN 40.0		/* el mínimo, en % del máximo */
#define NEL_ESCALA_PAUSA_MS 16

static struct {
	struct server *server;
	struct wl_event_source *timer;
	struct view *view;		/* cambio pendiente */
	double objetivo;
} E;

bool
nel_escala_puede(struct view *view)
{
	return view && view->mapped && view->output && output_is_usable(view->output)
		&& !view->fullscreen && view->maximized == VIEW_AXIS_NONE
		&& !view_contains_window_type(view, NET_WM_WINDOW_TYPE_DIALOG);
}

/* la caja VISIBLE (con decoración) que tiene o va a tener la ventana */
static struct wlr_box
visible(struct view *view, struct border b)
{
	return (struct wlr_box){ view->pending.x - b.left, view->pending.y - b.top,
		view->pending.width + b.left + b.right, view->pending.height + b.top + b.bottom };
}

/*
 * ¿Sigue la ventana con el tamaño que le pusimos? Las apps pueden ajustarlo un poco (foot, xterm… a su rejilla
 * de caracteres; otras a sus mínimos): se acepta una diferencia pequeña. Si no, alguien la cambió por otra vía.
 */
static bool
es_nuestro(struct view *view)
{
	int an = view->nel_escala.ancho, al = view->nel_escala.alto;
	if (view->nel_escala.aspecto <= 0 || an <= 0 || al <= 0) {
		return false;
	}
	int tol_an = an * 3 / 100 > 24 ? an * 3 / 100 : 24;
	int tol_al = al * 3 / 100 > 24 ? al * 3 / 100 : 24;
	return abs(view->pending.width - an) <= tol_an && abs(view->pending.height - al) <= tol_al;
}

/* proporción ancho/alto: la guardada si el tamaño sigue siendo el que pusimos; si no, la de ahora */
static double
aspecto(struct view *view, struct wlr_box vis)
{
	if (es_nuestro(view)) {
		return view->nel_escala.aspecto;
	}
	view->nel_escala.aspecto = vis.height > 0 ? (double)vis.width / vis.height : 1.0;
	return view->nel_escala.aspecto;
}

/* ancho visible del 100 % para esta proporción */
static double
ancho_max(struct wlr_box util, double a)
{
	double w = util.width * NEL_ESCALA_MAX;
	double h = util.height * NEL_ESCALA_MAX;
	return w / h > a ? h * a : w;
}

double
nel_escala_porcentaje(struct view *view)
{
	if (!nel_escala_puede(view)) {
		return 0;
	}
	if (es_nuestro(view) && view->nel_escala.pct > 0) {
		return view->nel_escala.pct;
	}
	struct border b = ssd_thickness(view);
	struct wlr_box vis = visible(view, b);
	struct wlr_box util = output_usable_area_in_layout_coords(view->output);
	double max = ancho_max(util, aspecto(view, vis));
	return max > 0 ? vis.width * 100.0 / max : 0;
}

static void
aplicar(struct view *view, double pct)
{
	if (!nel_escala_puede(view)) {
		return;
	}
	struct border b = ssd_thickness(view);
	struct wlr_box vis = visible(view, b);
	struct wlr_box util = output_usable_area_in_layout_coords(view->output);
	double a = aspecto(view, vis);
	pct = fmax(NEL_ESCALA_MIN, fmin(100.0, pct));
	/* el margen de siempre (<core><gap>) alrededor, para que no quede pegada al borde */
	struct wlr_box caja = util;
	if (rc.gap > 0 && util.width > 4 * rc.gap && util.height > 4 * rc.gap) {
		caja = (struct wlr_box){ util.x + rc.gap, util.y + rc.gap,
			util.width - 2 * rc.gap, util.height - 2 * rc.gap };
	}

	double W = ancho_max(util, a) * pct / 100.0;
	double H = W / a;
	/* contenido = visible − decoración; nunca por debajo del mínimo de la app */
	struct view_size_hints h = view_get_size_hints(view);
	int cw = (int)lround(W) - b.left - b.right;
	int ch = (int)lround(H) - b.top - b.bottom;
	if (cw < h.min_width) {
		cw = h.min_width;
	}
	if (ch < h.min_height) {
		ch = h.min_height;
	}
	/* ni más grande que el área útil */
	int vw = cw + b.left + b.right, vh = ch + b.top + b.bottom;
	if (vw > caja.width) {
		cw -= vw - caja.width;
		vw = caja.width;
	}
	if (vh > caja.height) {
		ch -= vh - caja.height;
		vh = caja.height;
	}
	if (cw < 1 || ch < 1) {
		return;
	}
	/* desde el centro, y dentro del área útil */
	int x = vis.x + vis.width / 2 - vw / 2;
	int y = vis.y + vis.height / 2 - vh / 2;
	x = x + vw > caja.x + caja.width ? caja.x + caja.width - vw : x;
	y = y + vh > caja.y + caja.height ? caja.y + caja.height - vh : y;
	x = x < caja.x ? caja.x : x;
	y = y < caja.y ? caja.y : y;

	if (view->shaded) {
		view_set_shade(view, false);
	}
	if (view->tiled != VIEW_EDGE_INVALID || view->tiled_region) {
		view_set_untiled(view);
	}
	view_move_resize(view, (struct wlr_box){ x + b.left, y + b.top, cw, ch });
	view->nel_escala.ancho = cw;
	view->nel_escala.alto = ch;
	view->nel_escala.pct = pct;
	nel_modos_arrastrada(view);	/* en un modo que coloca ventanas, se queda como la deja el usuario */
	wlr_log(WLR_DEBUG, "nel-escala: %.0f %% → %dx%d", pct, cw, ch);
}

static int
tick(void *data)
{
	(void)data;
	struct view *v = E.view;
	E.view = NULL;
	if (v) {
		aplicar(v, E.objetivo);
	}
	return 0;
}

void
nel_escala_a(struct view *view, double pct)
{
	if (!nel_escala_puede(view)) {
		return;
	}
	if (E.view && E.view != view) {
		aplicar(E.view, E.objetivo);	/* otra ventana tenía un cambio pendiente: va ya */
		E.view = NULL;
	}
	bool libre = E.view == NULL;
	E.view = view;
	E.objetivo = pct;
	if (libre && E.timer) {
		wl_event_source_timer_update(E.timer, NEL_ESCALA_PAUSA_MS);
	} else if (!E.timer) {
		tick(NULL);
	}
}

void
nel_escala_paso(struct view *view, int delta)
{
	if (!nel_escala_puede(view) || delta == 0) {
		return;
	}
	/* si hay un cambio pendiente, se suma a él (rueda rápida) */
	double pct = E.view == view ? E.objetivo : nel_escala_porcentaje(view);
	double paso = abs(delta);
	/* encajar en la rejilla del paso: 63 % + 5 → 65 %, 63 % − 5 → 60 % */
	double base = delta > 0 ? floor(pct / paso + 1e-6) : ceil(pct / paso - 1e-6);
	double nuevo = (base + (delta > 0 ? 1 : -1)) * paso;
	nel_escala_a(view, fmax(NEL_ESCALA_MIN, fmin(100.0, nuevo)));
}

void
nel_escala_view_destroy(struct view *view)
{
	if (E.view == view) {
		E.view = NULL;
	}
}

void
nel_escala_init(struct server *server)
{
	E.server = server;
	E.timer = wl_event_loop_add_timer(server->wl_event_loop, tick, NULL);
}
