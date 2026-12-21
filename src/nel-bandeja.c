// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: «bandeja» de escritorios en la isla.
 *
 * Al arrastrar una ventana hasta la isla (capa «nel-isla», arriba en el centro), la isla se despliega con una
 * miniatura de cada escritorio. Mientras se arrastra el puntero lo tiene Nel WM (la isla no recibe nada), así que
 * aquí se decide todo:
 *   - entrar en la zona de la isla → $RUN/nel/bandeja.json (escritorios y sus ventanas) + orden «bandeja abrir S»;
 *   - la isla deja en $RUN/nel/bandeja-rects dónde ha dibujado cada miniatura («x y ancho alto» por línea,
 *     relativo a su superficie); con eso se sabe sobre cuál está el puntero → «bandeja abrir S» (S = 1…4, 0 nada);
 *   - soltar sobre otro escritorio → la ventana vuelve a donde estaba antes de arrastrarla y pasa a ese
 *     escritorio (como «Mover a área de trabajo»); la isla avisa con «bandeja enviada N»;
 *   - salir de la zona, soltar fuera de una miniatura o cancelar → «bandeja cerrar».
 * Las órdenes van como las de «nel isla-orden»: $RUN/nel/isla-orden + SIGWINCH al pid de la isla.
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>
#include "common/macros.h"
#include "labwc.h"
#include "layers.h"
#include "nel-anim.h"
#include "nel-areas.h"
#include "nel-bandeja.h"
#include "nel-bloqueo.h"
#include "node.h"
#include "view.h"
#include "workspaces.h"

#define MAX_AREAS 8
#define ZONA_ALTO 56		/* px desde arriba de la isla que abren la bandeja */
#define ZONA_ANCHO 300		/* px a cada lado del centro de la isla */
#define MARGEN 60		/* abierta: se cierra al alejarse más que esto de las miniaturas */

static struct {
	bool abierta;
	int sobre;			/* 1…n bajo el puntero, 0 ninguna */
	int n;				/* miniaturas leídas */
	struct wlr_box r[MAX_AREAS];	/* miniaturas, en coordenadas del escritorio (layout) */
	struct timespec leido;		/* mtime del fichero de la isla ya leído */
	struct timespec abierta_en;
} B;

static const char *
run_nel(char *buf, size_t n, const char *nombre)
{
	const char *run = getenv("XDG_RUNTIME_DIR");
	if (!run) {
		return NULL;
	}
	snprintf(buf, n, "%s/nel/%s", run, nombre);
	return buf;
}

/* pid de la isla, solo si de verdad es nel.py (un pid reutilizado no recibe nada) */
static int
pid_isla(void)
{
	char ruta[512], cmd[512];
	if (!run_nel(ruta, sizeof(ruta), "isla.pid")) {
		return 0;
	}
	FILE *f = fopen(ruta, "r");
	int pid = 0;
	if (!f) {
		return 0;
	}
	if (fscanf(f, "%d", &pid) != 1) {
		pid = 0;
	}
	fclose(f);
	if (pid <= 1) {
		return 0;
	}
	snprintf(ruta, sizeof(ruta), "/proc/%d/cmdline", pid);
	f = fopen(ruta, "r");
	if (!f) {
		return 0;
	}
	size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);
	fclose(f);
	for (size_t i = 0; i < n; i++) {
		if (!cmd[i]) {
			cmd[i] = ' ';
		}
	}
	cmd[n] = '\0';
	return strstr(cmd, "nel.py") ? pid : 0;
}

static void
orden_isla(const char *texto)
{
	char ruta[512], tmp[520];
	int pid = pid_isla();
	if (!pid || !run_nel(ruta, sizeof(ruta), "isla-orden")) {
		return;
	}
	snprintf(tmp, sizeof(tmp), "%s.wm", ruta);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	fputs(texto, f);
	fclose(f);
	rename(tmp, ruta);
	kill(pid, SIGWINCH);
}

/* La superficie de la isla (layout): la primera capa «nel-isla» de cualquier salida */
static bool
caja_isla(struct server *server, struct wlr_box *caja)
{
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		for (int c = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM; c <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; c++) {
			struct wlr_scene_node *nodo;
			wl_list_for_each(nodo, &output->layer_tree[c]->children, link) {
				struct node_descriptor *d = nodo->data;
				if (!d || d->type != LAB_NODE_DESC_LAYER_SURFACE || !nodo->enabled) {
					continue;
				}
				struct lab_layer_surface *sup = node_layer_surface_from_node(nodo);
				struct wlr_layer_surface_v1 *ls = sup ? sup->scene_layer_surface->layer_surface : NULL;
				if (!ls || !ls->namespace || strcmp(ls->namespace, "nel-isla")) {
					continue;
				}
				int lx, ly;
				wlr_scene_node_coords(nodo, &lx, &ly);
				*caja = (struct wlr_box){ lx, ly, ls->current.actual_width, ls->current.actual_height };
				return caja->width > 0;
			}
		}
	}
	return false;
}

static void
escribir_json_texto(FILE *f, const char *s)
{
	fputc('"', f);
	for (; s && *s; s++) {
		if (*s == '"' || *s == '\\') {
			fputc('\\', f);
		}
		if ((unsigned char)*s >= 0x20) {
			fputc(*s, f);
		}
	}
	fputc('"', f);
}

/* Escritorios y sus ventanas (rectángulos de 0 a 1 sobre la salida de cada una) para las miniaturas */
static void
escribir_estado(struct server *server, struct view *arrastrada)
{
	char ruta[512], tmp[520];
	if (!run_nel(ruta, sizeof(ruta), "bandeja.json")) {
		return;
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", ruta);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	struct output *out = output_nearest_to_cursor(server);
	struct wlr_box pant = {0};
	if (out) {
		wlr_output_layout_get_box(server->output_layout, out->wlr_output, &pant);
	}
	if (pant.width <= 0 || pant.height <= 0) {
		pant = (struct wlr_box){0, 0, 1920, 1080};
	}
	int actual = 0, i = 0;
	struct workspace *ws;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		i++;
		if (ws == server->workspaces.current) {
			actual = i;
		}
	}
	fprintf(f, "{\"actual\": %d, \"pantalla\": [%d, %d], \"arrastrada\": {\"app_id\": ",
		actual, pant.width, pant.height);
	escribir_json_texto(f, arrastrada ? view_get_string_prop(arrastrada, "app_id") : "");
	fputs(", \"titulo\": ", f);
	escribir_json_texto(f, arrastrada ? view_get_string_prop(arrastrada, "title") : "");
	fputs("}, \"nombres\": [", f);
	i = 0;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		fputs(i++ ? ", " : "", f);
		escribir_json_texto(f, ws->name);
	}
	fputs("], \"areas\": [", f);
	i = 0;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		fputs(i++ ? ", [" : "[", f);
		int k = 0;
		struct view *v;
		/* server->views va de arriba abajo: al revés, para que la isla pinte las de delante al final */
		wl_list_for_each_reverse(v, &server->views, link) {
			if (v->workspace != ws || !v->mapped || v->minimized || v == arrastrada
					|| v->visible_on_all_workspaces) {
				continue;
			}
			struct wlr_box g = v->current;
			fprintf(f, "%s{\"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d, \"app_id\": ", k++ ? ", " : "",
				(int)(10000L * (g.x - pant.x) / pant.width), (int)(10000L * (g.y - pant.y) / pant.height),
				(int)(10000L * g.width / pant.width), (int)(10000L * g.height / pant.height));
			escribir_json_texto(f, view_get_string_prop(v, "app_id"));
			fputc('}', f);
		}
		fputc(']', f);
	}
	fputs("]}\n", f);
	fclose(f);
	rename(tmp, ruta);
}

/* Dónde dibujó la isla las miniaturas (si cambió el fichero desde la última vez) */
static void
leer_rects(struct server *server)
{
	char ruta[512];
	struct stat st;
	if (!run_nel(ruta, sizeof(ruta), "bandeja-rects") || stat(ruta, &st)) {
		return;
	}
	/* uno viejo (de otra vez) no vale: la isla lo reescribe al abrirse */
	if (st.st_mtim.tv_sec < B.abierta_en.tv_sec
			|| (st.st_mtim.tv_sec == B.abierta_en.tv_sec && st.st_mtim.tv_nsec < B.abierta_en.tv_nsec)) {
		return;
	}
	if (st.st_mtim.tv_sec == B.leido.tv_sec && st.st_mtim.tv_nsec == B.leido.tv_nsec) {
		return;
	}
	struct wlr_box isla;
	if (!caja_isla(server, &isla)) {
		return;
	}
	FILE *f = fopen(ruta, "r");
	if (!f) {
		return;
	}
	B.leido = st.st_mtim;
	B.n = 0;
	int x, y, w, h;
	while (B.n < MAX_AREAS && fscanf(f, "%d %d %d %d", &x, &y, &w, &h) == 4) {
		B.r[B.n++] = (struct wlr_box){ isla.x + x, isla.y + y, w, h };
	}
	fclose(f);
}

/* ---------- la ventana encogida bajo el puntero (fase 2) ----------
 * Mientras la bandeja está abierta la ventana de verdad se oculta y se enseña una copia (nel_copia, como las
 * miniaturas de la vista de áreas) al 16 % bajo el puntero, ENCIMA de la isla (en la raíz de la escena, debajo
 * del bloqueo: nel_bloqueo_encima), para que no la tape. Al alejarse vuelve a crecer;
 * al soltarla en otro escritorio la copia vuela a su miniatura y se desvanece. */
#define ESC_MIN 0.16f
#define DUR_ESCALA 200
#define DUR_VUELO 320
#define MUELLE_MS 800		/* quieto encima de otro escritorio: se salta a él con la ventana en la mano */

enum modo_copia { C_NADA, C_ESCALA, C_VUELO };
static struct {
	struct server *server;
	struct view *view;		/* la ventana oculta mientras haya copia en escala (NULL en el vuelo) */
	struct nel_copia *copia;
	struct wlr_box base;		/* caja visible de la ventana al copiarla */
	double fx, fy;			/* punto agarrado, en fracción de la caja */
	enum modo_copia modo;
	float esc, esc0, esc1;
	struct wlr_box desde, hasta;
	struct timespec t0;
	int dur;
	struct wl_event_source *t_anim, *t_muelle;
	bool bloq;			/* tras saltar de escritorio: no reabrir hasta salir de la zona */
} C;

static float
ms_desde(struct timespec *t0)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (t.tv_sec - t0->tv_sec) * 1000.0f + (t.tv_nsec - t0->tv_nsec) / 1e6f;
}

static struct wlr_box
caja_escala(float esc)
{
	double cx = C.server->seat.cursor->x, cy = C.server->seat.cursor->y;
	int w = C.base.width * esc, h = C.base.height * esc;
	return (struct wlr_box){ cx - C.fx * w, cy - C.fy * h, MAX(w, 1), MAX(h, 1) };
}

static float
alfa_escala(float esc)
{
	return 1.0f - 0.12f * (1.0f - esc) / (1.0f - ESC_MIN);
}

/* quita la copia; si la ventana estaba oculta por ella, vuelve a verse */
static void
copia_fin(void)
{
	if (C.copia) {
		nel_copia_destruir(C.copia);
		C.copia = NULL;
	}
	if (C.view && C.view->scene_tree) {
		wlr_scene_node_set_enabled(&C.view->scene_tree->node, true);
	}
	C.view = NULL;
	C.modo = C_NADA;
	if (C.t_anim) {
		wl_event_source_timer_update(C.t_anim, 0);
	}
}

static void
anim_paso(void)
{
	float t = C.dur > 0 ? ms_desde(&C.t0) / C.dur : 1.0f;
	float e = nel_interpolar(t > 1.0f ? 1.0f : t);
	if (C.modo == C_ESCALA) {
		C.esc = C.esc0 + (C.esc1 - C.esc0) * e;
		nel_copia_colocar(C.copia, caja_escala(C.esc), alfa_escala(C.esc));
		if (t >= 1.0f && C.esc1 >= 1.0f) {
			copia_fin();		/* ha vuelto a su tamaño: la de verdad otra vez */
			return;
		}
	} else if (C.modo == C_VUELO) {
		struct wlr_box b = {
			C.desde.x + (C.hasta.x - C.desde.x) * e, C.desde.y + (C.hasta.y - C.desde.y) * e,
			MAX(1, C.desde.width + (C.hasta.width - C.desde.width) * e),
			MAX(1, C.desde.height + (C.hasta.height - C.desde.height) * e) };
		nel_copia_colocar(C.copia, b, alfa_escala(ESC_MIN) * (1.0f - e));
		if (t >= 1.0f) {
			copia_fin();
			return;
		}
	}
	if (t < 1.0f && C.t_anim) {
		wl_event_source_timer_update(C.t_anim, 16);
	}
}

static int
anim_tic(void *data)
{
	(void)data;
	if (C.modo != C_NADA && C.copia) {
		anim_paso();
	}
	return 0;
}

static void
animar(enum modo_copia modo, int dur)
{
	C.modo = modo;
	C.dur = nel_anim_duracion(dur);
	clock_gettime(CLOCK_MONOTONIC, &C.t0);
	if (!C.t_anim) {
		C.t_anim = wl_event_loop_add_timer(C.server->wl_event_loop, anim_tic, NULL);
	}
	anim_paso();
}

static void
copia_encoger(struct view *view)
{
	if (C.copia && C.modo == C_ESCALA && C.view == view) {
		C.esc0 = C.esc; C.esc1 = ESC_MIN;	/* volvía a crecer: otra vez a encogerse */
		animar(C_ESCALA, DUR_ESCALA);
		return;
	}
	copia_fin();
	if (!view->scene_tree) {
		return;
	}
	C.base = nel_anim_caja_visible(view, view->current);
	if (C.base.width <= 0 || C.base.height <= 0) {
		return;
	}
	double cx = C.server->seat.cursor->x, cy = C.server->seat.cursor->y;
	C.fx = (cx - C.base.x) / C.base.width;
	C.fy = (cy - C.base.y) / C.base.height;
	C.copia = nel_copia_crear_recortada(&C.server->scene->tree, &view->scene_tree->node, C.base);
	if (!C.copia || nel_copia_vacia(C.copia)) {
		nel_copia_destruir(C.copia);
		C.copia = NULL;
		return;
	}
	wlr_scene_node_raise_to_top(&nel_copia_arbol(C.copia)->node);
	nel_bloqueo_encima(C.server);	/* ¡nunca sobre la pantalla de bloqueo! */
	wlr_scene_node_set_enabled(&view->scene_tree->node, false);
	C.view = view;
	C.esc = C.esc0 = 1.0f;
	C.esc1 = ESC_MIN;
	animar(C_ESCALA, DUR_ESCALA);
}

static void
copia_crecer(void)
{
	if (!C.copia || C.modo != C_ESCALA) {
		return;
	}
	C.esc0 = C.esc; C.esc1 = 1.0f;
	animar(C_ESCALA, DUR_ESCALA);
}

/* ---------- abrir / cerrar ---------- */
static void
muelle_parar(void)
{
	if (C.t_muelle) {
		wl_event_source_timer_update(C.t_muelle, 0);
	}
}

static void
abrir(struct server *server)
{
	B.abierta = true;
	B.sobre = 0;
	B.n = 0;
	B.leido = (struct timespec){0};
	clock_gettime(CLOCK_REALTIME, &B.abierta_en);
	escribir_estado(server, server->grabbed_view);
	orden_isla("bandeja abrir 0");
	copia_encoger(server->grabbed_view);
	wlr_log(WLR_INFO, "nel-bandeja: abierta");
}

/* animar: la ventana vuelve a crecer bajo el puntero (sigue el arrastre); si no, aparece ya */
static void
cerrar(bool animar_copia)
{
	muelle_parar();
	if (animar_copia) {
		copia_crecer();
	} else if (C.modo == C_ESCALA) {
		copia_fin();
	}
	if (!B.abierta) {
		return;
	}
	B.abierta = false;
	B.sobre = 0;
	B.n = 0;
	orden_isla("bandeja cerrar");
	wlr_log(WLR_INFO, "nel-bandeja: cerrada");
}

static struct workspace *
area_n(struct server *server, int n)
{
	struct workspace *w;
	int i = 0;
	wl_list_for_each(w, &server->workspaces.all, link) {
		if (++i == n) {
			return w;
		}
	}
	return NULL;
}

/* quieto encima de otro escritorio: se salta a él con la ventana en la mano (y se sigue arrastrando) */
static int
muelle_tic(void *data)
{
	(void)data;
	struct server *server = C.server;
	struct view *view = server ? server->grabbed_view : NULL;
	if (!B.abierta || !view || server->input_mode != LAB_INPUT_STATE_MOVE) {
		return 0;
	}
	int n = B.sobre;
	struct workspace *ws = area_n(server, n);
	if (!ws || ws == view->workspace || view->visible_on_all_workspaces) {
		return 0;
	}
	cerrar(false);			/* la ventana, otra vez a su tamaño bajo el puntero */
	char t[32];
	snprintf(t, sizeof(t), "bandeja saltada %d", n);
	orden_isla(t);
	view_move_to_workspace(view, ws);
	workspaces_switch_to(ws, /* update_focus */ false);
	nel_areas_cambio(server);
	C.bloq = true;
	wlr_log(WLR_INFO, "nel-bandeja: salto al área %d con la ventana", n);
	return 0;
}

void
nel_bandeja_mover(struct server *server)
{
	struct view *view = server->grabbed_view;
	C.server = server;
	if (!view || nel_bloqueada(server)) {
		return;
	}
	struct wlr_box isla;
	if (!caja_isla(server, &isla)) {
		cerrar(true);
		return;
	}
	double cx = server->seat.cursor->x, cy = server->seat.cursor->y;
	double centro = isla.x + isla.width / 2.0;
	bool en_zona = cy >= isla.y && cy < isla.y + ZONA_ALTO && cx > centro - ZONA_ANCHO && cx < centro + ZONA_ANCHO;
	if (C.bloq) {
		if (cy < isla.y + ZONA_ALTO + 40 && cx > centro - ZONA_ANCHO && cx < centro + ZONA_ANCHO) {
			return;
		}
		C.bloq = false;
	}
	if (C.modo == C_ESCALA && C.copia) {
		nel_copia_colocar(C.copia, caja_escala(C.esc), alfa_escala(C.esc));	/* sigue al puntero */
	}
	if (!B.abierta) {
		if (en_zona) {
			abrir(server);
		}
		return;
	}
	leer_rects(server);
	/* lejos de las miniaturas (o, sin ellas todavía, de la isla): se cierra */
	struct wlr_box zona = { centro - ZONA_ANCHO, isla.y, 2 * ZONA_ANCHO, ZONA_ALTO + 160 };
	if (B.n) {
		int x1 = B.r[0].x, y1 = B.r[0].y, x2 = x1 + B.r[0].width, y2 = y1 + B.r[0].height;
		for (int i = 1; i < B.n; i++) {
			x1 = MIN(x1, B.r[i].x); y1 = MIN(y1, B.r[i].y);
			x2 = MAX(x2, B.r[i].x + B.r[i].width); y2 = MAX(y2, B.r[i].y + B.r[i].height);
		}
		zona = (struct wlr_box){ x1 - MARGEN, isla.y, x2 - x1 + 2 * MARGEN, y2 - isla.y + MARGEN };
	}
	if (cx < zona.x || cx > zona.x + zona.width || cy > zona.y + zona.height) {
		cerrar(true);
		return;
	}
	int sobre = 0;
	for (int i = 0; i < B.n; i++) {
		/* un poco de holgura entre miniaturas: cuenta la más cercana en horizontal */
		if (cx >= B.r[i].x - 6 && cx <= B.r[i].x + B.r[i].width + 6
				&& cy >= B.r[i].y - 10 && cy <= B.r[i].y + B.r[i].height + 26) {
			sobre = i + 1;
			break;
		}
	}
	if (sobre != B.sobre) {
		B.sobre = sobre;
		char t[32];
		snprintf(t, sizeof(t), "bandeja abrir %d", sobre);
		orden_isla(t);
		muelle_parar();
		struct workspace *ws = area_n(server, sobre);
		if (ws && ws != view->workspace) {
			if (!C.t_muelle) {
				C.t_muelle = wl_event_loop_add_timer(server->wl_event_loop, muelle_tic, NULL);
			}
			wl_event_source_timer_update(C.t_muelle, MUELLE_MS);
		}
	}
}

bool
nel_bandeja_soltar(struct view *view)
{
	C.bloq = false;
	if (!B.abierta) {
		return false;
	}
	struct server *server = view->server;
	int destino = B.sobre;
	struct workspace *ws = area_n(server, destino);
	if (ws && ws == view->workspace) {
		cerrar(false);	/* en su propio escritorio («aquí»): vuelve a donde estaba */
		view_move(view, server->grab_box.x, server->grab_box.y);
		return true;
	}
	if (!ws || view->visible_on_all_workspaces) {
		cerrar(false);	/* fuera de una miniatura: como un arrastre normal */
		return false;
	}
	muelle_parar();
	B.abierta = false;
	B.sobre = 0;
	/* la copia vuela a la miniatura y se desvanece; la de verdad, ya visible, se va al otro escritorio */
	if (C.copia && C.modo == C_ESCALA && destino <= B.n) {
		struct wlr_box r = B.r[destino - 1];
		C.desde = caja_escala(C.esc);
		int w = r.width / 2, h = MAX(1, (int)((double)C.desde.height * w / MAX(C.desde.width, 1)));
		C.hasta = (struct wlr_box){ r.x + (r.width - w) / 2, r.y + (r.height - h) / 2, w, h };
		if (C.view && C.view->scene_tree) {
			wlr_scene_node_set_enabled(&C.view->scene_tree->node, true);
		}
		C.view = NULL;
		animar(C_VUELO, DUR_VUELO);
	} else {
		copia_fin();
	}
	/* vuelve a donde estaba antes de arrastrarla (la había subido hasta la isla) y cambia de escritorio */
	view_move(view, server->grab_box.x, server->grab_box.y);
	view_move_to_workspace(view, ws);
	if (server->active_view == view) {
		desktop_focus_topmost_view(server);
	}
	nel_areas_cambio(server);
	char t[32];
	snprintf(t, sizeof(t), "bandeja enviada %d", destino);
	orden_isla(t);
	wlr_log(WLR_INFO, "nel-bandeja: ventana enviada al área %d", destino);
	return true;
}

void
nel_bandeja_cancelar(void)
{
	C.bloq = false;
	cerrar(false);
}
