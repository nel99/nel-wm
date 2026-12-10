// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: title bar light or dark per window.
 *
 * The theme follows the system (rc.xml <theme><name>), but an app may have its own light/dark mode (Nel Terminal's
 * theme button): it asks by the FIFO «tema-ventana PID claro|oscuro|sistema» and the windows of that process are
 * decorated with the light (Nel) or dark (Nel-dark) variant of the theme. The process is remembered, so its new
 * windows get it too. Both variants are loaded at start and on every reconfigure.
 */
#include "nel-oscura.h"
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/util/log.h>
#include "common/dir.h"
#include "config/rcxml.h"
#include "labwc.h"
#include "theme.h"
#include "view.h"

enum { SISTEMA = 0, CLARO = 1, OSCURO = 2 };
#define MAX_PIDS 32

static struct {
	struct theme *variante[3];	/* [CLARO], [OSCURO]: NULL = that one is the system theme (or missing) */
	struct server *server;
	struct { pid_t pid; int modo; } pids[MAX_PIDS];
	int n;
} N;

static bool
existe_tema(const char *nombre)
{
	struct wl_list paths;
	paths_theme_create(&paths, nombre, "themerc");
	bool ok = false;
	struct path *p;
	wl_list_for_each(p, &paths, link) {
		if (access(p->string, R_OK) == 0) {
			ok = true;
			break;
		}
	}
	paths_destroy(&paths);
	return ok;
}

void
nel_oscura_terminar(void)
{
	for (int i = CLARO; i <= OSCURO; i++) {
		if (N.variante[i]) {
			theme_finish(N.variante[i]);
			free(N.variante[i]);
			N.variante[i] = NULL;
		}
	}
}

void
nel_oscura_cargar(struct server *server)
{
	N.server = server;
	nel_oscura_terminar();
	const char *nombre = rc.theme_name;
	if (!nombre || !*nombre) {
		return;
	}
	size_t n = strlen(nombre);
	bool es_oscuro = n > 5 && !strcmp(nombre + n - 5, "-dark");
	char otro[256];
	if (es_oscuro) {
		snprintf(otro, sizeof(otro), "%.*s", (int)(n - 5), nombre);
	} else {
		snprintf(otro, sizeof(otro), "%s-dark", nombre);
	}
	if (!existe_tema(otro)) {
		wlr_log(WLR_DEBUG, "nel-oscura: no hay tema %s", otro);
		return;
	}
	struct theme *t = calloc(1, sizeof(*t));
	if (!t) {
		return;
	}
	theme_init(t, server, otro);
	N.variante[es_oscuro ? CLARO : OSCURO] = t;
	wlr_log(WLR_DEBUG, "nel-oscura: variante %s cargada", otro);
}

struct theme *
nel_tema_de(struct view *view)
{
	if (view && view->nel_tema > SISTEMA && view->nel_tema <= OSCURO && N.variante[view->nel_tema]) {
		return N.variante[view->nel_tema];
	}
	return view->server->theme;
}

static int
modo_de_pid(pid_t pid)
{
	for (int i = 0; i < N.n; i++) {
		if (N.pids[i].pid == pid) {
			return N.pids[i].modo;
		}
	}
	return SISTEMA;
}

static void
recordar_pid(pid_t pid, int modo)
{
	/* forget processes that are gone */
	int j = 0;
	for (int i = 0; i < N.n; i++) {
		if (N.pids[i].pid != pid && kill(N.pids[i].pid, 0) == 0) {
			N.pids[j++] = N.pids[i];
		}
	}
	N.n = j;
	if (modo != SISTEMA && N.n < MAX_PIDS) {
		N.pids[N.n].pid = pid;
		N.pids[N.n].modo = modo;
		N.n++;
	}
}

static pid_t
pid_de(struct view *view)
{
	return view->impl && view->impl->get_pid ? view->impl->get_pid(view) : -1;
}

static void
poner(struct view *view, int modo)
{
	if (view->nel_tema == modo) {
		return;
	}
	view->nel_tema = modo;
	view_reload_ssd(view);
}

void
nel_oscura_orden(struct server *server, const char *args)
{
	int pid = 0;
	char modo_s[16] = "";
	if (sscanf(args, "%d %15s", &pid, modo_s) != 2 || pid <= 1) {
		wlr_log(WLR_ERROR, "nel-oscura: orden mal formada «%s»", args);
		return;
	}
	int modo = !strcmp(modo_s, "oscuro") ? OSCURO : !strcmp(modo_s, "claro") ? CLARO : SISTEMA;
	recordar_pid(pid, modo);
	struct view *view;
	wl_list_for_each(view, &server->views, link) {
		if (pid_de(view) == pid) {
			poner(view, modo);
		}
	}
	wlr_log(WLR_DEBUG, "nel-oscura: pid %d → %s", pid, modo_s);
}

void
nel_oscura_mapeada(struct view *view)
{
	if (N.n == 0) {
		return;
	}
	int modo = modo_de_pid(pid_de(view));
	if (modo != SISTEMA) {
		poner(view, modo);
	}
}
