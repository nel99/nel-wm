// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: windows for Nel Cápsulas (nel-capsula, isla).
 *
 * FIFO commands (nel-wm-$WAYLAND_DISPLAY.fifo), one per line:
 *   «capsula listar N»   writes $XDG_RUNTIME_DIR/nel/capsula-ventanas-$WAYLAND_DISPLAY.json (atomic) with
 *                        "pedido": N, the main output (size, scale, usable area), mode, current area and every
 *                        window: id, app_id, title, pid, area, REAL box (content, without decorations; the
 *                        original one if a window mode moved it, the natural one if maximized/tiled),
 *                        maximized, minimized, fullscreen, stacking (bottom → top) and parent (dialogs).
 *                        Plus "colocadas" {token: id} and how many placements are still waiting.
 *   «capsula colocar TOKEN APP_ID AREA X Y W H FLAGS»
 *                        the next new window of that app (no parent) opens in area AREA (1…) with that box;
 *                        FLAGS: «-» or any of «M» (maximized) «m» (minimized). The size goes in the initial
 *                        configure (xdg) so the window appears already at its size. Waits 20 s at most.
 *   «capsula mover ID AREA X Y W H FLAGS»   the same for a window that is already open.
 *   «capsula olvidar»    drops the waiting placements.
 *   «capsula subir ID»   brings that window to the front of its area (to rebuild the saved stacking);
 *   «capsula enfocar»    focuses the topmost window of the current area.
 *   «capsula cerrar ID»  asks that window to close, as its close button does (the app may ask to save first;
 *                        nothing is ever killed).
 */
#define _POSIX_C_SOURCE 200809L
#include "nel-capsulas.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>
#include "labwc.h"
#include "nel-areas.h"
#include "view.h"
#include "workspaces.h"

#define MAX_COLA 48
#define MAX_HECHAS 64
#define ESPERA_MS 20000

struct colocar {
	char token[40];
	char app_id[128];
	int area;
	struct wlr_box caja;
	bool max, min;
	int64_t t;
};

static struct colocar cola[MAX_COLA];
static int n_cola;
static struct { char token[40]; uint32_t id; } hechas[MAX_HECHAS];
static int n_hechas, sig_hecha;
static uint32_t sig_id = 1;
static char ruta_lista[512];

static int64_t
ahora_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

uint32_t
nel_capsulas_id(struct view *view)
{
	if (!view->nel_id) {
		view->nel_id = sig_id++;
	}
	return view->nel_id;
}

static void
caducar(void)
{
	int64_t t = ahora_ms();
	int j = 0;
	for (int i = 0; i < n_cola; i++) {
		if (t - cola[i].t < ESPERA_MS) {
			cola[j++] = cola[i];
		} else {
			wlr_log(WLR_INFO, "nel-capsulas: %s (%s) no apareció", cola[i].token, cola[i].app_id);
		}
	}
	n_cola = j;
}

static int
buscar_cola(const char *app_id)
{
	caducar();
	for (int i = 0; app_id && *app_id && i < n_cola; i++) {
		if (!strcasecmp(cola[i].app_id, app_id)) {
			return i;	/* the oldest one first: windows of the same app map in launch order */
		}
	}
	return -1;
}

static struct workspace *
area_n(struct server *server, int n)
{
	int i = 0;
	struct workspace *ws, *ultima = NULL;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		ultima = ws;
		if (++i == n) {
			return ws;
		}
	}
	return ultima;		/* more areas than now: the last one */
}

/* the box the user gave the window (not the one a mode, maximize or tiling gave it) */
static struct wlr_box
caja_real(struct view *view)
{
	if (view->nel_modo.guardada && !wlr_box_empty(&view->nel_modo.orig)) {
		return view->nel_modo.orig;
	}
	if (!view_is_floating(view) && !wlr_box_empty(&view->natural_geometry)) {
		return view->natural_geometry;
	}
	return view->pending;
}

static void
aplicar(struct view *view, int area, struct wlr_box caja, bool max, bool min)
{
	struct server *server = view->server;
	struct workspace *ws = area_n(server, area);
	if (view->fullscreen) {
		view_set_fullscreen(view, false);
	}
	if (view->minimized && !min) {
		view_minimize(view, false);
	}
	if (ws && ws != view->workspace) {
		view_move_to_workspace(view, ws);
		if (server->active_view == view && ws != server->workspaces.current) {
			desktop_focus_topmost_view(server);
		}
	}
	if (!wlr_box_empty(&caja)) {
		if (view->maximized != VIEW_AXIS_NONE) {
			view_maximize(view, VIEW_AXIS_NONE, /*store_natural_geometry*/ false);
		}
		view_set_untiled(view);
		view->nel_modo.guardada = false;	/* from now on, this is its real place */
		view_move_resize(view, caja);
		if (max) {
			view->natural_geometry = caja;
			view_maximize(view, VIEW_AXIS_BOTH, /*store_natural_geometry*/ false);
		}
	}
	if (min && !view->minimized) {
		view_minimize(view, true);
	}
	nel_areas_cambio(server);
}

bool
nel_capsulas_tamano(const char *app_id, int *w, int *h)
{
	int i = buscar_cola(app_id);
	if (i < 0 || wlr_box_empty(&cola[i].caja)) {
		return false;
	}
	*w = cola[i].caja.width;
	*h = cola[i].caja.height;
	return true;
}

void
nel_capsulas_mapeada(struct view *view)
{
	nel_capsulas_id(view);
	if (!n_cola || view_get_root(view) != view) {
		return;		/* dialogs are never placed */
	}
	int i = buscar_cola(view_get_string_prop(view, "app_id"));
	if (i < 0) {
		return;
	}
	struct colocar c = cola[i];
	memmove(&cola[i], &cola[i + 1], (n_cola - i - 1) * sizeof(cola[0]));
	n_cola--;
	aplicar(view, c.area, c.caja, c.max, c.min);
	snprintf(hechas[sig_hecha].token, sizeof(hechas[0].token), "%s", c.token);
	hechas[sig_hecha].id = view->nel_id;
	sig_hecha = (sig_hecha + 1) % MAX_HECHAS;
	if (n_hechas < MAX_HECHAS) {
		n_hechas++;
	}
	wlr_log(WLR_INFO, "nel-capsulas: %s colocada en el área %d (%d,%d %dx%d%s%s)", c.token, c.area,
		c.caja.x, c.caja.y, c.caja.width, c.caja.height, c.max ? ", maximizada" : "",
		c.min ? ", minimizada" : "");
}

/* ---------------------------------------------------------------- listing */

static void
texto(FILE *f, const char *s)
{
	fputc('"', f);
	for (; s && *s; s++) {
		unsigned char ch = (unsigned char)*s;
		if (ch == '"' || ch == '\\') {
			fputc('\\', f);
			fputc(ch, f);
		} else if (ch >= 0x20) {
			fputc(ch, f);
		}
	}
	fputc('"', f);
}

static void
caja_json(FILE *f, struct wlr_box b)
{
	fprintf(f, "{\"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d}", b.x, b.y, b.width, b.height);
}

static struct output *
salida_principal(struct server *server)
{
	if (server->active_view && output_is_usable(server->active_view->output)) {
		return server->active_view->output;
	}
	struct output *o = output_nearest_to_cursor(server);
	return output_is_usable(o) ? o : NULL;
}

static void
listar(struct server *server, int pedido)
{
	if (!ruta_lista[0]) {
		const char *run = getenv("XDG_RUNTIME_DIR");
		const char *wd = getenv("WAYLAND_DISPLAY");
		if (!run || !wd) {
			return;
		}
		snprintf(ruta_lista, sizeof(ruta_lista), "%s/nel/capsula-ventanas-%s.json", run, wd);
	}
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp", ruta_lista);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	caducar();
	fprintf(f, "{\"pedido\": %d, \"salida\": ", pedido);
	struct output *o = salida_principal(server);
	if (o) {
		struct wlr_box b;
		wlr_output_layout_get_box(server->output_layout, o->wlr_output, &b);
		struct wlr_box u = o->usable_area;
		u.x += b.x;
		u.y += b.y;
		fputs("{\"nombre\": ", f);
		texto(f, o->wlr_output->name);
		/* the scale without printf's %f: with a Spanish locale it writes «1,250» (not JSON) */
		int mil = (int)(o->wlr_output->scale * 1000.0f + 0.5f);
		fprintf(f, ", \"x\": %d, \"y\": %d, \"ancho\": %d, \"alto\": %d, \"escala\": %d.%03d, \"util\": ",
			b.x, b.y, b.width, b.height, mil / 1000, mil % 1000);
		caja_json(f, u);
		fputc('}', f);
	} else {
		fputs("null", f);
	}
	fputs(", \"modo\": ", f);
	texto(f, nel_areas_modo());
	int actual = 0, total = 0;
	struct workspace *ws;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		total++;
		if (ws == server->workspaces.current) {
			actual = total;
		}
	}
	fprintf(f, ", \"actual\": %d, \"total\": %d, \"ventanas\": [", actual, total);
	int apilado = 0, a = 0;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		a++;
		struct wlr_scene_node *nodo;
		wl_list_for_each(nodo, &ws->tree->children, link) {	/* bottom → top */
			struct view *view;
			wl_list_for_each(view, &server->views, link) {
				if (&view->scene_tree->node != nodo || !(view->mapped || view->minimized)) {
					continue;
				}
				struct view *raiz = view_get_root(view);
				pid_t pid = view->impl->get_pid ? view->impl->get_pid(view) : 0;
				fprintf(f, "%s\n  {\"id\": %u, \"app_id\": ", apilado ? "," : "", nel_capsulas_id(view));
				texto(f, view_get_string_prop(view, "app_id"));
				fputs(", \"titulo\": ", f);
				texto(f, view_get_string_prop(view, "title"));
				fprintf(f, ", \"pid\": %d, \"area\": %d, \"caja\": ", (int)pid, a);
				caja_json(f, caja_real(view));
				fprintf(f, ", \"maximizada\": %s, \"minimizada\": %s, \"pantalla_completa\": %s"
					", \"apilado\": %d, \"padre\": ",
					view->maximized == VIEW_AXIS_BOTH ? "true" : "false",
					view->minimized ? "true" : "false", view->fullscreen ? "true" : "false",
					apilado++);
				if (raiz && raiz != view) {
					fprintf(f, "%u}", nel_capsulas_id(raiz));
				} else {
					fputs("null}", f);
				}
				break;
			}
		}
	}
	fputs("\n], \"colocadas\": {", f);
	for (int i = 0; i < n_hechas; i++) {
		int k = (sig_hecha - n_hechas + i + MAX_HECHAS) % MAX_HECHAS;
		fputs(i ? ", " : "", f);
		texto(f, hechas[k].token);
		fprintf(f, ": %u", hechas[k].id);
	}
	fprintf(f, "}, \"pendientes\": %d}\n", n_cola);
	fclose(f);
	rename(tmp, ruta_lista);
}

/* ---------------------------------------------------------------- commands */

static bool
banderas(const char *s, bool *max, bool *min)
{
	*max = s && strchr(s, 'M');
	*min = s && strchr(s, 'm');
	return true;
}

void
nel_capsulas_orden(struct server *server, const char *s)
{
	int n, area;
	struct wlr_box b;
	char fl[8] = "-";
	if (sscanf(s, "listar %d", &n) == 1) {
		listar(server, n);
		return;
	}
	if (!strncmp(s, "olvidar", 7)) {
		n_cola = 0;
		return;
	}
	char token[40], app_id[128];
	if (sscanf(s, "colocar %39s %127s %d %d %d %d %d %7s", token, app_id, &area, &b.x, &b.y,
			&b.width, &b.height, fl) >= 7) {
		caducar();
		if (n_cola >= MAX_COLA || b.width < 0 || b.height < 0) {
			wlr_log(WLR_ERROR, "nel-capsulas: no se puede colocar %s", token);
			return;
		}
		struct colocar *c = &cola[n_cola++];
		*c = (struct colocar){ .area = area, .caja = b, .t = ahora_ms() };
		snprintf(c->token, sizeof(c->token), "%s", token);
		snprintf(c->app_id, sizeof(c->app_id), "%s", app_id);
		banderas(fl, &c->max, &c->min);
		return;
	}
	unsigned int id;
	if (!strncmp(s, "enfocar", 7)) {
		desktop_focus_topmost_view(server);
		return;
	}
	if (sscanf(s, "subir %u", &id) == 1) {
		struct view *view;
		wl_list_for_each(view, &server->views, link) {
			if (view->nel_id == id && view->mapped) {
				view_move_to_front(view);
				return;
			}
		}
		return;
	}
	if (sscanf(s, "cerrar %u", &id) == 1) {
		struct view *view;
		wl_list_for_each(view, &server->views, link) {
			if (view->nel_id == id && (view->mapped || view->minimized)) {
				wlr_log(WLR_INFO, "nel-capsulas: cerrar %u (%s)", id,
					view_get_string_prop(view, "app_id"));
				view_close(view);
				return;
			}
		}
		return;
	}
	if (sscanf(s, "mover %u %d %d %d %d %d %7s", &id, &area, &b.x, &b.y, &b.width, &b.height, fl) >= 6) {
		struct view *view;
		wl_list_for_each(view, &server->views, link) {
			if (view->nel_id == id && (view->mapped || view->minimized)) {
				bool max, min;
				banderas(fl, &max, &min);
				aplicar(view, area, b, max, min);
				return;
			}
		}
		wlr_log(WLR_INFO, "nel-capsulas: no hay ventana %u", id);
		return;
	}
	wlr_log(WLR_INFO, "nel-capsulas: orden desconocida «%s»", s);
}

void
nel_capsulas_fin(void)
{
	if (ruta_lista[0]) {
		unlink(ruta_lista);
	}
}
