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
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdio.h>
#include <scenefx/types/fx/clipped_region.h>
#include <scenefx/types/wlr_scene.h>
#include <stdlib.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include "config/rcxml.h"
#include "common/scaled-font-buffer.h"
#include "input/cursor.h"
#include "labwc.h"
#include "nel-modos.h"
#include "ssd.h"
#include "view.h"

#define NEL_ESCALA_MAX 0.90		/* el 100 % = el 90 % del área útil */
#define NEL_ESCALA_MIN 40.0		/* el mínimo, en % del máximo */
#define NEL_ESCALA_PAUSA_MS 16
#define NEL_ESCALA_ROTULO_MS 900	/* el % se queda a la vista tras una tecla o la rueda */
#define NEL_ESCALA_BORDE 2

static struct {
	struct server *server;
	struct wl_event_source *timer;
	struct view *view;		/* cambio pendiente */
	double objetivo;

	/* arrastre de la pastilla */
	struct {
		struct view *view;
		double x0, p0, ancho_max;
		double pct;
	} arr;

	/* rueda sobre la pastilla: la ventana sigue «enganchada» un momento */
	struct {
		struct view *view;
		uint32_t ms;
		double acum;
	} rueda;

	/* guías: contorno fantasma (solo al arrastrar) y pastilla con el % */
	struct wlr_scene_tree *raiz;
	struct wlr_scene_rect *fantasma, *fantasma_borde, *fantasma_filo;
	struct wlr_scene_tree *rotulo;
	struct wlr_scene_rect *rotulo_fondo;
	struct scaled_font_buffer *rotulo_texto;
	struct wl_event_source *ocultar;
} E;

static void nel_escala_rotulo(struct view *view, double pct, struct wlr_box vis);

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

/* caja del contenido (geo) y caja visible (vis) para «pct»; false si no cabe nada razonable */
static bool
calcular(struct view *view, double pct, struct wlr_box *geo, struct wlr_box *destino)
{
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
		return false;
	}
	/* desde el centro, y dentro del área útil */
	int x = vis.x + vis.width / 2 - vw / 2;
	int y = vis.y + vis.height / 2 - vh / 2;
	x = x + vw > caja.x + caja.width ? caja.x + caja.width - vw : x;
	y = y + vh > caja.y + caja.height ? caja.y + caja.height - vh : y;
	x = x < caja.x ? caja.x : x;
	y = y < caja.y ? caja.y : y;
	*geo = (struct wlr_box){ x + b.left, y + b.top, cw, ch };
	*destino = (struct wlr_box){ x, y, vw, vh };
	return true;
}

static void
aplicar(struct view *view, double pct)
{
	struct wlr_box geo, vis;
	if (!nel_escala_puede(view) || !calcular(view, pct, &geo, &vis)) {
		return;
	}
	pct = fmax(NEL_ESCALA_MIN, fmin(100.0, pct));
	int cw = geo.width, ch = geo.height;
	if (view->shaded) {
		view_set_shade(view, false);
	}
	if (view->tiled != VIEW_EDGE_INVALID || view->tiled_region) {
		view_set_untiled(view);
	}
	view_move_resize(view, geo);
	nel_escala_rotulo(view, pct, vis);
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


/* ---------------------------------------------------------------- guías */
static const float NEGRO_ROTULO[4] = { 0.067f * 0.88f, 0.067f * 0.88f, 0.075f * 0.88f, 0.88f };
static const float BLANCO[4] = { 1, 1, 1, 1 };
static const float TRANSPARENTE[4] = { 0, 0, 0, 0 };
/* premultiplicados */
static const float RELLENO_FANTASMA[4] = { 0.10f, 0.10f, 0.11f, 0.10f };
static const float BORDE_FANTASMA[4] = { 0.95f, 0.95f, 0.95f, 0.95f };
static const float FILO_FANTASMA[4] = { 0, 0, 0, 0.45f };	/* filo oscuro por fuera: se ve sobre blanco */

static void
guias_crear(void)
{
	if (E.raiz) {
		return;
	}
	E.raiz = wlr_scene_tree_create(&E.server->scene->tree);
	E.fantasma = wlr_scene_rect_create(E.raiz, 1, 1, RELLENO_FANTASMA);
	E.fantasma_filo = wlr_scene_rect_create(E.raiz, 1, 1, FILO_FANTASMA);
	E.fantasma_borde = wlr_scene_rect_create(E.raiz, 1, 1, BORDE_FANTASMA);
	E.rotulo = wlr_scene_tree_create(E.raiz);
	E.rotulo_fondo = wlr_scene_rect_create(E.rotulo, 1, 1, NEGRO_ROTULO);
	E.rotulo_texto = scaled_font_buffer_create(E.rotulo);
	wlr_scene_node_set_enabled(&E.raiz->node, false);
}

static void
guias_ocultar(void)
{
	if (E.raiz) {
		wlr_scene_node_set_enabled(&E.raiz->node, false);
	}
}

static int
ocultar_tick(void *data)
{
	(void)data;
	if (!E.arr.view) {
		guias_ocultar();
	}
	return 0;
}

/* contorno fantasma de la caja de destino (visible, con decoración) */
static void
guias_fantasma(struct wlr_box c)
{
	guias_crear();
	int r = rc.corner_radius > 0 ? rc.corner_radius : 0;
	wlr_scene_node_set_position(&E.fantasma->node, c.x, c.y);
	wlr_scene_rect_set_size(E.fantasma, c.width, c.height);
	wlr_scene_rect_set_corner_radius(E.fantasma, r, CORNER_LOCATION_ALL);
	wlr_scene_node_set_position(&E.fantasma_borde->node, c.x, c.y);
	wlr_scene_rect_set_size(E.fantasma_borde, c.width, c.height);
	wlr_scene_rect_set_corner_radius(E.fantasma_borde, r, CORNER_LOCATION_ALL);
	int b = NEL_ESCALA_BORDE;
	wlr_scene_rect_set_clipped_region(E.fantasma_borde, (struct clipped_region){
		.area = { b, b, c.width - 2 * b, c.height - 2 * b },
		.corner_radius = r > b ? r - b : 0,
		.corners = CORNER_LOCATION_ALL,
	});
	/* 1 px oscuro justo por fuera del borde blanco */
	wlr_scene_node_set_position(&E.fantasma_filo->node, c.x - 1, c.y - 1);
	wlr_scene_rect_set_size(E.fantasma_filo, c.width + 2, c.height + 2);
	wlr_scene_rect_set_corner_radius(E.fantasma_filo, r > 0 ? r + 1 : 0, CORNER_LOCATION_ALL);
	wlr_scene_rect_set_clipped_region(E.fantasma_filo, (struct clipped_region){
		.area = { 1, 1, c.width, c.height },
		.corner_radius = r,
		.corners = CORNER_LOCATION_ALL,
	});
	wlr_scene_node_set_enabled(&E.fantasma->node, true);
	wlr_scene_node_set_enabled(&E.fantasma_borde->node, true);
	wlr_scene_node_set_enabled(&E.fantasma_filo->node, true);
	wlr_scene_node_raise_to_top(&E.raiz->node);
	wlr_scene_node_set_enabled(&E.raiz->node, true);
}

/* la pastilla negra con el %, centrada en la caja de destino */
static void
nel_escala_rotulo(struct view *view, double pct, struct wlr_box vis)
{
	(void)view;
	if (!E.server) {
		return;
	}
	guias_crear();
	char txt[16];
	snprintf(txt, sizeof(txt), "%d %%", (int)lround(pct));
	scaled_font_buffer_update(E.rotulo_texto, txt, 200, &rc.font_osd, BLANCO, TRANSPARENTE);
	int tw = E.rotulo_texto->width, th = E.rotulo_texto->height;
	int pw = tw + 28, ph = th + 14;
	wlr_scene_rect_set_size(E.rotulo_fondo, pw, ph);
	wlr_scene_rect_set_corner_radius(E.rotulo_fondo, ph / 2, CORNER_LOCATION_ALL);
	wlr_scene_node_set_position(&E.rotulo_texto->scene_buffer->node, 14, 7);
	wlr_scene_node_set_position(&E.rotulo->node,
		vis.x + vis.width / 2 - pw / 2, vis.y + vis.height / 2 - ph / 2);
	if (!E.arr.view) {
		wlr_scene_node_set_enabled(&E.fantasma->node, false);
		wlr_scene_node_set_enabled(&E.fantasma_borde->node, false);
		wlr_scene_node_set_enabled(&E.fantasma_filo->node, false);
		wl_event_source_timer_update(E.ocultar, NEL_ESCALA_ROTULO_MS);
	}
	wlr_scene_node_raise_to_top(&E.raiz->node);
	wlr_scene_node_set_enabled(&E.raiz->node, true);
}

/* ---------------------------------------------------------------- arrastre de la pastilla */
bool
nel_escala_pulsar(struct view *view)
{
	if (!E.server || !view) {
		return false;
	}
	desktop_focus_view(view, /*raise*/ true);
	if (!nel_escala_puede(view)) {
		return true;		/* atenuada: el clic no hace nada (ni mueve la ventana) */
	}
	struct border b = ssd_thickness(view);
	struct wlr_box vis = visible(view, b);
	struct wlr_box util = output_usable_area_in_layout_coords(view->output);
	E.arr.view = view;
	E.arr.x0 = E.server->seat.cursor->x;
	E.arr.p0 = fmax(NEL_ESCALA_MIN, fmin(100.0, nel_escala_porcentaje(view)));
	E.arr.pct = E.arr.p0;
	E.arr.ancho_max = ancho_max(util, aspecto(view, vis));
	cursor_set(&E.server->seat, LAB_CURSOR_RESIZE_E);
	struct wlr_box geo, destino;
	if (calcular(view, E.arr.p0, &geo, &destino)) {
		guias_fantasma(destino);
		nel_escala_rotulo(view, E.arr.p0, destino);
	}
	return true;
}

bool
nel_escala_mover(void)
{
	struct view *view = E.arr.view;
	if (!view) {
		return false;
	}
	if (!nel_escala_puede(view) || E.arr.ancho_max <= 0) {
		return true;
	}
	/*
	 * Crece desde el centro: el borde derecho avanza la mitad de lo que crece la ventana. Para que la pastilla
	 * siga al puntero, cada píxel a la derecha = 2 píxeles más de ancho.
	 */
	double dx = E.server->seat.cursor->x - E.arr.x0;
	double pct = round(E.arr.p0 + 2.0 * dx * 100.0 / E.arr.ancho_max);
	pct = fmax(NEL_ESCALA_MIN, fmin(100.0, pct));
	if (pct == E.arr.pct) {
		return true;
	}
	E.arr.pct = pct;
	struct wlr_box geo, destino;
	if (calcular(view, pct, &geo, &destino)) {
		guias_fantasma(destino);		/* la guía va al instante */
		nel_escala_rotulo(view, pct, destino);
	}
	nel_escala_a(view, pct);		/* la ventana, como mucho cada 16 ms */
	return true;
}

bool
nel_escala_soltar(void)
{
	struct view *view = E.arr.view;
	if (!view) {
		return false;
	}
	E.arr.view = NULL;
	if (E.view == view) {			/* lo pendiente, ya */
		E.view = NULL;
		aplicar(view, E.objetivo);
	}
	if (E.fantasma) {
		wlr_scene_node_set_enabled(&E.fantasma->node, false);
		wlr_scene_node_set_enabled(&E.fantasma_borde->node, false);
		wlr_scene_node_set_enabled(&E.fantasma_filo->node, false);
	}
	wl_event_source_timer_update(E.ocultar, NEL_ESCALA_ROTULO_MS / 2);
	cursor_update_focus(E.server);
	return true;
}

/* ---------------------------------------------------------------- rueda sobre la pastilla */
#define NEL_ESCALA_RUEDA_MS 500

void
nel_escala_rueda(struct view *view, double delta, uint32_t ms)
{
	if (E.rueda.view != view) {
		E.rueda.acum = 0;
	}
	E.rueda.view = view;
	E.rueda.ms = ms;
	/* un paso por «clic» de rueda (15 unidades); el touchpad manda trocitos: se suman */
	E.rueda.acum += delta;
	while (E.rueda.acum <= -15 || E.rueda.acum >= 15) {
		nel_escala_paso(view, E.rueda.acum < 0 ? 5 : -5);
		E.rueda.acum += E.rueda.acum < 0 ? 15 : -15;
	}
}

struct view *
nel_escala_rueda_activa(uint32_t ms)
{
	if (E.rueda.view && (uint32_t)(ms - E.rueda.ms) < NEL_ESCALA_RUEDA_MS) {
		return E.rueda.view;
	}
	E.rueda.view = NULL;
	return NULL;
}

bool
nel_escala_arrastrando(void)
{
	return E.arr.view != NULL;
}

void
nel_escala_view_destroy(struct view *view)
{
	if (E.view == view) {
		E.view = NULL;
	}
	if (E.arr.view == view) {
		E.arr.view = NULL;
		guias_ocultar();
	}
	if (E.rueda.view == view) {
		E.rueda.view = NULL;
	}
}

void
nel_escala_init(struct server *server)
{
	E.server = server;
	E.timer = wl_event_loop_add_timer(server->wl_event_loop, tick, NULL);
	E.ocultar = wl_event_loop_add_timer(server->wl_event_loop, ocultar_tick, NULL);
}
