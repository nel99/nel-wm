// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: fundido al cambiar el estilo del escritorio.
 *
 * Al cambiar de estilo (Ajustes › Apariencia), nel-desktop reinicia las barras, los widgets y la
 * isla. Para que no se vea el parpadeo, antes envía «fundido N» por el canal de Nel WM: se hace
 * una copia de las capas de paneles tal como están (reutilizando sus buffers, sin copiar píxeles),
 * se pone encima de todo, se espera N ms a que el estilo nuevo esté dibujado debajo y se
 * desvanece con la misma curva que el resto de animaciones (nel_interpolar, 250 ms).
 * Con las animaciones desactivadas no hace nada.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <time.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>
#include "config/rcxml.h"
#include "labwc.h"
#include "nel-bloqueo.h"
#include "nel-anim.h"
#include "nel-fundido.h"

#define FUNDIDO_MS 250
#define ESPERA_MAX_MS 3000

struct copia_capa {
	struct nel_copia *copia;
	struct wlr_box base;
};

static struct {
	struct server *server;
	struct wlr_scene_tree *raiz;
	struct wl_array copias;		/* struct copia_capa */
	struct wl_event_source *timer;
	int64_t t0;
	bool fundiendo;
} F;

static int64_t
ahora_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
terminar(void)
{
	struct copia_capa *c;
	wl_array_for_each(c, &F.copias) {
		nel_copia_destruir(c->copia);
	}
	wl_array_release(&F.copias);
	wl_array_init(&F.copias);
	if (F.raiz) {
		wlr_scene_node_destroy(&F.raiz->node);
		F.raiz = NULL;
	}
	F.fundiendo = false;
}

static int
tick(void *data)
{
	(void)data;
	if (!F.raiz) {
		return 0;
	}
	if (!F.fundiendo) {
		/* fin de la espera: empezar a desvanecer */
		F.fundiendo = true;
		F.t0 = ahora_ms();
	}
	int dur = nel_anim_duracion(FUNDIDO_MS);	/* <animations> off/reduced */
	float lineal = dur > 0 ? (float)(ahora_ms() - F.t0) / (float)dur : 1.0f;
	float p = nel_interpolar(lineal);
	struct copia_capa *c;
	wl_array_for_each(c, &F.copias) {
		nel_copia_colocar(c->copia, c->base, 1.0f - p);
	}
	if (lineal >= 1.0f) {
		terminar();
		return 0;
	}
	wl_event_source_timer_update(F.timer, 8);
	return 0;
}

void
nel_fundido(struct server *server, int espera_ms)
{
	terminar();
	if (rc.nel_anim <= 0) {
		return;
	}
	if (espera_ms < 0) {
		espera_ms = 0;
	} else if (espera_ms > ESPERA_MAX_MS) {
		espera_ms = ESPERA_MAX_MS;
	}
	F.raiz = wlr_scene_tree_create(&server->scene->tree);
	wlr_scene_node_raise_to_top(&F.raiz->node);
	nel_bloqueo_encima(server);
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (!output->wlr_output || !output->wlr_output->enabled) {
			continue;
		}
		struct wlr_box caja;
		wlr_output_layout_get_box(server->output_layout, output->wlr_output, &caja);
		/* capas de paneles; el fondo (wallpaper) no cambia con el estilo */
		for (int i = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM; i <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; i++) {
			struct wlr_scene_tree *arbol = output->layer_tree[i];
			if (!arbol || !arbol->node.enabled) {
				continue;
			}
			struct nel_copia *nc = nel_copia_crear(F.raiz, &arbol->node, caja);
			if (nel_copia_vacia(nc)) {
				nel_copia_destruir(nc);
				continue;
			}
			struct copia_capa *c = wl_array_add(&F.copias, sizeof(*c));
			if (!c) {
				nel_copia_destruir(nc);
				continue;
			}
			*c = (struct copia_capa){ .copia = nc, .base = caja };
			nel_copia_colocar(nc, caja, 1.0f);
		}
	}
	F.fundiendo = false;
	wl_event_source_timer_update(F.timer, espera_ms > 0 ? espera_ms : 1);
	wlr_log(WLR_INFO, "nel-fundido: %zu capas congeladas, fundido en %d ms",
		F.copias.size / sizeof(struct copia_capa), espera_ms);
}

void
nel_fundido_cancelar(void)
{
	terminar();
}

void
nel_fundido_init(struct server *server)
{
	F.server = server;
	wl_array_init(&F.copias);
	F.timer = wl_event_loop_add_timer(server->wl_event_loop, tick, NULL);
}
