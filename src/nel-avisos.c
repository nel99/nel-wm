// SPDX-License-Identifier: GPL-2.0-only
/* Nel WM: ventanas de autenticación del sistema por encima de todo (ver nel-avisos.h) */
#include "nel-avisos.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include "labwc.h"
#include "nel-bloqueo.h"
#include "view.h"

/* app_id de las ventanas que piden una contraseña del sistema (sin distinguir mayúsculas) */
static const char *const AVISOS[] = {
	"gcr-prompter",					/* gnome-keyring: depósito de claves; pinentry-gnome3 */
	"org.gnome.keyring.SystemPrompter",
	"org.gnome.keyring.PrivatePrompter",
	"lxpolkit",					/* el agente de polkit de Nel OS (pkexec) */
	"polkit-gnome-authentication-agent-1",
	"polkit-mate-authentication-agent-1",
	"org.kde.polkit-kde-authentication-agent-1",
	"lxqt-policykit-agent",
	"org.kde.ksecretd",
	"org.kde.kwalletd6",
	"org.kde.kwalletd5",
	NULL,
};

static struct server *g_server;

void
nel_avisos_init(struct server *server)
{
	g_server = server;
	server->nel_avisos_tree = wlr_scene_tree_create(&server->scene->tree);
}

bool
nel_aviso_es(struct view *view)
{
	if (!view) {
		return false;
	}
	const char *id = view_get_string_prop(view, "app_id");
	if (!id || !*id) {
		return false;
	}
	for (int i = 0; AVISOS[i]; i++) {
		if (!strcasecmp(id, AVISOS[i])) {
			return true;
		}
	}
	return !strncasecmp(id, "pinentry", 8);		/* pinentry-gtk-2, pinentry-qt… (GnuPG) */
}

bool
nel_aviso_en_arbol(struct view *view)
{
	return view && view->scene_tree && view->server->nel_avisos_tree
		&& view->scene_tree->node.parent == view->server->nel_avisos_tree;
}

void
nel_aviso_al_mapear(struct view *view)
{
	if (!nel_aviso_es(view) || !view->server->nel_avisos_tree) {
		return;
	}
	struct server *server = view->server;
	if (!nel_aviso_en_arbol(view)) {
		wlr_scene_node_reparent(&view->scene_tree->node, server->nel_avisos_tree);
	}
	/* encima de todo lo creado después (vista de áreas, pastilla, fundido…), pero nunca del bloqueo */
	wlr_scene_node_raise_to_top(&server->nel_avisos_tree->node);
	nel_bloqueo_encima(server);
	wlr_log(WLR_INFO, "nel-avisos: «%s» (%s) encima de las capas y con el teclado",
		view_get_string_prop(view, "title"), view_get_string_prop(view, "app_id"));
}

void
nel_aviso_enfocar(struct view *view)
{
	struct server *server = view->server;
	if (nel_bloqueada(server) || !view->surface) {
		return;
	}
	seat_focus_aviso(&server->seat, view->surface);
}

void
nel_aviso_al_desmapear(struct view *view)
{
	if (!nel_aviso_en_arbol(view)) {
		return;
	}
	struct seat *seat = &view->server->seat;
	struct wlr_layer_surface_v1 *capa = seat->focused_layer;
	if (capa && capa->surface && capa->surface->mapped
			&& capa->current.keyboard_interactive
				== ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
			&& !nel_bloqueada(view->server)) {
		seat_set_focus_layer(seat, capa);
	}
}
