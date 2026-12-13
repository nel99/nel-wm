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
#include "nel-bloqueo.h"
#include "nel-escala.h"
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include "common/mem.h"
#include <scenefx/types/fx/clipped_region.h>
#include <scenefx/types/wlr_scene.h>
#include <stdlib.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include "config/rcxml.h"
#include <time.h>
#include "common/scaled-font-buffer.h"
#include "input/cursor.h"
#include "input/keyboard.h"
#include "labwc.h"
#include "nel-areas.h"
#include "nel-modos.h"
#include "ssd.h"
#include "view.h"

#define NEL_ESCALA_MAX (rc.nel_scale_max / 100.0)	/* el 100 % = <nel><scale max> % del área útil */
#define NEL_ESCALA_MIN ((double)rc.nel_scale_min)	/* el mínimo, en % del máximo */
#define NEL_ESCALA_PASO (rc.nel_scale_step)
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
		bool de_app;	/* la pastilla la dibuja la propia app (orden «escala pulsar» por la FIFO) */
	} arr;

	/* último clic en una pastilla (doble clic) */
	struct {
		struct view *view;
		uint32_t ms;
	} clic;

	/* tamaños recordados por app (app_id → contenido w×h) */
	struct recuerdo {
		char *app_id;
		int w, h;
	} *recuerdos;
	int n_recuerdos;
	bool recuerdos_leidos;
	struct wl_event_source *guardar;

	/* pastilla flotante (mantener Super) */
	struct {
		struct wl_event_source *timer;
		bool super;			/* Super pulsado (sin otra tecla) */
		struct view *view;		/* visible sobre esta ventana */
		struct wlr_box caja;
		struct wlr_scene_tree *raiz;
		struct wlr_scene_rect *fondo;
		struct scaled_font_buffer *texto;
	} flot;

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
static void recordar(struct view *view, int w, int h);
static void flotante_seguir(struct view *view, struct wlr_box vis);
static void flotante_ocultar(void);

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

/* el área útil de la pantalla con el margen de siempre (<core><gap>), para que no quede pegada al borde */
static struct wlr_box
caja_util(struct wlr_box util)
{
	if (rc.gap > 0 && util.width > 4 * rc.gap && util.height > 4 * rc.gap) {
		return (struct wlr_box){ util.x + rc.gap, util.y + rc.gap,
			util.width - 2 * rc.gap, util.height - 2 * rc.gap };
	}
	return util;
}

/*
 * Contenido cw×ch: respeta el mínimo de la app, cabe en el área útil y se centra donde estaba la ventana.
 * Devuelve la caja del contenido (geo) y la visible (destino); false si no cabe nada razonable.
 */
static bool
encajar(struct view *view, int cw, int ch, struct wlr_box *geo, struct wlr_box *destino)
{
	struct border b = ssd_thickness(view);
	struct wlr_box vis = visible(view, b);
	struct wlr_box caja = caja_util(output_usable_area_in_layout_coords(view->output));
	struct view_size_hints h = view_get_size_hints(view);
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

/* caja del contenido (geo) y caja visible (destino) para «pct» */
static bool
calcular(struct view *view, double pct, struct wlr_box *geo, struct wlr_box *destino)
{
	struct border b = ssd_thickness(view);
	struct wlr_box util = output_usable_area_in_layout_coords(view->output);
	double a = aspecto(view, visible(view, b));
	pct = fmax(NEL_ESCALA_MIN, fmin(100.0, pct));
	double W = ancho_max(util, a) * pct / 100.0;
	double H = W / a;
	/* contenido = visible − decoración */
	return encajar(view, (int)lround(W) - b.left - b.right, (int)lround(H) - b.top - b.bottom,
		geo, destino);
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
	if (!E.arr.view) {
		nel_areas_publicar(E.server);	/* el % de la ventana activa, para las apps con pastilla propia */
	}
	view->nel_escala.ancho = cw;
	view->nel_escala.alto = ch;
	view->nel_escala.pct = pct;
	nel_modos_arrastrada(view);	/* en un modo que coloca ventanas, se queda como la deja el usuario */
	recordar(view, cw, ch);
	flotante_seguir(view, vis);
	wlr_log(WLR_DEBUG, "nel-escala: %.0f %% → %dx%d (caja %d %d %d %d)", pct, cw, ch,
		vis.x, vis.y, vis.width, vis.height);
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
	/* Super + rueda / pastilla flotante: al soltar Super no debe abrirse el lanzador (Super_L onRelease) */
	keyboard_reset_current_keybind();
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
	nel_bloqueo_encima(E.server);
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
	/* con la pastilla flotante a la vista, el % ya va en ella */
	wlr_scene_node_set_enabled(&E.rotulo->node, E.flot.view != view);
	if (!E.arr.view) {
		wlr_scene_node_set_enabled(&E.fantasma->node, false);
		wlr_scene_node_set_enabled(&E.fantasma_borde->node, false);
		wlr_scene_node_set_enabled(&E.fantasma_filo->node, false);
		wl_event_source_timer_update(E.ocultar, NEL_ESCALA_ROTULO_MS);
	}
	wlr_scene_node_raise_to_top(&E.raiz->node);
	nel_bloqueo_encima(E.server);
	wlr_scene_node_set_enabled(&E.raiz->node, true);
}

/* ---------------------------------------------------------------- arrastre de la pastilla */
/* doble clic en la pastilla: el tamaño con el que se abrió (o el 100 %, según <nel><scale doubleClick>) */
static void
doble_clic(struct view *view)
{
	if (rc.nel_scale_dclick_max || view->nel_escala.inicial_w <= 0) {
		nel_escala_a(view, 100);
		return;
	}
	keyboard_reset_current_keybind();
	struct wlr_box geo, vis;
	if (!encajar(view, view->nel_escala.inicial_w, view->nel_escala.inicial_h, &geo, &vis)) {
		return;
	}
	if (view->tiled != VIEW_EDGE_INVALID || view->tiled_region) {
		view_set_untiled(view);
	}
	view->nel_escala.aspecto = 0;		/* la proporción vuelve a ser la suya */
	view_move_resize(view, geo);
	view->nel_escala.aspecto = vis.height > 0 ? (double)vis.width / vis.height : 1.0;
	view->nel_escala.ancho = geo.width;
	view->nel_escala.alto = geo.height;
	view->nel_escala.pct = 0;
	view->nel_escala.pct = nel_escala_porcentaje(view);
	nel_escala_rotulo(view, view->nel_escala.pct, vis);
	nel_modos_arrastrada(view);
	recordar(view, geo.width, geo.height);
	flotante_seguir(view, vis);
	wlr_log(WLR_DEBUG, "nel-escala: doble clic → tamaño inicial %dx%d (caja %d %d %d %d)",
		geo.width, geo.height, vis.x, vis.y, vis.width, vis.height);
}

bool
nel_escala_pulsar(struct view *view, uint32_t ms)
{
	if (!E.server || !view) {
		return false;
	}
	desktop_focus_view(view, /*raise*/ true);
	keyboard_reset_current_keybind();
	if (!nel_escala_puede(view)) {
		return true;		/* atenuada: el clic no hace nada (ni mueve la ventana) */
	}
	/* doble clic */
	bool doble = E.clic.view == view && (uint32_t)(ms - E.clic.ms) < (uint32_t)rc.doubleclick_time;
	E.clic.view = doble ? NULL : view;
	E.clic.ms = ms;
	if (doble) {
		doble_clic(view);
		return true;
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
	E.arr.de_app = false;
	if (E.view == view) {			/* lo pendiente, ya */
		E.view = NULL;
		aplicar(view, E.objetivo);
	}
	nel_areas_publicar(E.server);
	if (E.fantasma) {
		wlr_scene_node_set_enabled(&E.fantasma->node, false);
		wlr_scene_node_set_enabled(&E.fantasma_borde->node, false);
		wlr_scene_node_set_enabled(&E.fantasma_filo->node, false);
	}
	wl_event_source_timer_update(E.ocultar, NEL_ESCALA_ROTULO_MS / 2);
	if (!E.flot.super) {
		flotante_ocultar();
	}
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
		nel_escala_paso(view, E.rueda.acum < 0 ? NEL_ESCALA_PASO : -NEL_ESCALA_PASO);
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

bool
nel_escala_arrastre_de_app(void)
{
	return E.arr.view && E.arr.de_app;
}

/* ---------------------------------------------------------------- pastilla dibujada por la app */
/* la ventana activa, si es de esa app (las órdenes de la FIFO solo valen para la ventana que tiene el foco) */
static struct view *
activa_de_app(const char *app_id)
{
	struct view *v = E.server ? E.server->active_view : NULL;
	if (!v || !v->mapped) {
		return NULL;
	}
	const char *id = view_get_string_prop(v, "app_id");
	return id && *id && !strcmp(id, app_id) ? v : NULL;
}

/*
 * «escala pulsar APP_ID»: la app (p. ej. Nel Navegador, con barra de título propia) dibuja la pastilla
 * «Arrastrar» y la acaban de pulsar: el arrastre sigue aquí como con la de la barra de Nel WM (el puntero ya
 * no llega a la app hasta soltar, y el soltar sí le llega, para que no se quede con el botón «pulsado»).
 * «escala paso APP_ID ±1»: la rueda sobre esa pastilla (un paso arriba o abajo).
 */
void
nel_escala_orden(const char *s)
{
	char que[16], app[128];
	int delta = 0;
	int n = sscanf(s, "%15s %127s %d", que, app, &delta);
	if (n < 2) {
		return;
	}
	struct view *view = activa_de_app(app);
	if (!view) {
		wlr_log(WLR_DEBUG, "nel-escala: «%s»: la ventana activa no es de %s", que, app);
		return;
	}
	if (!strcmp(que, "pulsar")) {
		/* la orden llega un poco después del clic: si ya soltó, nada (si no, escalaría sin botón) */
		if (E.arr.view || E.server->seat.seat->pointer_state.button_count == 0) {
			return;
		}
		struct timespec t;
		clock_gettime(CLOCK_MONOTONIC, &t);
		nel_escala_pulsar(view, (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000));
		E.arr.de_app = E.arr.view != NULL;
	} else if (!strcmp(que, "paso") && n == 3 && delta) {
		/* ±1 = un paso de <nel><scale step> (como la rueda sobre la pastilla de Nel WM) */
		nel_escala_paso(view, delta > 0 ? NEL_ESCALA_PASO : -NEL_ESCALA_PASO);
	}
}


/* ---------------------------------------------------------------- tamaño inicial y recordado por app */
void
nel_escala_primer_mapeo(struct view *view)
{
	view->nel_escala.inicial_w = view->pending.width;
	view->nel_escala.inicial_h = view->pending.height;
}

/* ~/.config/nel/wm/tamanos.json (o $XDG_CONFIG_HOME/nel/wm/…) */
static bool
ruta_recuerdos(char *ruta, size_t n, bool crear_carpeta)
{
	/* pruebas (Nel WM anidado/headless): otro archivo, para no tocar los tamaños de la sesión real */
	const char *prueba = getenv("NEL_WM_TAMANOS");
	if (prueba && *prueba) {
		return (size_t)snprintf(ruta, n, "%s", prueba) < n;
	}
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	char base[512];
	if (xdg && *xdg) {
		snprintf(base, sizeof(base), "%s", xdg);
	} else if (home && *home) {
		snprintf(base, sizeof(base), "%s/.config", home);
	} else {
		return false;
	}
	if (crear_carpeta) {
		char d[600];
		snprintf(d, sizeof(d), "%s/nel", base);
		mkdir(d, 0755);
		snprintf(d, sizeof(d), "%s/nel/wm", base);
		mkdir(d, 0755);
	}
	return (size_t)snprintf(ruta, n, "%s/nel/wm/tamanos.json", base) < n;
}

/* app_id válidos: nada de comillas, barras invertidas ni caracteres de control (así el JSON es trivial) */
static bool
app_id_valido(const char *a)
{
	if (!a || !*a || strlen(a) > 200) {
		return false;
	}
	for (const char *c = a; *c; c++) {
		if (*c == '"' || *c == '\\' || (unsigned char)*c < 0x20) {
			return false;
		}
	}
	return true;
}

/* apps que se abren siempre con su propio tamaño (Nel Terminal: cuadrada): ni se recuerda ni se aplica */
static const char *const NO_RECORDAR[] = { "os.nel.Terminal", NULL };

static bool
sin_recuerdo(const char *app_id)
{
	for (int i = 0; NO_RECORDAR[i]; i++) {
		if (!strcmp(app_id, NO_RECORDAR[i])) {
			return true;
		}
	}
	return false;
}

static struct recuerdo *
buscar(const char *app_id)
{
	for (int i = 0; i < E.n_recuerdos; i++) {
		if (!strcmp(E.recuerdos[i].app_id, app_id)) {
			return &E.recuerdos[i];
		}
	}
	return NULL;
}

static void
anadir(const char *app_id, int w, int h)
{
	struct recuerdo *r = buscar(app_id);
	if (!r) {
		E.recuerdos = xrealloc(E.recuerdos, (E.n_recuerdos + 1) * sizeof(*E.recuerdos));
		r = &E.recuerdos[E.n_recuerdos++];
		r->app_id = xstrdup(app_id);
	}
	r->w = w;
	r->h = h;
}

/* formato (lo escribe Nel WM): { "app_id": [ancho, alto], ... }, una app por línea */
static void
leer_recuerdos(void)
{
	if (E.recuerdos_leidos) {
		return;
	}
	E.recuerdos_leidos = true;
	char ruta[640];
	if (!ruta_recuerdos(ruta, sizeof(ruta), false)) {
		return;
	}
	FILE *f = fopen(ruta, "r");
	if (!f) {
		return;
	}
	char linea[512];
	while (fgets(linea, sizeof(linea), f)) {
		char *a = strchr(linea, '"');
		char *b = a ? strchr(a + 1, '"') : NULL;
		if (!b) {
			continue;
		}
		*b = '\0';
		int w, h;
		if (sscanf(b + 1, " : [ %d , %d ]", &w, &h) == 2 && w > 0 && h > 0
				&& w < 20000 && h < 20000 && app_id_valido(a + 1)) {
			anadir(a + 1, w, h);
		}
	}
	fclose(f);
	wlr_log(WLR_DEBUG, "nel-escala: %d tamaños recordados", E.n_recuerdos);
}

static int
guardar_tick(void *data)
{
	(void)data;
	char ruta[640], tmp[700];
	if (!ruta_recuerdos(ruta, sizeof(ruta), true)) {
		return 0;
	}
	snprintf(tmp, sizeof(tmp), "%s.%d.tmp", ruta, (int)getpid());
	FILE *f = fopen(tmp, "w");
	if (!f) {
		wlr_log(WLR_ERROR, "nel-escala: no se puede escribir %s", tmp);
		return 0;
	}
	fprintf(f, "{\n");
	for (int i = 0; i < E.n_recuerdos; i++) {
		fprintf(f, "  \"%s\": [%d, %d]%s\n", E.recuerdos[i].app_id,
			E.recuerdos[i].w, E.recuerdos[i].h, i + 1 < E.n_recuerdos ? "," : "");
	}
	fprintf(f, "}\n");
	bool ok = fflush(f) == 0;
	ok = (fclose(f) == 0) && ok;
	if (!ok || rename(tmp, ruta) != 0) {
		unlink(tmp);
		wlr_log(WLR_ERROR, "nel-escala: no se pudo guardar %s", ruta);
	}
	return 0;
}

static void
recordar(struct view *view, int w, int h)
{
	if (!rc.nel_scale_remember) {
		return;
	}
	const char *app_id = view_get_string_prop(view, "app_id");
	if (!app_id_valido(app_id) || sin_recuerdo(app_id)) {
		return;
	}
	leer_recuerdos();
	anadir(app_id, w, h);
	if (E.guardar) {
		wl_event_source_timer_update(E.guardar, 1500);	/* agrupado: una escritura al acabar */
	}
}

bool
nel_escala_recordado(struct view *view, const char *app_id, int min_w, int min_h,
		int max_w, int max_h, int *w, int *h)
{
	if (!rc.nel_scale_remember || !app_id_valido(app_id) || sin_recuerdo(app_id)) {
		return false;
	}
	/* diálogos y ventanas de tamaño fijo: como labwc (contains_window_type) */
	if (min_w && min_h && (min_w == max_w || min_h == max_h)) {
		return false;
	}
	leer_recuerdos();
	struct recuerdo *r = buscar(app_id);
	if (!r) {
		return false;
	}
	int cw = r->w, ch = r->h;
	if (view->output && output_is_usable(view->output)) {
		/* que quepa (con la decoración que tendrá: se calcula como SSD si la quiere) */
		struct wlr_box caja = caja_util(output_usable_area_in_layout_coords(view->output));
		int deco_w = 0, deco_h = 0;
		if (rc.theme) {
			deco_w = 2 * rc.theme->border_width;
			deco_h = rc.theme->titlebar_height + 2 * rc.theme->border_width;
		}
		cw = cw + deco_w > caja.width ? caja.width - deco_w : cw;
		ch = ch + deco_h > caja.height ? caja.height - deco_h : ch;
	}
	cw = cw < min_w ? min_w : cw;
	ch = ch < min_h ? min_h : ch;
	if (cw < 50 || ch < 50) {
		return false;
	}
	*w = cw;
	*h = ch;
	wlr_log(WLR_DEBUG, "nel-escala: %s se abre con su tamaño recordado %dx%d", app_id, cw, ch);
	return true;
}

bool
nel_escala_tamano_abrir(struct view *view, int min_w, int min_h, int max_w, int max_h, int *w, int *h)
{
	if (rc.nel_open_height <= 0 || !view->output || !output_is_usable(view->output)) {
		return false;
	}
	if (min_w && min_h && (min_w == max_w || min_h == max_h)) {
		return false;		/* tamaño fijo */
	}
	struct wlr_box caja = caja_util(output_usable_area_in_layout_coords(view->output));
	int deco_w = 0, deco_h = 0;
	if (rc.theme) {
		deco_w = 2 * rc.theme->border_width;
		deco_h = rc.theme->titlebar_height + 2 * rc.theme->border_width;
	}
	/* la caja visible (con la barra de título) tiene esa forma; el contenido es lo de dentro */
	int vh = caja.height * rc.nel_open_height / 100;
	int vw = (int)(vh * rc.nel_open_ratio);
	if (vw > caja.width * 9 / 10) {		/* pantallas verticales o estrechas: cabe a lo ancho */
		vw = caja.width * 9 / 10;
	}
	int cw = vw - deco_w, ch = vh - deco_h;
	cw = cw < min_w ? min_w : cw;
	ch = ch < min_h ? min_h : ch;
	cw = max_w > 0 && cw > max_w ? max_w : cw;
	ch = max_h > 0 && ch > max_h ? max_h : ch;
	if (cw < 50 || ch < 50) {
		return false;
	}
	*w = cw;
	*h = ch;
	wlr_log(WLR_DEBUG, "nel-escala: %s se abre con el tamaño Nel %dx%d",
		view_get_string_prop(view, "app_id"), cw, ch);
	return true;
}

void
nel_escala_encoger_al_abrir(struct view *view, int max_w, int max_h)
{
	if (view->nel_escala.dado || view->maximized != VIEW_AXIS_NONE || view->fullscreen
			|| wlr_box_empty(&view->pending)) {
		return;
	}
	struct view_size_hints hi = view_get_size_hints(view);
	int cw, ch;
	if (!nel_escala_tamano_abrir(view, hi.min_width, hi.min_height, max_w, max_h, &cw, &ch)) {
		return;
	}
	int w = view->pending.width < cw ? view->pending.width : cw;
	int h = view->pending.height < ch ? view->pending.height : ch;
	if (w == view->pending.width && h == view->pending.height) {
		return;		/* ya cabe: se queda con el suyo */
	}
	wlr_log(WLR_DEBUG, "nel-escala: %s pedía %dx%d → %dx%d al abrir", view_get_string_prop(view, "app_id"),
		view->pending.width, view->pending.height, w, h);
	view_move_resize(view, (struct wlr_box){ view->pending.x, view->pending.y, w, h });
}

/* ---------------------------------------------------------------- pastilla flotante (mantener Super) */
#define NEL_ESCALA_SUPER_MS 350

static void
flotante_ocultar(void)
{
	E.flot.view = NULL;
	if (E.flot.raiz) {
		wlr_scene_node_set_enabled(&E.flot.raiz->node, false);
	}
}

/* la pastilla va arriba en el centro de la ventana (dentro, debajo del borde superior) */
static void
flotante_colocar(struct view *view, struct wlr_box vis)
{
	if (!E.flot.raiz) {
		return;
	}
	char txt[32];
	snprintf(txt, sizeof(txt), "↔  %d %%", (int)lround(nel_escala_porcentaje(view)));
	scaled_font_buffer_update(E.flot.texto, txt, 200, &rc.font_osd, BLANCO, TRANSPARENTE);
	int pw = E.flot.texto->width + 32, ph = E.flot.texto->height + 16;
	wlr_scene_rect_set_size(E.flot.fondo, pw, ph);
	wlr_scene_rect_set_corner_radius(E.flot.fondo, ph / 2, CORNER_LOCATION_ALL);
	wlr_scene_node_set_position(&E.flot.texto->scene_buffer->node, 16, 8);
	int x = vis.x + vis.width / 2 - pw / 2;
	int y = vis.y + (ssd_thickness(view).top > 0 ? ssd_thickness(view).top + 10 : 14);
	wlr_scene_node_set_position(&E.flot.raiz->node, x, y);
	E.flot.caja = (struct wlr_box){ x, y, pw, ph };
	wlr_scene_node_raise_to_top(&E.flot.raiz->node);
	nel_bloqueo_encima(E.server);
	wlr_scene_node_set_enabled(&E.flot.raiz->node, true);
}

static void
flotante_seguir(struct view *view, struct wlr_box vis)
{
	if (E.flot.view == view) {
		flotante_colocar(view, vis);
	}
}

static int
super_tick(void *data)
{
	(void)data;
	if (!E.flot.super || !rc.nel_scale_super_pill || E.server->input_mode != LAB_INPUT_STATE_PASSTHROUGH) {
		return 0;
	}
	/* la ventana bajo el puntero; si no hay, la activa */
	struct cursor_context ctx = get_cursor_context(E.server);
	struct view *view = ctx.view ? ctx.view : E.server->active_view;
	if (!nel_escala_puede(view)) {
		return 0;
	}
	if (!E.flot.raiz) {
		E.flot.raiz = wlr_scene_tree_create(&E.server->scene->tree);
		E.flot.fondo = wlr_scene_rect_create(E.flot.raiz, 1, 1, NEGRO_ROTULO);
		E.flot.texto = scaled_font_buffer_create(E.flot.raiz);
	}
	E.flot.view = view;
	flotante_colocar(view, visible(view, ssd_thickness(view)));
	/* ha salido la pastilla: al soltar Super no se abre el lanzador (Super_L onRelease) */
	keyboard_reset_current_keybind();
	return 0;
}

void
nel_escala_tecla(uint32_t sym, bool pulsada)
{
	if (!E.server) {
		return;
	}
	bool super = sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R;
	if (super && pulsada) {
		E.flot.super = true;
		wl_event_source_timer_update(E.flot.timer, NEL_ESCALA_SUPER_MS);
		return;
	}
	if (super || pulsada) {
		/* soltar Super u otra tecla (Super + algo = un atajo): fuera la pastilla */
		E.flot.super = false;
		wl_event_source_timer_update(E.flot.timer, 0);
		if (!E.arr.view) {
			flotante_ocultar();
		}
	}
}

void
nel_escala_cancelar(void)
{
	if (!E.server) {
		return;
	}
	nel_escala_soltar();
	E.flot.super = false;
	wl_event_source_timer_update(E.flot.timer, 0);
	flotante_ocultar();
	guias_ocultar();
	E.rueda.view = NULL;
}

struct view *
nel_escala_flotante_en(double x, double y)
{
	if (!E.flot.view || !E.flot.raiz || !E.flot.raiz->node.enabled) {
		return NULL;
	}
	return wlr_box_contains_point(&E.flot.caja, x, y) ? E.flot.view : NULL;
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
	if (E.clic.view == view) {
		E.clic.view = NULL;
	}
	if (E.flot.view == view) {
		flotante_ocultar();
	}
}

void
nel_escala_init(struct server *server)
{
	E.server = server;
	E.timer = wl_event_loop_add_timer(server->wl_event_loop, tick, NULL);
	E.ocultar = wl_event_loop_add_timer(server->wl_event_loop, ocultar_tick, NULL);
	E.guardar = wl_event_loop_add_timer(server->wl_event_loop, guardar_tick, NULL);
	E.flot.timer = wl_event_loop_add_timer(server->wl_event_loop, super_tick, NULL);
}
