// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: qué parte del fondo animado se ve.
 *
 * $XDG_RUNTIME_DIR/nel/fondo-$WAYLAND_DISPLAY.json
 *   {"ancho": 1920, "alto": 1080, "visible": [[x, y, w, h], …]}   (coordenadas de la superficie del fondo)
 *
 * «nel ambiente» lo lee para no dibujar el planeta mientras las ventanas lo tapan. Se resta lo opaco que hay
 * por encima. No vale node->visible: cada fotograma del planeta ensucia la caché del blur (barras) y SceneFX da
 * entonces por visible todo lo de debajo. Se calcula como mucho 4 veces por segundo y solo si hay fotogramas; se
 * escribe solo si cambia, en un archivo aparte (el de las áreas lo vigilan la isla y otros).
 */
#define _POSIX_C_SOURCE 200809L
#include <pixman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "labwc.h"
#include "layers.h"
#include "nel-fondo.h"
#include "node.h"

#define ESPERA_MS 250
#define MAX_RECTS 64

static struct {
	char ruta[512];
	struct wl_event_source *reloj;
	struct server *server;
	bool armado, escrito;
	pixman_region32_t publicada;
	int ancho_pub, alto_pub;
} F;

static void
escribir(pixman_region32_t *visible, int ancho, int alto)
{
	if (F.escrito && ancho == F.ancho_pub && alto == F.alto_pub
			&& pixman_region32_equal(visible, &F.publicada)) {
		return;
	}
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp", F.ruta);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	int n = 0;
	pixman_box32_t *r = pixman_region32_rectangles(visible, &n);
	if (n > MAX_RECTS) {
		/* demasiados trozos: la caja que los contiene (de más, nunca de menos) */
		r = pixman_region32_extents(visible);
		n = 1;
	}
	fprintf(f, "{\"ancho\": %d, \"alto\": %d, \"visible\": [", ancho, alto);
	for (int i = 0; i < n; i++) {
		fprintf(f, "%s[%d, %d, %d, %d]", i ? ", " : "", r[i].x1, r[i].y1,
			r[i].x2 - r[i].x1, r[i].y2 - r[i].y1);
	}
	fputs("]}\n", f);
	if (fclose(f) != 0 || rename(tmp, F.ruta) != 0) {
		return;
	}
	pixman_region32_copy(&F.publicada, visible);
	F.ancho_pub = ancho;
	F.alto_pub = alto;
	F.escrito = true;
}

/* resta de v lo que tapa node y lo que cuelga de él (x, y: posición de su padre) */
static void
restar_opaco(struct wlr_scene_node *node, int x, int y, struct wlr_scene_node *saltar, pixman_region32_t *v)
{
	if (!node->enabled || node == saltar) {
		return;
	}
	x += node->x;
	y += node->y;
	pixman_region32_t o;
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_node *hijo;
		wl_list_for_each(hijo, &wlr_scene_tree_from_node(node)->children, link) {
			restar_opaco(hijo, x, y, saltar, v);
		}
		return;
	} else if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		if (r->color[3] != 1 || r->corner_radius > 0 || r->width <= 0 || r->height <= 0
				|| !wlr_box_empty(&r->clipped_region.area)) {
			return;		/* ante la duda, no tapa */
		}
		pixman_region32_init_rect(&o, 0, 0, r->width, r->height);
	} else if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(node);
		if (!b->buffer || b->opacity != 1) {
			return;
		}
		int w = b->dst_width, h = b->dst_height;
		if (!w || !h) {
			bool girado = b->transform & WL_OUTPUT_TRANSFORM_90;
			w = girado ? b->buffer->height : b->buffer->width;
			h = girado ? b->buffer->width : b->buffer->height;
		}
		pixman_region32_init_rect(&o, 0, 0, w, h);
		if (!b->buffer_is_opaque) {
			pixman_region32_intersect(&o, &o, &b->opaque_region);
		}
		int r = b->corner_radius;
		if (r > 0) {
			/* las cuatro, aunque alguna sea recta: de más, nunca de menos */
			const int ex[] = {0, w - r, 0, w - r}, ey[] = {0, 0, h - r, h - r};
			for (int i = 0; i < 4; i++) {
				pixman_region32_t e;
				pixman_region32_init_rect(&e, ex[i], ey[i], r, r);
				pixman_region32_subtract(&o, &o, &e);
				pixman_region32_fini(&e);
			}
		}
	} else {
		return;
	}
	pixman_region32_translate(&o, x, y);
	pixman_region32_subtract(v, v, &o);
	pixman_region32_fini(&o);
}

static struct wlr_scene_node *
nodo_fondo(struct output *output, struct wlr_surface **surface)
{
	struct wlr_scene_node *nodo;
	wl_list_for_each(nodo, &output->layer_tree[0]->children, link) {
		struct node_descriptor *d = nodo->data;
		if (!d || d->type != LAB_NODE_DESC_LAYER_SURFACE) {
			continue;
		}
		struct wlr_layer_surface_v1 *ls =
			node_layer_surface_from_node(nodo)->scene_layer_surface->layer_surface;
		if (ls->namespace && !strcmp(ls->namespace, "nel-ambiente") && ls->surface->mapped) {
			*surface = ls->surface;
			return nodo;
		}
	}
	return NULL;
}

static int
calcular(void *data)
{
	(void)data;
	F.armado = false;
	struct output *output;
	wl_list_for_each(output, &F.server->outputs, link) {
		struct wlr_surface *s;
		struct wlr_scene_node *nodo = output->layer_tree[0] ? nodo_fondo(output, &s) : NULL;
		int x, y;
		if (!nodo || !wlr_scene_node_coords(nodo, &x, &y)) {
			continue;
		}
		pixman_region32_t v;
		pixman_region32_init_rect(&v, x, y, s->current.width, s->current.height);
		/* la capa de fondo es la más baja: todo lo demás está encima */
		restar_opaco(&F.server->scene->tree.node, 0, 0, &output->layer_tree[0]->node, &v);
		pixman_region32_translate(&v, -x, -y);
		escribir(&v, s->current.width, s->current.height);
		pixman_region32_fini(&v);
		break;		/* el fondo animado está en una sola pantalla */
	}
	return 0;
}

void
nel_fondo_frame(void)
{
	if (F.reloj && !F.armado) {
		F.armado = true;
		wl_event_source_timer_update(F.reloj, ESPERA_MS);
	}
}

void
nel_fondo_init(struct server *server)
{
	const char *run = getenv("XDG_RUNTIME_DIR");
	const char *wd = getenv("WAYLAND_DISPLAY");
	if (!run || !wd) {
		return;
	}
	snprintf(F.ruta, sizeof(F.ruta), "%s/nel", run);
	mkdir(F.ruta, 0700);
	snprintf(F.ruta, sizeof(F.ruta), "%s/nel/fondo-%s.json", run, wd);
	unlink(F.ruta);
	F.server = server;
	pixman_region32_init(&F.publicada);
	F.reloj = wl_event_loop_add_timer(server->wl_event_loop, calcular, NULL);
}

void
nel_fondo_fin(void)
{
	if (!F.reloj) {
		return;
	}
	wl_event_source_remove(F.reloj);
	F.reloj = NULL;
	pixman_region32_fini(&F.publicada);
	unlink(F.ruta);
}
