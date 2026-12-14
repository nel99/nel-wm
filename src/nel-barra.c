// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: barra inferior automática.
 *
 * Con una ventana maximizada en el área actual, la barra inferior (waybar anclada abajo +
 * el campo de búsqueda de Nel, que va encima) se desliza hacia abajo y deja de reservar su
 * espacio: las ventanas maximizadas crecen hasta el borde (con la animación de maximizar).
 * Con el puntero en los 2 px inferiores durante 250 ms, la barra vuelve por encima (sin
 * encoger la ventana) y se esconde de nuevo cuando el puntero sale de ella durante 500 ms
 * (no mientras el lanzador de Nel esté abierto). Sin ventanas maximizadas, vuelve a su
 * sitio y a reservar espacio.
 *
 * Pantalla completa: labwc oculta de golpe la capa superior; aquí se anima una copia de la
 * barra deslizándose hacia abajo, y la barra real sube al salir. En pantalla completa la
 * barra no se saca con el ratón.
 *
 * <nel><autohideBar>maximized|never</autohideBar>; animaciones con nel_interpolar().
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>
#include "config/rcxml.h"
#include "labwc.h"
#include "layers.h"
#include "nel-anim.h"
#include "nel-areas.h"
#include "nel-barra.h"
#include "nel-reparto.h"
#include "node.h"
#include "view.h"
#include "workspaces.h"

#define DURACION_MS 200
#define MAX_COPIAS 8

static struct server *g_server;
static struct wl_event_source *idle_src;
static struct wl_event_source *timer_anim;
static struct wl_event_source *timer_borde;	/* 250 ms en el borde inferior */
static struct wl_event_source *timer_salida;	/* 500 ms fuera de la barra */
static struct output *out_borde, *out_salida;
static int lento = 1;

/* copia de la barra deslizándose al entrar en pantalla completa */
static struct {
	struct wlr_scene_tree *raiz;
	struct nel_copia *c[MAX_COPIAS];
	struct wlr_box base[MAX_COPIAS];
	int n, alto;
	int64_t t0;
} copia;

static int64_t
ahora_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool
nel_barra_es_barra(struct wlr_scene_layer_surface_v1 *layer)
{
	struct wlr_layer_surface_v1 *ls = layer->layer_surface;
	const char *ns = ls->namespace;
	if (!ns) {
		return false;
	}
	uint32_t a = ls->current.anchor;
	bool abajo = (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)
		&& !(a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
	return (abajo && !strcmp(ns, "waybar")) || !strcmp(ns, "nel-searchbar");
}

bool
nel_barra_ignora_zona(struct output *output)
{
	return output && output->nel_barra.ignora_zona;
}

/* Panel real de layer-shell (las capas pueden contener otros nodos: no dar nada por hecho) */
static struct lab_layer_surface *
capa_de(struct wlr_scene_node *nodo)
{
	struct node_descriptor *d = nodo->data;
	if (!d || d->type != LAB_NODE_DESC_LAYER_SURFACE) {
		return NULL;
	}
	return node_layer_surface_from_node(nodo);
}

/* Recorre las superficies de la barra (capas superior y overlay) de una salida */
#define PARA_CADA_BARRA(output, nodo, sup) \
	for (int _c = ZWLR_LAYER_SHELL_V1_LAYER_TOP; _c <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; _c++) \
		wl_list_for_each(nodo, &(output)->layer_tree[_c]->children, link) \
			if (((sup) = capa_de(nodo)) \
				&& nel_barra_es_barra((sup)->scene_layer_surface))

/* Altura que hay que bajar la barra para esconderla del todo */
static int
alto_barra(struct output *output)
{
	int alto = 0;
	struct wlr_scene_node *nodo;
	struct lab_layer_surface *sup;
	PARA_CADA_BARRA(output, nodo, sup) {
		struct wlr_layer_surface_v1 *ls = sup->scene_layer_surface->layer_surface;
		int h = ls->current.actual_height + ls->current.margin.bottom;
		if (h > alto) {
			alto = h;
		}
	}
	return alto > 0 ? alto + 4 : 0;
}

bool
nel_barra_caja_dock(struct output *output, struct wlr_box *caja)
{
	/* the bottom waybar (the dock), in layout coordinates; false if there is none on this output */
	if (!output || !output->layer_tree[0]) {
		return false;
	}
	struct wlr_scene_node *nodo;
	struct lab_layer_surface *sup;
	PARA_CADA_BARRA(output, nodo, sup) {
		struct wlr_layer_surface_v1 *ls = sup->scene_layer_surface->layer_surface;
		if (!ls->namespace || strcmp(ls->namespace, "waybar") || !ls->surface->mapped) {
			continue;
		}
		int lx, ly;
		if (!wlr_scene_node_coords(nodo, &lx, &ly)) {
			continue;
		}
		/* waybar se ensancha (y dibuja hacia la derecha) si no le cabe todo en la caja que se le dio: la barra que se
		 * ve es su superficie */
		int ancho = ls->surface->current.width > (int)ls->current.actual_width
			? ls->surface->current.width : (int)ls->current.actual_width;
		int alto = ls->surface->current.height > (int)ls->current.actual_height
			? ls->surface->current.height : (int)ls->current.actual_height;
		*caja = (struct wlr_box){ lx, ly, ancho, alto };
		return caja->width > 0 && caja->height > 0;
	}
	return false;
}

static void
mover_barra(struct output *output, int desplaz)
{
	int d = desplaz - output->nel_barra.desplaz;
	if (!d) {
		return;
	}
	struct wlr_scene_node *nodo;
	struct lab_layer_surface *sup;
	PARA_CADA_BARRA(output, nodo, sup) {
		wlr_scene_node_set_position(nodo, nodo->x, nodo->y + d);
	}
	output->nel_barra.desplaz = desplaz;
}

/*
 * The isla (namespace «nel-isla») and the top bar (waybar) share the top layer, where the surface mapped
 * last is drawn on top. At login waybar sometimes finished after the isla and covered it completely
 * (the process was alive but invisible until it was started again from Ajustes). Keep the isla just
 * above the highest waybar (or «Hoy») of its layer; other Nel panels above it (areas…) keep their place.
 */
static void
isla_sobre_barra(struct output *output)
{
	for (int c = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM; c <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; c++) {
		struct wlr_scene_node *nodo, *isla = NULL, *barra = NULL;
		bool barra_encima = false;
		wl_list_for_each(nodo, &output->layer_tree[c]->children, link) {      /* bottom → top */
			struct lab_layer_surface *sup = capa_de(nodo);
			const char *ns = sup ? sup->scene_layer_surface->layer_surface->namespace : NULL;
			if (!ns) {
				continue;
			}
			if (!strcmp(ns, "nel-isla")) {
				isla = nodo;
				barra_encima = false;
			} else if (!strcmp(ns, "waybar") || !strcmp(ns, "nel-hoy")) {
				/* también «Hoy»: sus paneles se abren encima de ella */
				barra = nodo;
				barra_encima = isla != NULL;
			}
		}
		if (isla && barra && barra_encima) {
			wlr_scene_node_place_above(isla, barra);
			wlr_log(WLR_INFO, "nel-barra: isla puesta encima de la barra");
		}
	}
}

/* si la barra de abajo cambió de tamaño o de sitio, el estado lo publica (el menú de «Dividir pantalla» se
 * coloca encima del botón). También en cada commit de una capa: waybar se ensancha cambiando solo su
 * superficie, sin pedir otro tamaño (y entonces labwc no vuelve a colocar las capas) */
void
nel_barra_capa_commit(struct output *output)
{
	static struct wlr_box antes;
	struct wlr_box caja;
	if (output && nel_barra_caja_dock(output, &caja) && !wlr_box_equal(&caja, &antes)) {
		antes = caja;
		nel_areas_publicar(output->server);
	}
}

/*
 * «Hoy» (nel-hoy) ocupa toda la pantalla, pero la barra negra de abajo (y el campo de búsqueda) se ve encima
 * de ella (Manuel, 15-12). Las dos están en la capa superior y «Hoy» se abre después: subir la barra.
 */
static void
barra_sobre_hoy(struct output *output)
{
	struct wlr_scene_tree *arbol = output->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP];
	struct wlr_scene_node *nodo, *hoy = NULL;
	wl_list_for_each(nodo, &arbol->children, link) {
		struct lab_layer_surface *sup = capa_de(nodo);
		const char *ns = sup ? sup->scene_layer_surface->layer_surface->namespace : NULL;
		if (ns && !strcmp(ns, "nel-hoy")) {
			hoy = nodo;
		}
	}
	if (!hoy) {
		return;
	}
	struct wlr_scene_node *debajo[MAX_COPIAS];
	int n = 0;
	wl_list_for_each(nodo, &arbol->children, link) {      /* bottom → top: solo las que están debajo */
		if (nodo == hoy) {
			break;
		}
		struct lab_layer_surface *sup = capa_de(nodo);
		if (sup && n < MAX_COPIAS && nel_barra_es_barra(sup->scene_layer_surface)) {
			debajo[n++] = nodo;
		}
	}
	struct wlr_scene_node *ultimo = hoy;
	for (int i = 0; i < n; i++) {   /* en su mismo orden, justo encima de «Hoy» */
		wlr_scene_node_place_above(debajo[i], ultimo);
		ultimo = debajo[i];
	}
	if (n) {
		wlr_log(WLR_INFO, "nel-barra: barra de abajo puesta encima de «Hoy»");
	}
}

void
nel_barra_tras_colocar(struct output *output)
{
	barra_sobre_hoy(output);
	isla_sobre_barra(output);

	nel_barra_capa_commit(output);

	/* layers_arrange acaba de poner la barra en su sitio (desplazamiento 0) */
	int d = output->nel_barra.desplaz;
	output->nel_barra.desplaz = 0;
	mover_barra(output, d);
}

static void
animar_a(struct output *output, int hacia)
{
	if (output->nel_barra.hacia == hacia && output->nel_barra.t0) {
		return;
	}
	output->nel_barra.desde = output->nel_barra.desplaz;
	output->nel_barra.hacia = hacia;
	if (rc.nel_anim <= 0 || output->nel_barra.desde == hacia) {
		output->nel_barra.t0 = 0;
		mover_barra(output, hacia);
		return;
	}
	output->nel_barra.t0 = ahora_ms();
	wl_event_source_timer_update(timer_anim, 8);
}

static void
quitar_copia(void)
{
	for (int i = 0; i < copia.n; i++) {
		nel_copia_destruir(copia.c[i]);
	}
	copia.n = 0;
	if (copia.raiz) {
		wlr_scene_node_destroy(&copia.raiz->node);
		copia.raiz = NULL;
	}
	copia.t0 = 0;
}

static int
tick(void *data)
{
	(void)data;
	int64_t t = ahora_ms();
	bool sigue = false;
	struct output *output;
	wl_list_for_each(output, &g_server->outputs, link) {
		if (!output->nel_barra.t0) {
			continue;
		}
		float lineal = (float)(t - output->nel_barra.t0) / (float)(DURACION_MS * lento);
		float p = nel_interpolar(lineal);
		int d = output->nel_barra.desde
			+ (int)((output->nel_barra.hacia - output->nel_barra.desde) * p);
		mover_barra(output, d);
		if (lineal >= 1.0f) {
			output->nel_barra.t0 = 0;
		} else {
			sigue = true;
		}
	}
	if (copia.t0) {
		float lineal = (float)(t - copia.t0) / (float)(DURACION_MS * lento);
		float p = nel_interpolar(lineal);
		for (int i = 0; i < copia.n; i++) {
			struct wlr_box b = copia.base[i];
			b.y += (int)(copia.alto * p);
			nel_copia_colocar(copia.c[i], b, 1.0f);
		}
		if (lineal >= 1.0f) {
			quitar_copia();
		} else {
			sigue = true;
		}
	}
	if (sigue) {
		wl_event_source_timer_update(timer_anim, 8);
	}
	return 0;
}

/* Copia de la barra que baja deslizándose (la real ya la ha ocultado labwc) */
static void
copia_bajando(struct output *output)
{
	quitar_copia();
	if (rc.nel_anim <= 0) {
		return;
	}
	struct wlr_scene_node *top = &output->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP]->node;
	copia.raiz = wlr_scene_tree_create(top->parent);
	wlr_scene_node_place_above(&copia.raiz->node, top);
	copia.alto = alto_barra(output);
	struct wlr_scene_node *nodo;
	struct lab_layer_surface *sup;
	PARA_CADA_BARRA(output, nodo, sup) {
		if (copia.n >= MAX_COPIAS) {
			break;
		}
		int x = 0, y = 0;
		wlr_scene_node_coords(nodo, &x, &y);
		struct wlr_layer_surface_v1 *ls = sup->scene_layer_surface->layer_surface;
		struct wlr_box base = { x, y, ls->current.actual_width, ls->current.actual_height };
		struct nel_copia *c = nel_copia_crear(copia.raiz, nodo, base);
		if (nel_copia_vacia(c)) {
			nel_copia_destruir(c);
			continue;
		}
		copia.c[copia.n] = c;
		copia.base[copia.n++] = base;
		nel_copia_colocar(c, base, 1.0f);
	}
	if (copia.n) {
		copia.t0 = ahora_ms();
		wl_event_source_timer_update(timer_anim, 8);
	}
}

static bool
lanzador_abierto(struct output *output)
{
	for (int c = ZWLR_LAYER_SHELL_V1_LAYER_TOP; c <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; c++) {
		struct wlr_scene_node *nodo;
		wl_list_for_each(nodo, &output->layer_tree[c]->children, link) {
			struct lab_layer_surface *sup = capa_de(nodo);
			if (!sup || !sup->mapped) {
				continue;
			}
			const char *ns = sup->scene_layer_surface->layer_surface->namespace;
			if (ns && (!strcmp(ns, "nel-launcher") || !strcmp(ns, "nel-full")
					|| !strcmp(ns, "nel-hoy"))) {
				return true;
			}
		}
	}
	return false;
}

static bool
hoy_abierta(struct output *output)
{
	struct wlr_scene_node *nodo;
	wl_list_for_each(nodo, &output->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP]->children, link) {
		struct lab_layer_surface *sup = capa_de(nodo);
		const char *ns = sup && sup->mapped ? sup->scene_layer_surface->layer_surface->namespace : NULL;
		if (ns && !strcmp(ns, "nel-hoy")) {
			return true;
		}
	}
	return false;
}

static void
comprobar(void *data)
{
	struct server *server = data;
	idle_src = NULL;
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (!output_is_usable(output)) {
			continue;
		}
		bool maximizada = false, completa = false;
		struct view *view;
		for_each_view(view, &server->views, LAB_VIEW_CRITERIA_CURRENT_WORKSPACE) {
			if (!view->mapped || view->minimized || view->output != output) {
				continue;
			}
			if (view->fullscreen) {
				completa = true;
			} else if (view->maximized == VIEW_AXIS_BOTH) {
				maximizada = true;
			}
		}
		bool auto_ = rc.nel_barra_auto > 0;
		/* también con «Dividir pantalla» en esta pantalla (no con Mosaico): las repartidas llegan hasta abajo */
		bool ignora = auto_ && (maximizada || nel_reparto_en_salida(server->workspaces.current, output));

		/* pantalla completa: animar la entrada/salida (labwc oculta/muestra la capa) */
		if (completa && !output->nel_barra.pantalla_completa) {
			copia_bajando(output);
		} else if (!completa && output->nel_barra.pantalla_completa && !ignora) {
			/* la barra real reaparece: que suba desde abajo */
			mover_barra(output, alto_barra(output));
			animar_a(output, 0);
		}
		output->nel_barra.pantalla_completa = completa;

		if (!ignora) {
			output->nel_barra.revelada = false;
		} else if (!output->nel_barra.revelada && hoy_abierta(output)) {
			/* «Hoy» abierta (Super+H con una ventana maximizada): la barra de abajo sale y se queda */
			output->nel_barra.revelada = true;
		}
		if (ignora != output->nel_barra.ignora_zona) {
			/* las maximizadas crecen o encogen: animarlas desde su caja actual */
			struct wlr_box antes[64];
			struct view *afectadas[64];
			int n = 0;
			for_each_view(view, &server->views, LAB_VIEW_CRITERIA_CURRENT_WORKSPACE) {
				if (n < 64 && view->mapped && !view->minimized
						&& view->output == output
						&& view->maximized == VIEW_AXIS_BOTH) {
					afectadas[n] = view;
					antes[n++] = nel_anim_caja_visible(view, view->current);
				}
			}
			output->nel_barra.ignora_zona = ignora;
			output_update_usable_area(output);
			for (int i = 0; i < n; i++) {
				nel_anim_view_maximize(afectadas[i], antes[i]);
			}
			wlr_log(WLR_INFO, "nel-barra: %s", ignora ? "oculta (ventana maximizada o pantalla dividida)"
				: "visible");
			nel_reparto_cambio(server);	/* por si la zona del reparto cambió */
		}
		int destino = (ignora && !output->nel_barra.revelada) ? alto_barra(output) : 0;
		animar_a(output, destino);
	}
}

void
nel_barra_cambio(struct server *server)
{
	if (!idle_src && server) {
		idle_src = wl_event_loop_add_idle(server->wl_event_loop, comprobar, server);
	}
}

/* ---------- puntero ---------- */

static int
borde_cumplido(void *data)
{
	(void)data;
	struct output *o = out_borde;
	out_borde = NULL;
	if (!o || !o->nel_barra.ignora_zona || o->nel_barra.revelada) {
		return 0;
	}
	double y = g_server->seat.cursor->y;
	struct wlr_box b;
	wlr_output_layout_get_box(g_server->output_layout, o->wlr_output, &b);
	if (y >= b.y + b.height - 2) {
		o->nel_barra.revelada = true;
		animar_a(o, 0);
		wlr_log(WLR_INFO, "nel-barra: sacada con el ratón");
	}
	return 0;
}

static int
salida_cumplida(void *data)
{
	(void)data;
	struct output *o = out_salida;
	out_salida = NULL;
	if (!o || !o->nel_barra.revelada || !o->nel_barra.ignora_zona) {
		return 0;
	}
	if (lanzador_abierto(o)) {
		/* volver a mirar más tarde */
		out_salida = o;
		wl_event_source_timer_update(timer_salida, 500);
		return 0;
	}
	double y = g_server->seat.cursor->y;
	struct wlr_box b;
	wlr_output_layout_get_box(g_server->output_layout, o->wlr_output, &b);
	if (y < b.y + b.height - alto_barra(o) - 10) {
		o->nel_barra.revelada = false;
		animar_a(o, alto_barra(o));
		wlr_log(WLR_INFO, "nel-barra: escondida de nuevo");
	}
	return 0;
}

void
nel_barra_movimiento(struct server *server)
{
	if (rc.nel_barra_auto <= 0 || server->input_mode != LAB_INPUT_STATE_PASSTHROUGH) {
		return;
	}
	struct output *o = output_nearest_to_cursor(server);
	if (!o || !o->wlr_output || !o->nel_barra.ignora_zona || o->nel_barra.pantalla_completa) {
		return;
	}
	double y = server->seat.cursor->y;
	struct wlr_box b;
	wlr_output_layout_get_box(server->output_layout, o->wlr_output, &b);
	if (!o->nel_barra.revelada) {
		if (y >= b.y + b.height - 2) {
			if (out_borde != o) {
				out_borde = o;
				wl_event_source_timer_update(timer_borde, 250);
			}
		} else {
			out_borde = NULL;
			wl_event_source_timer_update(timer_borde, 0);
		}
		return;
	}
	if (y < b.y + b.height - alto_barra(o) - 10) {
		if (out_salida != o) {
			out_salida = o;
			wl_event_source_timer_update(timer_salida, 500);
		}
	} else {
		out_salida = NULL;
		wl_event_source_timer_update(timer_salida, 0);
	}
}

void
nel_barra_init(struct server *server)
{
	g_server = server;
	timer_anim = wl_event_loop_add_timer(server->wl_event_loop, tick, NULL);
	timer_borde = wl_event_loop_add_timer(server->wl_event_loop, borde_cumplido, NULL);
	timer_salida = wl_event_loop_add_timer(server->wl_event_loop, salida_cumplida, NULL);
	const char *l = getenv("NEL_WM_ANIM_LENTO");
	lento = (l && atoi(l) > 1) ? atoi(l) : 1;
}

/* ======================================================================
 * Paneles de Nel encima de la barra y cierre al pulsar fuera
 * ====================================================================== */
#include <signal.h>
#include <stdio.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include "input/cursor.h"

/* Espacio que ocupa la barra inferior (su zona reservada + margen) */
static int
reserva_barra(struct output *output)
{
	int r = 0;
	struct wlr_scene_node *nodo;
	struct lab_layer_surface *sup;
	PARA_CADA_BARRA(output, nodo, sup) {
		struct wlr_layer_surface_v1 *ls = sup->scene_layer_surface->layer_surface;
		if (strcmp(ls->namespace, "waybar")) {
			continue;
		}
		int h = ls->current.actual_height + ls->current.margin.bottom;
		if (h > r) {
			r = h;
		}
	}
	return r;
}

/*
 * Lo que la barra de abajo dejará libre al ocultarse (para que «Dividir pantalla» reparta desde el principio con
 * ese espacio: si no, las ventanas se deslizarían dos veces). 0 si ya está oculta o no se oculta nunca.
 */
int
nel_barra_reserva_auto(struct output *output)
{
	if (!output || rc.nel_barra_auto <= 0 || output->nel_barra.ignora_zona) {
		return 0;
	}
	return reserva_barra(output);
}

bool
nel_barra_panel_sobre_barra(struct wlr_scene_layer_surface_v1 *layer, struct wlr_box *usable)
{
	struct wlr_layer_surface_v1 *ls = layer->layer_surface;
	struct output *output = ls->output ? ls->output->data : NULL;
	if (!output || !output->nel_barra.ignora_zona || !ls->namespace
			|| strncmp(ls->namespace, "nel", 3) || nel_barra_es_barra(layer)) {
		return false;
	}
	uint32_t a = ls->current.anchor;
	/* «Hoy» ocupa la pantalla pero deja ver la barra de abajo: también acaba encima de ella */
	bool hoy = !strcmp(ls->namespace, "nel-hoy");
	if (!hoy && (!(a & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) || (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP))) {
		return false;	/* solo los anclados abajo (lanzador…), no los de pantalla completa */
	}
	usable->height -= reserva_barra(output);
	return true;
}

/*
 * Paneles emergentes de Nel, su fichero de pid en $XDG_RUNTIME_DIR/nel y la señal al pulsar fuera:
 * SIGTERM cierra el panel; la isla es permanente y con SIGUSR1 solo se encoge.
 */
static const struct { const char *ns, *pid; int senal; } EMERGENTES[] = {
	{ "nel-launcher", "launcher", SIGTERM }, { "nel-full", "launcher", SIGTERM },
	{ "nel-agenda", "agenda", SIGTERM }, { "nel-quick", "quick", SIGTERM },
	{ "nel-wifi", "wifi", SIGTERM }, { "nel-areas", "areas", SIGTERM },
	{ "nel-dividir", "dividir", SIGTERM },	/* menú del botón «Dividir pantalla» */
	{ "nel-isla", "isla", SIGUSR1 },
};

static const char *
pid_de(const char *ns, int *senal)
{
	for (size_t i = 0; ns && i < sizeof(EMERGENTES) / sizeof(EMERGENTES[0]); i++) {
		if (!strcmp(ns, EMERGENTES[i].ns)) {
			*senal = EMERGENTES[i].senal;
			return EMERGENTES[i].pid;
		}
	}
	return NULL;
}

/* Avisa a un panel de Nel (SIGTERM = cerrar, SIGUSR1 = encoger la isla) por el pid de su fichero,
 * solo si de verdad es nel.py */
static void
cerrar_panel(const char *nombre, int senal)
{
	const char *run = getenv("XDG_RUNTIME_DIR");
	if (!run) {
		return;
	}
	char ruta[512], cmd[512];
	snprintf(ruta, sizeof(ruta), "%s/nel/%s.pid", run, nombre);
	FILE *f = fopen(ruta, "r");
	int pid = 0;
	if (!f) {
		return;
	}
	if (fscanf(f, "%d", &pid) != 1) {
		pid = 0;
	}
	fclose(f);
	if (pid <= 1) {
		return;
	}
	/* evitar un pid reutilizado por otro programa */
	snprintf(ruta, sizeof(ruta), "/proc/%d/cmdline", pid);
	f = fopen(ruta, "r");
	if (!f) {
		return;
	}
	size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);
	fclose(f);
	for (size_t i = 0; i < n; i++) {
		if (!cmd[i]) {
			cmd[i] = ' ';
		}
	}
	cmd[n] = '\0';
	if (strstr(cmd, "nel.py")) {
		kill(pid, senal);
		if (senal == SIGTERM) {
			wlr_log(WLR_INFO, "nel-paneles: cerrado «%s» (clic fuera)", nombre);
		}
	}
}

/* Espacio de nombres del panel al que pertenece una superficie (subiendo por los popups) */
static const char *
ns_de_superficie(struct wlr_surface *s)
{
	for (int i = 0; s && i < 8; i++) {
		s = wlr_surface_get_root_surface(s);
		struct wlr_layer_surface_v1 *ls = wlr_layer_surface_v1_try_from_wlr_surface(s);
		if (ls) {
			return ls->namespace;
		}
		struct wlr_xdg_popup *popup = wlr_xdg_popup_try_from_wlr_surface(s);
		if (!popup) {
			return NULL;
		}
		s = popup->parent;
	}
	return NULL;
}

void
nel_paneles_clic(struct server *server)
{
	struct cursor_context ctx = get_cursor_context(server);
	const char *pulsado = ctx.surface ? ns_de_superficie(ctx.surface) : NULL;
	/*
	 * sobre la barra, la búsqueda o la isla no se cierran los paneles: la N y el icono de áreas
	 * siguen funcionando como interruptores (la isla sí se encoge si se pulsa fuera de ella)
	 */
	bool en_barra = pulsado && (!strcmp(pulsado, "waybar") || !strcmp(pulsado, "nel-searchbar")
		|| !strcmp(pulsado, "nel-isla"));
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		for (int c = ZWLR_LAYER_SHELL_V1_LAYER_TOP; c <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; c++) {
			struct wlr_scene_node *nodo;
			wl_list_for_each(nodo, &output->layer_tree[c]->children, link) {
				struct lab_layer_surface *sup = capa_de(nodo);
				if (!sup || !sup->mapped) {
					continue;
				}
				const char *ns = sup->scene_layer_surface->layer_surface->namespace;
				int senal = 0;
				const char *pid = pid_de(ns, &senal);
				if (!pid || (pulsado && !strcmp(pulsado, ns))) {
					continue;
				}
				if (senal != SIGTERM || !en_barra) {
					cerrar_panel(pid, senal);
				}
			}
		}
	}
}
