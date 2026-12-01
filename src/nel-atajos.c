// SPDX-License-Identifier: GPL-2.0-only
/* Nel WM: keyboard-shortcuts-inhibit-unstable-v1 (wlroots 0.18 lo implementa; aquí solo se activa y se
 * consulta al buscar el atajo de una tecla). */
#include <stdlib.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>
#include "labwc.h"
#include "nel-atajos.h"

static struct wlr_keyboard_shortcuts_inhibit_manager_v1 *gestor;
static struct wl_listener nuevo;

static void
inhibidor_nuevo(struct wl_listener *listener, void *data)
{
	struct wlr_keyboard_shortcuts_inhibitor_v1 *inh = data;
	/* se activa ya: solo cuenta mientras su superficie tenga el foco (se mira en nel_atajos_inhibido) */
	wlr_keyboard_shortcuts_inhibitor_v1_activate(inh);
	wlr_log(WLR_DEBUG, "nel-atajos: una superficie pide todas las teclas");
}

void
nel_atajos_init(struct server *server)
{
	gestor = wlr_keyboard_shortcuts_inhibit_v1_create(server->wl_display);
	if (!gestor) {
		return;
	}
	nuevo.notify = inhibidor_nuevo;
	wl_signal_add(&gestor->events.new_inhibitor, &nuevo);
}

bool
nel_atajos_inhibido(struct server *server, uint32_t modifiers, xkb_keysym_t sym)
{
	if (!gestor || wl_list_empty(&gestor->inhibitors)) {
		return false;
	}
	if ((modifiers & WLR_MODIFIER_LOGO) && xkb_keysym_to_lower(sym) == XKB_KEY_Escape) {
		return false;	/* modo seguro: siempre */
	}
	struct wlr_surface *foco = server->seat.seat->keyboard_state.focused_surface;
	if (!foco) {
		return false;
	}
	struct wlr_keyboard_shortcuts_inhibitor_v1 *inh;
	wl_list_for_each(inh, &gestor->inhibitors, link) {
		if (inh->active && inh->surface == foco
				&& inh->seat == server->seat.seat) {
			return true;
		}
	}
	return false;
}
