// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: canal local de áreas de trabajo.
 *
 * Estado:  $XDG_RUNTIME_DIR/nel/areas-$WAYLAND_DISPLAY.json
 *          {"actual": 1, "total": 4, "nombres": ["Área 1", …], "ventanas": [3, 0, 1, 0]}
 *          (actual empieza en 1; ventanas = mapeadas + minimizadas de cada área)
 * Órdenes: $XDG_RUNTIME_DIR/nel/nel-wm-$WAYLAND_DISPLAY.fifo, una por línea:
 *          «area N» (1…total) → cambia a esa área (con la animación de deslizamiento)
 *          «modo X» (libre, atenuar, escenario, mosaico, bordes, profundidad) → modo de ventanas, global
 *          El estado también dice el modo, si se arrastra/redimensiona una ventana («interactivo», para
 *          que la isla no se abra sola) y si hay una ventana a pantalla completa en el área actual.
 * Ambos en el directorio de ejecución del usuario (0700): solo accesibles para él.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/util/log.h>
#include "nel-bloqueo.h"
#include "nel-modos.h"
#include "nel-reparto.h"
#include "nel-tactil-prueba.h"
#include "labwc.h"
#include "nel-anim.h"
#include "nel-areas.h"
#include "nel-oscura.h"
#include "nel-capsulas.h"
#include "input/keyboard.h"
#include "nel-barra.h"
#include "nel-escala.h"
#include "nel-vista.h"
#include "nel-fundido.h"
#include "view.h"
#include "workspaces.h"

static char ruta_estado[512];
static char ruta_fifo[512];
static int fifo_fd = -1;
static struct wl_event_source *fifo_src;
static struct wl_event_source *idle_src;
static char linea[256];
static size_t linea_len;
static const char *const MODOS[] = {"libre", "atenuar", "escenario", "mosaico", "bordes", "profundidad", NULL};
static const char *modo_actual = "libre";

const char *
nel_areas_modo(void)
{
	return modo_actual;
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

static void
publicar(void *data)
{
	struct server *server = data;
	idle_src = NULL;
	if (!ruta_estado[0]) {
		return;
	}
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp", ruta_estado);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	int total = 0, actual = 0;
	struct workspace *ws;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		total++;
		if (ws == server->workspaces.current) {
			actual = total;
		}
	}
	fprintf(f, "{\"actual\": %d, \"total\": %d, \"nombres\": [", actual, total);
	int i = 0;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		fputs(i++ ? ", " : "", f);
		escribir_json_texto(f, ws->name);
	}
	fputs("], \"ventanas\": [", f);
	i = 0;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		int n = 0;
		struct view *view;
		wl_list_for_each(view, &server->views, link) {
			if (view->workspace == ws && (view->mapped || view->minimized)
					&& !view->visible_on_all_workspaces) {
				n++;
			}
		}
		fprintf(f, "%s%d", i++ ? ", " : "", n);
	}
	/* ventana activa: app y título (la barra del estilo Flujo los enseña) */
	fputs("], \"activa\": {\"app_id\": ", f);
	struct view *av = server->active_view;
	escribir_json_texto(f, av ? view_get_string_prop(av, "app_id") : "");
	fputs(", \"titulo\": ", f);
	escribir_json_texto(f, av ? view_get_string_prop(av, "title") : "");
	/* % de «Arrastrar» (0 = no se puede: maximizada, pantalla completa…): pastillas dibujadas por la app */
	fprintf(f, ", \"escala\": %d", av ? (int)lround(nel_escala_porcentaje(av)) : 0);
	fputs("}, \"modo\": ", f);
	escribir_json_texto(f, modo_actual);
	/* arrastrando o redimensionando una ventana: la isla no se abre sola al pasar por encima */
	bool interactivo = server->input_mode == LAB_INPUT_STATE_MOVE
		|| server->input_mode == LAB_INPUT_STATE_RESIZE;
	bool completa = false;
	struct view *v;
	wl_list_for_each(v, &server->views, link) {
		if (v->mapped && v->fullscreen && v->workspace == server->workspaces.current) {
			completa = true;
			break;
		}
	}
	fprintf(f, ", \"interactivo\": %s, \"pantalla_completa\": %s",
		interactivo ? "true" : "false", completa ? "true" : "false");
	nel_reparto_json(f);	/* «Dividir pantalla» del escritorio actual */
	fputs("}\n", f);
	fclose(f);
	rename(tmp, ruta_estado);
}

void
nel_areas_publicar(struct server *server)
{
	if (!idle_src && ruta_estado[0]) {
		idle_src = wl_event_loop_add_idle(server->wl_event_loop, publicar, server);
	}
}

void
nel_areas_cambio(struct server *server)
{
	/* Nel WM: lo que cambia las áreas puede cambiar también la barra automática y los modos */
	nel_barra_cambio(server);
	nel_modos_cambio(server);
	nel_reparto_cambio(server);
	if (!idle_src && ruta_estado[0]) {
		idle_src = wl_event_loop_add_idle(server->wl_event_loop, publicar, server);
	}
}

/*
 * «app ID [ID…]» (nel-pin, apps fijadas de la barra): si la ventana activa es de esa app, se minimiza;
 * si no, su ventana más reciente (server->views va de la de delante a la de atrás) se restaura si estaba
 * minimizada, se sube, recibe el foco y, si está en otra área, se cambia a esa área (desktop_focus_view).
 */
static bool
es_de_app(struct view *view, char ids[][64], int n)
{
	const char *a = view_get_string_prop(view, "app_id");
	if (!a || !*a) {
		return false;
	}
	for (int i = 0; i < n; i++) {
		if (!strcasecmp(a, ids[i])) {
			return true;
		}
	}
	return false;
}

static void
orden_app(struct server *server, const char *lista)
{
	char ids[8][64];
	int n = 0;
	const char *p = lista;
	while (*p && n < 8) {
		while (*p == ' ') {
			p++;
		}
		int l = 0;
		while (p[l] && p[l] != ' ' && l < 63) {
			ids[n][l] = p[l];
			l++;
		}
		if (!l) {
			break;
		}
		ids[n++][l] = '\0';
		p += l;
	}
	if (!n) {
		return;
	}
	nel_vista_cancelar();
	struct view *activa = server->active_view;
	if (activa && activa->mapped && !activa->minimized && es_de_app(activa, ids, n)
			&& activa->workspace == server->workspaces.current) {
		view_minimize(activa, true);
		wlr_log(WLR_INFO, "nel-areas: app %s: delante → minimizada", ids[0]);
		return;
	}
	struct view *view;
	for_each_view(view, &server->views, LAB_VIEW_CRITERIA_NONE) {
		if (es_de_app(view, ids, n)) {
			bool estaba_min = view->minimized;
			desktop_focus_view(view, /* raise */ true);
			wlr_log(WLR_INFO, "nel-areas: app %s: traída al frente%s", ids[0],
				estaba_min ? " (estaba minimizada)" : "");
			nel_areas_cambio(server);
			return;
		}
	}
	wlr_log(WLR_INFO, "nel-areas: app %s: no hay ventanas", ids[0]);
}

/*
 * «teclado DISTRIBUCIÓN [VARIANTE]» (Nel Ajustes › Teclado y ratón): labwc solo lee XKB_DEFAULT_* del archivo
 * environment al arrancar; esto cambia la distribución de la sesión en marcha (los teclados se reconfiguran con
 * las variables nuevas). Lo que se guarda para la próxima vez lo escribe Nel Ajustes en environment.
 */
static void
orden_teclado(struct server *server, const char *s)
{
	char dist[64] = "", variante[64] = "";
	if (sscanf(s, "%63s %63s", dist, variante) < 1) {
		return;
	}
	for (const char *p = dist; *p; p++) {
		if (!strchr("abcdefghijklmnopqrstuvwxyz0123456789_,", *p)) {
			wlr_log(WLR_INFO, "nel-areas: distribución no válida «%s»", dist);
			return;
		}
	}
	for (const char *p = variante; *p; p++) {
		if (!strchr("abcdefghijklmnopqrstuvwxyz0123456789_,-", *p)) {
			wlr_log(WLR_INFO, "nel-areas: variante no válida «%s»", variante);
			return;
		}
	}
	setenv("XKB_DEFAULT_LAYOUT", dist, 1);
	if (*variante) {
		setenv("XKB_DEFAULT_VARIANT", variante, 1);
	} else {
		unsetenv("XKB_DEFAULT_VARIANT");
	}
	seat_reconfigure(server);
	/* the keyboard the clients see is the group's: it gets the new keymap too */
	if (server->seat.keyboard_group) {
		keyboard_configure(&server->seat, &server->seat.keyboard_group->keyboard, false);
	}
	wlr_log(WLR_INFO, "nel-areas: teclado «%s» «%s»", dist, variante);
}

static void
orden(struct server *server, const char *s)
{
	int n;
	if (!strncmp(s, "reparar", 7)) {
		/* modo seguro (nel estilo --reparar): nada de Nel WM tapando el escritorio */
		nel_vista_cancelar();
		nel_fundido_cancelar();
		nel_anim_terminar_todas();
		nel_modos_reparar();
		nel_reparto_reparar();
		wlr_log(WLR_INFO, "nel-areas: reparar (vista, fundido y animaciones cancelados)");
		return;
	}
	if (nel_bloqueada(server)) {
		wlr_log(WLR_INFO, "nel-areas: pantalla bloqueada: se ignora «%s»", s);
		return;
	}
	if (!strncmp(s, "teclado ", 8)) {
		orden_teclado(server, s + 8);
		return;
	}
	if (!strncmp(s, "escala ", 7)) {
		nel_escala_orden(s + 7);
		return;
	}
	if (!strncmp(s, "tema-ventana ", 13)) {
		nel_oscura_orden(server, s + 13);
		return;
	}
	if (!strncmp(s, "toque ", 6)) {
		nel_tactil_prueba(server, s + 6);	/* solo pruebas (NEL_WM_PRUEBAS_TACTIL=1) */
		return;
	}
	if (!strncmp(s, "capsula ", 8)) {
		nel_capsulas_orden(server, s + 8);
		return;
	}
	if (!strncmp(s, "dividir", 7) && (s[7] == '\0' || s[7] == ' ')) {
		nel_reparto_orden(server, s[7] ? s + 8 : "");
		return;
	}
	if (!strncmp(s, "app ", 4)) {
		orden_app(server, s + 4);
		return;
	}
	if (sscanf(s, "fundido %d", &n) == 1) {
		nel_fundido(server, n);
		return;
	}
	if (!strncmp(s, "modo ", 5)) {
		for (int k = 0; MODOS[k]; k++) {
			if (!strcmp(s + 5, MODOS[k])) {
				if (strcmp(modo_actual, MODOS[k])) {
					modo_actual = MODOS[k];
					wlr_log(WLR_INFO, "nel-areas: modo de ventanas «%s»", modo_actual);
				}
				nel_areas_cambio(server);
				return;
			}
		}
		wlr_log(WLR_INFO, "nel-areas: modo desconocido «%s»", s + 5);
		return;
	}
	if (!strncmp(s, "todas", 5)) {
		nel_vista_todas(server);
		return;
	}
	if (!strncmp(s, "ventanas", 8)) {
		nel_vista_ventanas(server);
		return;
	}
	if (!strncmp(s, "vista", 5)) {
		nel_vista_abrir(server);
		return;
	}
	if (sscanf(s, "area %d", &n) == 1) {
		nel_vista_cancelar();
		int i = 0;
		struct workspace *ws;
		wl_list_for_each(ws, &server->workspaces.all, link) {
			if (++i == n) {
				workspaces_switch_to(ws, /* update_focus */ true);
				nel_areas_cambio(server);
				return;
			}
		}
		wlr_log(WLR_INFO, "nel-areas: no existe el área %d", n);
	} else if (!strncmp(s, "publicar", 8)) {
		nel_areas_cambio(server);
	}
}

static int
leer_fifo(int fd, uint32_t mask, void *data)
{
	struct server *server = data;
	(void)mask;
	char buf[128];
	ssize_t r;
	while ((r = read(fd, buf, sizeof(buf))) > 0) {
		for (ssize_t i = 0; i < r; i++) {
			if (buf[i] == '\n' || linea_len >= sizeof(linea) - 1) {
				linea[linea_len] = '\0';
				if (linea_len) {
					orden(server, linea);
				}
				linea_len = 0;
			} else {
				linea[linea_len++] = buf[i];
			}
		}
	}
	return 0;
}

void
nel_areas_init(struct server *server)
{
	const char *run = getenv("XDG_RUNTIME_DIR");
	const char *wd = getenv("WAYLAND_DISPLAY");
	if (!run || !wd) {
		return;
	}
	char dir[400];
	snprintf(dir, sizeof(dir), "%s/nel", run);
	mkdir(dir, 0700);
	snprintf(ruta_estado, sizeof(ruta_estado), "%s/areas-%s.json", dir, wd);
	snprintf(ruta_fifo, sizeof(ruta_fifo), "%s/nel-wm-%s.fifo", dir, wd);
	unlink(ruta_fifo);
	if (mkfifo(ruta_fifo, 0600) < 0) {
		wlr_log_errno(WLR_ERROR, "nel-areas: no se pudo crear %s", ruta_fifo);
	} else {
		/* O_RDWR: siempre hay un escritor abierto, así read() nunca da EOF en bucle */
		fifo_fd = open(ruta_fifo, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (fifo_fd >= 0) {
			fifo_src = wl_event_loop_add_fd(server->wl_event_loop, fifo_fd,
				WL_EVENT_READABLE, leer_fifo, server);
		}
	}
	nel_areas_cambio(server);
	wlr_log(WLR_INFO, "nel-areas: estado en %s, órdenes en %s", ruta_estado, ruta_fifo);
}

void
nel_areas_fin(void)
{
	nel_capsulas_fin();
	if (fifo_src) {
		wl_event_source_remove(fifo_src);
		fifo_src = NULL;
	}
	if (fifo_fd >= 0) {
		close(fifo_fd);
		fifo_fd = -1;
	}
	if (ruta_fifo[0]) {
		unlink(ruta_fifo);
	}
	if (ruta_estado[0]) {
		unlink(ruta_estado);
	}
}
