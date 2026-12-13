// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: vista de áreas de trabajo.
 *
 * Cuadrícula 2×2 sobre el fondo desenfocado y oscurecido, con las ventanas de cada área en
 * miniatura y en su posición real (copias que reutilizan los buffers: foto del momento de
 * abrir la vista, sin copiar píxeles).
 *   - Pulsar un recuadro: ir a esa área (el recuadro se acerca hasta llenar la pantalla).
 *   - Pulsar una ventana: ir a su área y ponerla delante.
 *   - Arrastrar una ventana a otro recuadro: moverla a esa área (como «Mover a área de trabajo»).
 *   - Escape o clic fuera de los recuadros: volver al área actual.
 * Se abre con la orden «vista» del canal de áreas (botón «Ver todas» del panel de la isla)
 * o llevando el puntero a la esquina superior izquierda (150 ms); con la vista abierta, apartarse y volver a la
 * esquina enseña las ventanas de TODAS las áreas (orden «todas» de la FIFO).
 *
 * Modo «ventanas» (orden «ventanas», Super+Tab o «Ver ventanas» en la isla): las ventanas del
 * área actual (también las minimizadas) se encogen y se reparten en una cuadrícula con su título;
 * pulsar una la pone delante (y la restaura si estaba minimizada); Escape o clic en vacío: volver.
 * Las animaciones usan la misma función nel_interpolar() (200 ms, ease-out).
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <linux/input-event-codes.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>
#include "common/mem.h"
#include "common/scaled-font-buffer.h"
#include "config/rcxml.h"
#include "input/cursor.h"
#include "labwc.h"
#include "nel-bloqueo.h"
#include "nel-anim.h"
#include "nel-areas.h"
#include "nel-effects.h"
#include "nel-modos.h"
#include "nel-vista.h"
#include "view.h"
#include "workspaces.h"
#include "common/scaled-icon-buffer.h"

#define MAX_AREAS 9
#define DURACION_MS 260	/* 13-12: 200 → 260 */

struct mini {
	struct view *view;
	struct nel_copia *copia;
	int area;
	struct wlr_box real;	/* caja visible a tamaño real */
	struct wlr_box ahora;	/* caja dibujada ahora */
	/* modo ventanas */
	struct wlr_box destino;	/* hueco en la cuadrícula */
	bool minimizada;
	bool otra;		/* «todas»: ventana de otra área (aparece con un fundido, no desde su sitio) */
	struct wlr_scene_rect *marco;
	struct wlr_scene_shadow *sombra;	/* sombra suave propia (la de la ventana no se copia) */
	struct scaled_font_buffer *titulo;
	struct scaled_icon_buffer *icono;
};

enum modo { MODO_AREAS, MODO_VENTANAS };

struct baldosa {
	struct workspace *ws;
	struct wlr_box caja;
	struct wlr_scene_rect *marco, *fondo;
	struct wlr_scene_rect *atenuar;	/* velo oscuro encima de las áreas no elegidas */
	struct scaled_font_buffer *nombre;
};

enum fase { CERRADA, ABRIENDO, ABIERTA, CERRANDO };

static struct {
	struct server *server;
	enum fase fase;
	enum modo modo;
	int encima;		/* modo ventanas: mini bajo el puntero o -1 */
	struct wlr_box pantalla;
	struct wlr_scene_tree *raiz;
	struct wlr_scene_rect *velo;
	float velo_alfa;
	struct baldosa b[MAX_AREAS];
	int n;
	int actual;		/* área actual al abrir */
	int sel;		/* área elegida (puntero o teclado): resaltada; el resto, atenuadas */
	int destino;		/* área a la que se vuelve al cerrar */
	struct view *enfocar;	/* ventana a poner delante al cerrar */
	struct wl_array minis;	/* struct mini */
	struct wl_event_source *timer;
	int64_t t0;
	int lento;
	int fotogramas;
	/* arrastre */
	int pulsada;		/* índice de mini pulsada o -1 */
	bool arrastrando;
	double px0, py0;
	struct wlr_box caja0;
	/* esquina activa */
	struct wl_event_source *esquina_timer;
	bool en_esquina;
	bool salio_esquina;	/* vista de áreas abierta: el puntero se apartó de la esquina (2.º acercamiento) */
	bool todas;		/* modo ventanas con las de TODAS las áreas */
	bool velo_lleno;	/* viene de la vista de áreas: el velo ya está puesto */
} V = { .pulsada = -1, .encima = -1 };

static float BLANCO[4] = { 1, 1, 1, 1 };
static float TRANSPARENTE[4] = { 0, 0, 0, 0 };

static int64_t
ahora_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool
nel_vista_activa(void)
{
	return V.fase != CERRADA;
}

static struct wlr_box
en_baldosa(struct wlr_box real, int area)
{
	struct wlr_box t = V.b[area].caja;
	float s = (float)t.width / (float)V.pantalla.width;
	return (struct wlr_box){
		.x = t.x + (int)((real.x - V.pantalla.x) * s),
		.y = t.y + (int)((real.y - V.pantalla.y) * s),
		.width = (int)(real.width * s),
		.height = (int)(real.height * s),
	};
}

static struct wlr_box
mezclar(struct wlr_box a, struct wlr_box b, float p)
{
	return (struct wlr_box){
		.x = a.x + (int)((b.x - a.x) * p),
		.y = a.y + (int)((b.y - a.y) * p),
		.width = a.width + (int)((b.width - a.width) * p),
		.height = a.height + (int)((b.height - a.height) * p),
	};
}

static void
color_alfa(struct wlr_scene_rect *r, float base[4], float alfa)
{
	float c[4];
	for (int i = 0; i < 4; i++) {
		c[i] = base[i] * alfa;	/* premultiplicado */
	}
	wlr_scene_rect_set_color(r, c);
}

static float COL_VELO[4] = { 0, 0, 0, 0.35f };
/* recuadros de las áreas: más claros que el velo (también los atenuados) para que con fondos claros se distingan */
static float COL_FONDO[4] = { 0.22f, 0.22f, 0.22f, 0.22f };
static float COL_FONDO_SEL[4] = { 0.28f, 0.28f, 0.28f, 0.28f };	/* brillo de la elegida (premultiplicado) */
static float COL_ACTUAL[4] = { 0.40f, 0.40f, 0.40f, 0.40f };	/* marco tenue del área actual */
static float COL_ATENUAR[4] = { 0, 0, 0, 0.15f };

/* p: 0 = pantalla normal, 1 = vista abierta (para el área «foco» de la animación) */
static void
dibujar_ventanas(float p)
{
	color_alfa(V.velo, COL_VELO, (V.velo_lleno ? 1.0f : p) * V.velo_alfa / COL_VELO[3]);
	int i = 0;
	struct mini *m;
	wl_array_for_each(m, &V.minis) {
		if (m->minimizada || m->otra) {
			m->ahora = m->destino;
			nel_copia_colocar(m->copia, m->ahora, (m->minimizada ? 0.7f : 1.0f) * p);
		} else {
			m->ahora = mezclar(m->real, m->destino, p);
			nel_copia_colocar(m->copia, m->ahora, 1.0f);
		}
		if (m->titulo && m->titulo->scene_buffer) {
			wlr_scene_buffer_set_opacity(m->titulo->scene_buffer, p);
		}
		if (m->icono && m->icono->scene_buffer) {
			wlr_scene_buffer_set_opacity(m->icono->scene_buffer, p);
		}
		if (m->sombra) {
			float c[4] = { 0, 0, 0, 0.28f * p };	/* sombra suave, también sobre ventanas oscuras */
			wlr_scene_shadow_set_color(m->sombra, c);
		}
		if (m->marco) {
			color_alfa(m->marco, BLANCO, i == V.encima ? p : 0.0f);
		}
		i++;
	}
}

static void
dibujar(float p)
{
	if (V.modo == MODO_VENTANAS) {
		dibujar_ventanas(p);
		return;
	}
	color_alfa(V.velo, COL_VELO, p * V.velo_alfa / COL_VELO[3]);
	for (int i = 0; i < V.n; i++) {
		bool sel = i == V.sel;
		color_alfa(V.b[i].fondo, sel ? COL_FONDO_SEL : COL_FONDO, p);
		/* elegida: marco blanco de 4 px; actual (si no es la elegida): marco tenue; resto: nada */
		if (sel) {
			color_alfa(V.b[i].marco, BLANCO, p);
		} else {
			color_alfa(V.b[i].marco, COL_ACTUAL, i == V.actual ? p : 0.0f);
		}
		if (V.b[i].atenuar) {
			color_alfa(V.b[i].atenuar, COL_ATENUAR, sel ? 0.0f : p);
		}
		if (V.b[i].nombre && V.b[i].nombre->scene_buffer) {
			wlr_scene_buffer_set_opacity(V.b[i].nombre->scene_buffer, sel ? p : 0.55f * p);
		}
	}
	int foco = V.fase == CERRANDO ? V.destino : V.actual;
	struct mini *m;
	wl_array_for_each(m, &V.minis) {
		struct wlr_box enb = en_baldosa(m->real, m->area);
		if (m->area == foco) {
			m->ahora = mezclar(m->real, enb, p);
			nel_copia_colocar(m->copia, m->ahora, 1.0f);
		} else {
			m->ahora = enb;
			nel_copia_colocar(m->copia, m->ahora, p);
		}
	}
}

/* Las ventanas reales se ocultan mientras está la vista (las miniaturas las sustituyen) */
static void
ventanas_reales(bool visibles)
{
	if (!V.server) {
		return;
	}
	wlr_scene_node_set_enabled(&V.server->view_tree->node, visibles);
	wlr_scene_node_set_enabled(&V.server->view_tree_always_on_top->node, visibles);
	wlr_scene_node_set_enabled(&V.server->view_tree_always_on_bottom->node, visibles);
}

static void
destruir_todo(void)
{
	if (V.fase != CERRADA) {
		ventanas_reales(true);
	}
	struct mini *m;
	wl_array_for_each(m, &V.minis) {
		nel_copia_destruir(m->copia);
	}
	wl_array_release(&V.minis);
	wl_array_init(&V.minis);
	if (V.raiz) {
		wlr_scene_node_destroy(&V.raiz->node);
		V.raiz = NULL;
	}
	V.n = 0;
	V.pulsada = -1;
	V.encima = -1;
	V.arrastrando = false;
	V.fase = CERRADA;
	V.todas = false;
	V.velo_lleno = false;
	nel_modos_pausar(false);
}

/* Ventanas de un área en orden de apilamiento (de abajo arriba) */
static void
crear_minis_area(int area)
{
	struct workspace *ws = V.b[area].ws;
	struct wlr_scene_node *nodo;
	wl_list_for_each(nodo, &ws->tree->children, link) {
		struct view *view;
		wl_list_for_each(view, &V.server->views, link) {
			bool con_minimizadas = V.modo == MODO_VENTANAS;
			if (&view->scene_tree->node != nodo
					|| (view->minimized ? !con_minimizadas : !view->mapped)) {
				continue;
			}
			struct wlr_box real = nel_anim_caja_visible(view, view->current);
			struct nel_copia *c = nel_copia_crear_recortada(V.raiz, nodo, real);
			if (nel_copia_vacia(c)) {
				nel_copia_destruir(c);
				break;
			}
			struct mini *m = wl_array_add(&V.minis, sizeof(*m));
			if (!m) {
				nel_copia_destruir(c);
				break;
			}
			*m = (struct mini){ .view = view, .copia = c, .area = area, .real = real,
				.minimizada = view->minimized, .otra = area != V.actual };
			break;
		}
	}
}

static void
crear_minis(void)
{
	for (int i = 0; i < V.n; i++) {
		crear_minis_area(i);
	}
}

static void
maquetar(void)
{
	/* cuadrícula 2×2 (o 2×N/2) con la proporción de la pantalla */
	int W = V.pantalla.width, H = V.pantalla.height;
	int cols = 2, filas = (V.n + 1) / 2;
	int hueco = W / 30, nombre = 34;
	int tw = (W - (cols + 1) * hueco) / cols;
	int th = tw * H / W;
	int alto_total = filas * (th + nombre) + (filas + 1) * hueco;
	if (alto_total > H) {
		float k = (float)(H - (filas + 1) * hueco - filas * nombre) / (float)(filas * th);
		th = (int)(th * k);
		tw = th * W / H;
	}
	int ancho_rejilla = cols * tw + (cols - 1) * hueco;
	int alto_rejilla = filas * (th + nombre) + (filas - 1) * hueco;
	int x0 = V.pantalla.x + (W - ancho_rejilla) / 2;
	int y0 = V.pantalla.y + (H - alto_rejilla) / 2;
	for (int i = 0; i < V.n; i++) {
		int c = i % cols, f = i / cols;
		struct baldosa *b = &V.b[i];
		b->caja = (struct wlr_box){ x0 + c * (tw + hueco), y0 + f * (th + nombre + hueco), tw, th };
		int borde = 4;
		b->marco = wlr_scene_rect_create(V.raiz, tw + 2 * borde, th + 2 * borde, TRANSPARENTE);
		wlr_scene_node_set_position(&b->marco->node, b->caja.x - borde, b->caja.y - borde);
		wlr_scene_rect_set_corner_radius(b->marco, 16 + borde, CORNER_LOCATION_ALL);
		wlr_scene_rect_set_clipped_region(b->marco, (struct clipped_region){
			.corner_radius = 16, .corners = CORNER_LOCATION_ALL,
			.area = { borde, borde, tw, th },
		});
		b->fondo = wlr_scene_rect_create(V.raiz, tw, th, TRANSPARENTE);
		wlr_scene_node_set_position(&b->fondo->node, b->caja.x, b->caja.y);
		wlr_scene_rect_set_corner_radius(b->fondo, 16, CORNER_LOCATION_ALL);
		b->atenuar = wlr_scene_rect_create(V.raiz, tw, th, TRANSPARENTE);
		wlr_scene_node_set_position(&b->atenuar->node, b->caja.x, b->caja.y);
		wlr_scene_rect_set_corner_radius(b->atenuar, 16, CORNER_LOCATION_ALL);
		b->nombre = scaled_font_buffer_create(V.raiz);
		if (b->nombre) {
			const char *txt = b->ws->name ? b->ws->name : "";
			scaled_font_buffer_update(b->nombre, txt, tw, &rc.font_osd, BLANCO, TRANSPARENTE);
			wlr_scene_node_set_position(&b->nombre->scene_buffer->node,
				b->caja.x + (tw - b->nombre->width) / 2, b->caja.y + th + 8);
		}
	}
}

/* el velo de las áreas no elegidas va encima de sus miniaturas */
static void
subir_atenuar(void)
{
	for (int i = 0; i < V.n; i++) {
		if (V.b[i].atenuar) {
			wlr_scene_node_raise_to_top(&V.b[i].atenuar->node);
		}
	}
}

/* Modo ventanas: cuadrícula de columnas ≈ √n; cada ventana a escala (nunca mayor que la real),
 * centrada en su hueco y con el título debajo. La de arriba del todo, la primera. */
static void
maquetar_ventanas(void)
{
	int n = V.minis.size / sizeof(struct mini);
	if (n <= 0) {
		return;
	}
	int arriba = 70, abajo = 110, lados = 60, hueco = 36, titulo = 30;
	struct wlr_box z = { V.pantalla.x + lados, V.pantalla.y + arriba,
		V.pantalla.width - 2 * lados, V.pantalla.height - arriba - abajo };
	int cols = 1;
	while (cols * cols < n) {
		cols++;
	}
	int filas = (n + cols - 1) / cols;
	int cw = (z.width - (cols - 1) * hueco) / cols;
	int ch = (z.height - (filas - 1) * hueco) / filas - titulo;
	struct mini *ms = V.minis.data;
	/* escala: la de cada ventana para caber en su hueco (nunca más grande que la real), pero acotada a 1,6
	 * veces la menor de todas: así se respeta el orden de tamaños (una pequeña no sale mayor que una grande) */
	float s_min = 1.0f;
	for (int k = 0; k < n; k++) {
		struct wlr_box *r = &ms[k].real;
		if (r->width > 0 && r->height > 0) {
			float sw = (float)cw / r->width, sh = (float)ch / r->height;
			float f = sw < sh ? sw : sh;
			s_min = f < s_min ? f : s_min;
		}
	}
	for (int k = 0; k < n; k++) {
		struct mini *m = &ms[n - 1 - k];	/* de arriba abajo en la pila */
		int f = k / cols, c = k % cols;
		int en_fila = (f == filas - 1) ? n - f * cols : cols;
		int x0 = z.x + (z.width - (en_fila * cw + (en_fila - 1) * hueco)) / 2;
		float s = 1.0f;
		if (m->real.width > 0 && m->real.height > 0) {
			float sw = (float)cw / m->real.width, sh = (float)ch / m->real.height;
			s = sw < sh ? sw : sh;
			if (s > 1.6f * s_min) {
				s = 1.6f * s_min;
			}
			if (s > 1.0f) {
				s = 1.0f;
			}
		}
		int w = (int)(m->real.width * s), h = (int)(m->real.height * s);
		int celda_x = x0 + c * (cw + hueco), celda_y = z.y + f * (ch + titulo + hueco);
		m->destino = (struct wlr_box){ celda_x + (cw - w) / 2, celda_y + (ch - h) / 2, w, h };
		/* marco blanco (resaltado al pasar el puntero), detrás de la miniatura */
		int borde = 3;
		m->marco = wlr_scene_rect_create(V.raiz, w + 2 * borde, h + 2 * borde, TRANSPARENTE);
		wlr_scene_node_set_position(&m->marco->node, m->destino.x - borde, m->destino.y - borde);
		wlr_scene_rect_set_corner_radius(m->marco, 10 + borde, CORNER_LOCATION_ALL);
		wlr_scene_rect_set_clipped_region(m->marco, (struct clipped_region){
			.corner_radius = 10, .corners = CORNER_LOCATION_ALL,	/* = esquinas de la miniatura */
			.area = { borde, borde, w, h },
		});
		wlr_scene_node_lower_to_bottom(&m->marco->node);
		wlr_scene_node_place_above(&m->marco->node, &V.velo->node);
		/* sombra suave debajo de todo (con hueco: no se ve detrás de la miniatura) */
		int sg = 16, off = 6;
		float sin_color[4] = { 0, 0, 0, 0 };
		m->sombra = wlr_scene_shadow_create(V.raiz, w + 2 * sg, h + 2 * sg, 12, sg, sin_color);
		if (m->sombra) {
			wlr_scene_node_set_position(&m->sombra->node, m->destino.x - sg, m->destino.y - sg + off);
			wlr_scene_shadow_set_clipped_region(m->sombra, (struct clipped_region){
				.corner_radius = 10, .corners = CORNER_LOCATION_ALL, .area = { sg, sg - off, w, h },
			});
			wlr_scene_node_lower_to_bottom(&m->sombra->node);
			wlr_scene_node_place_above(&m->sombra->node, &V.velo->node);
		}
		/* título con el icono de la app delante, centrados bajo la miniatura */
		int ico = 20, sep = 8;
		const char *app_id = m->view ? view_get_string_prop(m->view, "app_id") : NULL;
		m->icono = app_id && *app_id ? scaled_icon_buffer_create(V.raiz, V.server, ico, ico) : NULL;
		if (m->icono) {
			scaled_icon_buffer_set_app_id(m->icono, app_id);
		}
		m->titulo = scaled_font_buffer_create(V.raiz);
		if (m->titulo) {
			const char *t0 = m->view ? view_get_string_prop(m->view, "title") : "";
			char t[300];
			/* minimizadas: Nel WM no guarda la imagen del título ni de los botones de una ventana que no está
			 * en pantalla: se dice en el título y la miniatura va algo transparente */
			snprintf(t, sizeof(t), "%s%s", t0 ? t0 : "", m->minimizada ? "  ·  minimizada" : "");
			int max_t = cw - (m->icono ? ico + sep : 0);
			scaled_font_buffer_update(m->titulo, t, max_t > 40 ? max_t : 40, &rc.font_osd, BLANCO, TRANSPARENTE);
			int total = m->titulo->width + (m->icono ? ico + sep : 0);
			int tx = celda_x + (cw - total) / 2, ty = m->destino.y + h + 10;
			if (m->icono) {
				wlr_scene_node_set_position(&m->icono->scene_buffer->node, tx, ty + (m->titulo->height - ico) / 2);
				tx += ico + sep;
			}
			wlr_scene_node_set_position(&m->titulo->scene_buffer->node, tx, ty);
		}
	}
}

/* antes de dibujar cada fotograma (output.c): abrir/cerrar colocados para la hora de ese fotograma */
void
nel_vista_fotograma(void)
{
	if (V.fase != ABRIENDO && V.fase != CERRANDO) {
		return;
	}
	int dur = nel_anim_duracion(DURACION_MS) * V.lento;
	float lineal = dur > 0 ? (float)(ahora_ms() - V.t0) / (float)dur : 1.0f;
	if (lineal < 1.0f) {
		float p = nel_interpolar(lineal);
		dibujar(V.fase == ABRIENDO ? p : 1.0f - p);
	}
}

static int
tick(void *data)
{
	(void)data;
	/* <animations>: off → shown at once, reduced → 120 ms (nel_anim_duracion) */
	int dur = nel_anim_duracion(DURACION_MS) * V.lento;
	float lineal = dur > 0 ? (float)(ahora_ms() - V.t0) / (float)dur : 1.0f;
	float p = nel_interpolar(lineal);
	if (V.fase == ABRIENDO) {
		dibujar(p);
		if (lineal >= 1.0f) {
			V.fase = ABIERTA;
			if (getenv("NEL_WM_STATS")) {
				wlr_log(WLR_INFO, "nel-anim: vista-abrir, %d ms, %d fotogramas",
					(int)(ahora_ms() - V.t0), V.fotogramas);
			}
			return 0;
		}
	} else if (V.fase == CERRANDO) {
		dibujar(1.0f - p);
		if (lineal >= 1.0f) {
			if (getenv("NEL_WM_STATS")) {
				wlr_log(WLR_INFO, "nel-anim: vista-cerrar, %d ms, %d fotogramas",
					(int)(ahora_ms() - V.t0), V.fotogramas);
			}
			struct view *enf = V.enfocar;
			destruir_todo();
			if (enf && (enf->mapped || enf->minimized)) {	/* minimizada: desktop_focus_view la restaura */
				desktop_focus_view(enf, /* raise */ true);
			}
			return 0;
		}
	} else {
		return 0;
	}
	wl_event_source_timer_update(V.timer, 8);
	return 0;
}

static void abrir(struct server *server, enum modo modo);

void
nel_vista_abrir(struct server *server)
{
	abrir(server, MODO_AREAS);
}

void
nel_vista_ventanas(struct server *server)
{
	abrir(server, MODO_VENTANAS);
}

static void
abrir(struct server *server, enum modo modo)
{
	if (V.fase != CERRADA || server->input_mode != LAB_INPUT_STATE_PASSTHROUGH) {
		return;
	}
	V.modo = modo;
	struct output *out = output_nearest_to_cursor(server);
	if (!out || !out->wlr_output) {
		return;
	}
	V.server = server;
	wlr_output_layout_get_box(server->output_layout, out->wlr_output, &V.pantalla);
	if (wlr_box_empty(&V.pantalla)) {
		return;
	}
	/* áreas */
	V.n = 0;
	struct workspace *ws;
	wl_list_for_each(ws, &server->workspaces.all, link) {
		if (V.n >= MAX_AREAS) {
			break;
		}
		if (ws == server->workspaces.current) {
			V.actual = V.n;
		}
		V.b[V.n++].ws = ws;
	}
	if (V.n < 2 && modo == MODO_AREAS) {
		V.n = 0;
		return;
	}
	V.raiz = wlr_scene_tree_create(&server->scene->tree);
	wlr_scene_node_raise_to_top(&V.raiz->node);
	nel_bloqueo_encima(server);
	/* velo: fondo desenfocado (blur cacheado) y oscurecido; sin blur, más opaco */
	V.velo = wlr_scene_rect_create(V.raiz, V.pantalla.width, V.pantalla.height, TRANSPARENTE);
	wlr_scene_node_set_position(&V.velo->node, V.pantalla.x, V.pantalla.y);
	if (nel_blur_mode() > 0) {
		wlr_scene_rect_set_backdrop_blur(V.velo, true);
		wlr_scene_rect_set_backdrop_blur_optimized(V.velo, true);
		/* vista de áreas más negra: con fondos claros los recuadros no se distinguían */
		V.velo_alfa = modo == MODO_AREAS || V.todas ? 0.65f : COL_VELO[3];
	} else {
		V.velo_alfa = modo == MODO_AREAS || V.todas ? 0.94f : 0.88f;
	}
	/* los modos de ventana se apartan: aquí se copian las ventanas reales tal cual */
	nel_modos_pausar(true);
	wl_array_init(&V.minis);
	if (modo == MODO_VENTANAS) {
		for (int a = 0; a < V.n; a++) {
			if (a != V.actual && V.todas) {
				crear_minis_area(a);
			}
		}
		crear_minis_area(V.actual);	/* las del área actual, las últimas: encima */
		if (V.minis.size == 0) {
			destruir_todo();	/* sin ventanas en el área: nada que enseñar */
			return;
		}
		maquetar_ventanas();
	} else {
		maquetar();
		crear_minis();
		subir_atenuar();
	}
	ventanas_reales(false);
	/* el puntero deja de estar sobre las aplicaciones */
	wlr_seat_pointer_notify_clear_focus(server->seat.seat);
	cursor_set(&server->seat, LAB_CURSOR_DEFAULT);
	V.destino = V.actual;
	V.sel = V.actual;		/* al entrar, la elegida es el área actual */
	V.enfocar = NULL;
	V.pulsada = -1;
	V.salio_esquina = false;
	V.fase = rc.nel_anim > 0 ? ABRIENDO : ABIERTA;
	V.t0 = ahora_ms();
	V.fotogramas = 0;
	dibujar(V.fase == ABRIENDO ? 0.0f : 1.0f);
	if (V.fase == ABRIENDO) {
		wl_event_source_timer_update(V.timer, 8);
	}
	if (getenv("NEL_WM_STATS") && modo == MODO_VENTANAS) {
		struct mini *m;
		wl_array_for_each(m, &V.minis) {
			const char *id = m->view ? view_get_string_prop(m->view, "app_id") : NULL;
			wlr_log(WLR_INFO, "nel-vista: mini %s%s en %d,%d %dx%d", id ? id : "?",
				m->minimizada ? " (minimizada)" : "", m->destino.x, m->destino.y,
				m->destino.width, m->destino.height);
		}
	}
	wlr_log(WLR_INFO, "nel-vista: abierta (%s, %d áreas, %zu ventanas)",
		modo == MODO_VENTANAS ? "ventanas" : "áreas", V.n, V.minis.size / sizeof(struct mini));
}

static void
cerrar_hacia(int area, struct view *enfocar)
{
	if (V.fase == CERRADA || V.fase == CERRANDO) {
		return;
	}
	V.destino = area;
	V.enfocar = enfocar;
	if (V.modo == MODO_VENTANAS && enfocar) {
		struct mini *m;
		wl_array_for_each(m, &V.minis) {
			if (m->view == enfocar) {
				wlr_scene_node_raise_to_top(&nel_copia_arbol(m->copia)->node);
			}
		}
	}
	/* cambiar ya de área (sin deslizamiento): al desaparecer el velo, todo está en su sitio */
	if (area != V.actual && area < V.n) {
		nel_anim_sin_deslizar = true;
		workspaces_switch_to(V.b[area].ws, /* update_focus */ true);
		nel_anim_sin_deslizar = false;
	}
	if (rc.nel_anim <= 0) {
		struct view *enf = V.enfocar;
		destruir_todo();
		if (enf && (enf->mapped || enf->minimized)) {	/* minimizada: desktop_focus_view la restaura */
			desktop_focus_view(enf, true);
		}
		return;
	}
	V.fase = CERRANDO;
	V.t0 = ahora_ms();
	V.fotogramas = 0;
	wl_event_source_timer_update(V.timer, 8);
}

void
nel_vista_cancelar(void)
{
	if (V.fase != CERRADA) {
		destruir_todo();
	}
}

/* ---------- entrada ---------- */

static int
baldosa_en(double x, double y)
{
	for (int i = 0; i < V.n; i++) {
		struct wlr_box *c = &V.b[i].caja;
		if (x >= c->x && x < c->x + c->width && y >= c->y && y < c->y + c->height) {
			return i;
		}
	}
	return -1;
}

static int
mini_en(double x, double y)
{
	int n = V.minis.size / sizeof(struct mini);
	struct mini *ms = V.minis.data;
	for (int i = n - 1; i >= 0; i--) {	/* de arriba abajo */
		struct wlr_box *c = &ms[i].ahora;
		if (x >= c->x && x < c->x + c->width && y >= c->y && y < c->y + c->height) {
			return i;
		}
	}
	return -1;
}

static void
rehacer_minis(void)
{
	struct mini *m;
	wl_array_for_each(m, &V.minis) {
		nel_copia_destruir(m->copia);
	}
	wl_array_release(&V.minis);
	wl_array_init(&V.minis);
	crear_minis();
	subir_atenuar();
	dibujar(1.0f);
}

/*
 * Esquina activa (Manuel 09-12): el 1.er acercamiento abre la vista de los escritorios; con ella abierta, apartarse
 * y volver a la esquina enseña TODAS las ventanas abiertas (de todas las áreas). El velo se queda puesto: las
 * ventanas salen de los recuadros sin parpadeo.
 */
static void
pasar_a_todas(struct server *server)
{
	destruir_todo();	/* mismo evento: no se llega a dibujar nada sin velo */
	V.todas = true;
	V.velo_lleno = true;
	abrir(server, MODO_VENTANAS);
	if (V.fase == CERRADA) {	/* sin ventanas abiertas */
		V.todas = false;
		V.velo_lleno = false;
	}
}

static int
esquina_cumplida(void *data)
{
	struct server *server = data;
	if (V.en_esquina && V.fase == CERRADA) {
		nel_vista_abrir(server);
	} else if (V.en_esquina && V.salio_esquina && V.fase == ABIERTA && V.modo == MODO_AREAS) {
		pasar_a_todas(server);
	}
	return 0;
}

void
nel_vista_todas(struct server *server)
{
	if (V.fase == ABIERTA && V.modo == MODO_AREAS) {
		pasar_a_todas(server);
	} else if (V.fase == CERRADA) {
		V.todas = true;
		abrir(server, MODO_VENTANAS);
		if (V.fase == CERRADA) {
			V.todas = false;
		}
	}
}

bool
nel_vista_movimiento(struct server *server)
{
	double x = server->seat.cursor->x, y = server->seat.cursor->y;
	if (V.fase == CERRADA) {
		/* esquina activa: arriba a la izquierda de la pantalla, 150 ms */
		if (server->input_mode != LAB_INPUT_STATE_PASSTHROUGH) {
			V.en_esquina = false;
			return false;
		}
		struct output *out = output_nearest_to_cursor(server);
		struct wlr_box b = { 0 };
		if (out && out->wlr_output) {
			wlr_output_layout_get_box(server->output_layout, out->wlr_output, &b);
		}
		bool dentro = !wlr_box_empty(&b) && x <= b.x + 1 && y <= b.y + 1;
		if (dentro && !V.en_esquina) {
			V.en_esquina = true;
			wl_event_source_timer_update(V.esquina_timer, 150);
		} else if (!dentro) {
			V.en_esquina = false;
		}
		return false;
	}
	if (V.modo == MODO_AREAS && V.fase == ABIERTA) {
		bool en = x <= V.pantalla.x + 1 && y <= V.pantalla.y + 1;
		if (x > V.pantalla.x + 40 || y > V.pantalla.y + 40) {
			V.salio_esquina = true;
		}
		if (en && V.salio_esquina && !V.en_esquina) {
			V.en_esquina = true;
			wl_event_source_timer_update(V.esquina_timer, 150);
		} else if (!en) {
			V.en_esquina = false;
		}
	}
	cursor_set(&server->seat, LAB_CURSOR_DEFAULT);
	if (V.modo == MODO_VENTANAS) {
		int e = V.fase == ABIERTA ? mini_en(x, y) : -1;
		if (e != V.encima) {
			V.encima = e;
			dibujar(1.0f);
		}
		return true;
	}
	if (V.fase == ABIERTA && V.pulsada < 0) {
		int b = baldosa_en(x, y);
		if (b >= 0 && b != V.sel) {
			V.sel = b;
			dibujar(1.0f);
		}
	}
	if (V.fase != ABIERTA || V.pulsada < 0) {
		return true;
	}
	struct mini *m = &((struct mini *)V.minis.data)[V.pulsada];
	double dx = x - V.px0, dy = y - V.py0;
	if (!V.arrastrando && dx * dx + dy * dy > 64) {
		V.arrastrando = true;
		wlr_scene_node_raise_to_top(&nel_copia_arbol(m->copia)->node);
	}
	if (V.arrastrando) {
		m->ahora = V.caja0;
		m->ahora.x += (int)dx;
		m->ahora.y += (int)dy;
		nel_copia_colocar(m->copia, m->ahora, 0.9f);
	}
	return true;
}

bool
nel_vista_boton(struct server *server, uint32_t boton, bool pulsado)
{
	(void)server;
	if (V.fase == CERRADA) {
		return false;
	}
	if (V.fase != ABIERTA || boton != BTN_LEFT) {
		return true;	/* durante las animaciones, o con otros botones: nada */
	}
	double x = V.server->seat.cursor->x, y = V.server->seat.cursor->y;
	if (V.modo == MODO_VENTANAS) {
		if (!pulsado) {
			int i = mini_en(x, y);
			struct mini *m = i >= 0 ? &((struct mini *)V.minis.data)[i] : NULL;
			cerrar_hacia(m ? m->area : V.actual, m ? m->view : NULL);	/* «todas»: va a su área */
		}
		return true;
	}
	if (pulsado) {
		V.pulsada = mini_en(x, y);
		V.arrastrando = false;
		V.px0 = x;
		V.py0 = y;
		if (V.pulsada >= 0) {
			V.caja0 = ((struct mini *)V.minis.data)[V.pulsada].ahora;
		}
		return true;
	}
	/* soltar */
	int b = baldosa_en(x, y);
	if (V.pulsada >= 0) {
		struct mini *m = &((struct mini *)V.minis.data)[V.pulsada];
		struct view *view = m->view;
		int origen = m->area;
		bool arrastro = V.arrastrando;
		V.pulsada = -1;
		V.arrastrando = false;
		if (arrastro) {
			if (view && b >= 0 && b != origen) {
				/* como «Mover a área de trabajo» (SendToDesktop sin seguir) */
				view_move_to_workspace(view, V.b[b].ws);
				if (V.server->active_view == view) {
					desktop_focus_topmost_view(V.server);
				}
				nel_areas_cambio(V.server);
				wlr_log(WLR_INFO, "nel-vista: ventana movida del área %d a la %d",
					origen + 1, b + 1);
			}
			rehacer_minis();	/* recoloca (o devuelve a su sitio) */
			return true;
		}
		/* clic en una ventana: ir a su área y ponerla delante */
		cerrar_hacia(origen, view);
		return true;
	}
	V.pulsada = -1;
	cerrar_hacia(b >= 0 ? b : V.actual, NULL);
	return true;
}

bool
nel_vista_tecla(struct server *server, xkb_keysym_t sym, bool pulsado)
{
	(void)server;
	if (V.fase == CERRADA) {
		return false;
	}
	if (!pulsado) {
		return true;
	}
	if (sym == XKB_KEY_Escape) {
		cerrar_hacia(V.actual, NULL);
		return true;
	}
	if (V.modo != MODO_AREAS || V.fase != ABIERTA) {
		return true;
	}
	int cols = 2, s = V.sel;
	switch (sym) {
	case XKB_KEY_Left: s = s - 1; break;
	case XKB_KEY_Right: case XKB_KEY_Tab: s = s + 1; break;
	case XKB_KEY_ISO_Left_Tab: s = s - 1; break;
	case XKB_KEY_Up: s = s - cols; break;
	case XKB_KEY_Down: s = s + cols; break;
	case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space:
		cerrar_hacia(V.sel, NULL);
		return true;
	default:
		if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9 && (int)(sym - XKB_KEY_1) < V.n) {
			cerrar_hacia((int)(sym - XKB_KEY_1), NULL);
		}
		return true;
	}
	s = (s % V.n + V.n) % V.n;
	if (s != V.sel) {
		V.sel = s;
		dibujar(1.0f);
	}
	return true;	/* con la vista abierta, el teclado no llega a las aplicaciones */
}

void
nel_vista_view_destroy(struct view *view)
{
	struct mini *m;
	wl_array_for_each(m, &V.minis) {
		if (m->view == view) {
			m->view = NULL;
		}
	}
	if (V.enfocar == view) {
		V.enfocar = NULL;
	}
}

void
nel_vista_init(struct server *server)
{
	V.server = server;
	wl_array_init(&V.minis);
	V.timer = wl_event_loop_add_timer(server->wl_event_loop, tick, NULL);
	V.esquina_timer = wl_event_loop_add_timer(server->wl_event_loop, esquina_cumplida, server);
	const char *l = getenv("NEL_WM_ANIM_LENTO");
	V.lento = (l && atoi(l) > 1) ? atoi(l) : 1;
}

void
nel_vista_frame(void)
{
	if (V.fase == ABRIENDO || V.fase == CERRANDO) {
		V.fotogramas++;
	}
}
