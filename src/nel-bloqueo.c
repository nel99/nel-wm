// SPDX-License-Identifier: GPL-2.0-only
/* Nel WM: nada propio de Nel por encima de la pantalla bloqueada (ver nel-bloqueo.h) */
#include "nel-bloqueo.h"
#include <wlr/util/log.h>
#include "labwc.h"
#include "nel-anim.h"
#include "nel-escala.h"
#include "nel-fundido.h"
#include "nel-vista.h"
#include "session-lock.h"

bool
nel_bloqueada(struct server *server)
{
	return server && server->session_lock_manager && server->session_lock_manager->locked;
}

void
nel_bloqueo_encima(struct server *server)
{
	if (!server) {
		return;
	}
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output->session_lock_tree) {
			wlr_scene_node_raise_to_top(&output->session_lock_tree->node);
		}
	}
}

void
nel_bloqueo_al_bloquear(struct server *server)
{
	nel_vista_cancelar();
	nel_fundido_cancelar();
	nel_anim_terminar_todas();
	nel_escala_cancelar();
	nel_bloqueo_encima(server);
	wlr_log(WLR_INFO, "nel-bloqueo: pantalla bloqueada (vista, fundido, animaciones y pastilla cancelados)");
}
