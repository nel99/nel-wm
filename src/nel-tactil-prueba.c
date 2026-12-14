// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: dedo de PRUEBAS. wlroots no tiene un protocolo de pantalla táctil virtual: con NEL_WM_PRUEBAS_TACTIL=1, la
 * orden FIFO «toque abajo|mover|arriba X Y» (píxeles del layout) crea una pantalla táctil falsa y le hace emitir los
 * eventos de wlroots de verdad, así que pasan por el mismo touch.c de labwc que un dedo real. Sin la variable, nada.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/interfaces/wlr_touch.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>
#include "labwc.h"
#include "nel-tactil-prueba.h"

static const struct wlr_touch_impl impl = { .name = "nel-dedo-de-prueba" };
static struct wlr_touch dedo;
static bool creado;

static uint32_t
ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

void
nel_tactil_prueba(struct server *server, const char *args)
{
	const char *v = getenv("NEL_WM_PRUEBAS_TACTIL");
	if (!v || strcmp(v, "1")) {
		return;
	}
	char que[16];
	double x = 0, y = 0;
	if (sscanf(args, "%15s %lf %lf", que, &x, &y) < 1) {
		return;
	}
	if (!creado) {
		wlr_touch_init(&dedo, &impl, impl.name);
		wl_signal_emit_mutable(&server->backend->events.new_input, &dedo.base);
		creado = true;
	}
	struct wlr_box b;
	wlr_output_layout_get_box(server->output_layout, NULL, &b);
	double fx = b.width ? (x - b.x) / b.width : 0, fy = b.height ? (y - b.y) / b.height : 0;
	if (!strcmp(que, "abajo")) {
		struct wlr_touch_down_event e = { &dedo, ms(), 0, fx, fy };
		wl_signal_emit_mutable(&dedo.events.down, &e);
	} else if (!strcmp(que, "mover")) {
		struct wlr_touch_motion_event e = { &dedo, ms(), 0, fx, fy };
		wl_signal_emit_mutable(&dedo.events.motion, &e);
	} else if (!strcmp(que, "arriba")) {
		struct wlr_touch_up_event e = { &dedo, ms(), 0 };
		wl_signal_emit_mutable(&dedo.events.up, &e);
	} else {
		return;
	}
	wl_signal_emit_mutable(&dedo.events.frame, NULL);
	wlr_log(WLR_INFO, "nel-tactil-prueba: %s %.0f,%.0f", que, x, y);
}
