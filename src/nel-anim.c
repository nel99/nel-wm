// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: animaciones.
 *
 * Una única función de interpolación (nel_interpolar: 200 ms, ease-out cúbica) mueve
 * «instantáneas» de las ventanas: copias ligeras en la escena que reutilizan los mismos
 * buffers (no se copian píxeles), barra de título, esquinas y sombra incluidas. Mientras
 * dura la animación la ventana real está oculta; al terminar se muestra y la copia se
 * destruye. Al cerrar, la copia mantiene vivos los buffers aunque el cliente ya se haya ido.
 *
 *   abrir:      escala 0,95 → 1 + fundido de entrada
 *   cerrar:     1 → 0,95 + fundido de salida
 *   minimizar:  se encoge hacia el centro de la barra inferior y se desvanece
 *   restaurar:  al revés
 *   maximizar:  del rectángulo viejo al nuevo (el contenido se ve estirado 200 ms)
 *   áreas:      el área saliente se desliza a un lado y la entrante entra por el otro
 *   panel de áreas (nel-areas): «crece» desde la isla de la barra superior
 *
 * <nel><animations>: full (todo), reduced (solo fundidos de 120 ms), off.
 * NEL_WM_ANIM_LENTO=N multiplica la duración (pruebas); con NEL_WM_STATS=1 se registra
 * cuántos fotogramas se dibujaron en cada animación.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/util/log.h>
#include "common/mem.h"
#include "common/scaled-scene-buffer.h"
#include "config/rcxml.h"
#include "labwc.h"
#include "nel-bloqueo.h"
#include "nel-anim.h"
#include "nel-barra.h"
#include "ssd.h"
#include "view.h"
#include "workspaces.h"

enum nel_anim_pista nel_anim_pista = NEL_PISTA_NINGUNA;
bool nel_anim_sin_deslizar;

enum tipo {
	ABRIR, CERRAR, MINIMIZAR, RESTAURAR, MAXIMIZAR, CAPA_ABRIR, CAPA_CERRAR, AREA,
};
static const char *NOMBRES[] = {
	"abrir", "cerrar", "minimizar", "restaurar", "maximizar",
	"panel-abrir", "panel-cerrar", "área",
};

struct elemento {
	struct wlr_scene_node *node;
	int x, y, w, h;		/* coordenadas absolutas en la escena al capturar */
	float opacidad;		/* buffers */
	float color[4];		/* rects y sombras */
	int radio;
	struct clipped_region recorte;
	enum corner_location esquinas;	/* copias recortadas: esquinas a redondear en la miniatura */
	bool blur;			/* el original tenía desenfoque de fondo */
};

struct anim {
	struct wl_list link;
	enum tipo tipo;
	int64_t t0;
	int dur_ms;
	int fotogramas;
	struct wlr_box desde, hacia;	/* caja visible */
	float a_desde, a_hacia;		/* opacidad */
	struct wlr_box base;		/* caja de la instantánea al capturarla */

	struct wlr_scene_tree *copia;
	struct wl_array elementos;

	/* nodo real oculto durante la animación (se vuelve a mostrar al final) */
	struct wlr_scene_node *oculto;
	struct wl_listener oculto_destroy;
	struct view *view;		/* para comprobar si sigue mapeada */
	struct wlr_layer_surface_v1 *capa;

	/* áreas de trabajo */
	struct wlr_scene_tree *area_sale, *area_entra;
	int dx;

	/* maximizar/mover: cuándo se enseñó la real (la copia se funde encima de ella) */
	int64_t t_fin;

	/* captura diferida (abrir ventana o panel): se cancela si la animación termina antes */
	struct wl_event_source *idle;
	bool reutilizable;		/* nel_copia_*: copias de los modos, la vista, la barra, el fundido */
	/* maximizar: copia del contenido NUEVO (ya dibujado a su tamaño), debajo de la vieja, que se funde */
	struct anim *nuevo;
	int64_t t_nuevo;
	int64_t espera0;	/* abrir: esperando a que la app dibuje el tamaño que le dio Nel WM al mapearla */
};

static struct server *g_server;
static struct wl_list anims;		/* struct anim.link */
static struct wl_event_source *temporizador;
static int lento = 1;

/*
 * Copias hechas al PEDIR cerrar (botón, Alt+F4, barra de tareas): las apps se van con un commit sin imagen y
 * cuando llega el unmap ya no hay contenido que copiar (la animación de cerrar enseñaba solo la barra de título).
 * Se guardan apagadas y se usan si el unmap llega en menos de PRECIERRE_MS; si no (la app preguntó «¿guardar?»),
 * se tiran.
 */
#define PRECIERRE_MS 2000
static struct wl_list precierres;	/* struct anim.link, fuera de «anims» */
static struct wl_event_source *temporizador_pre;

/* Copias «recortadas» (vista de áreas y de ventanas): cada buffer se recorta a la caja visible de la ventana
 * (fuera el margen de sombra de las apps con decoración propia y los menús o emergentes abiertos), sin la
 * sombra de la ventana (la vista pone la suya) y con las esquinas de la miniatura redondeadas. */
static bool recortar;
static struct wlr_box caja_recorte;
#define RADIO_MINI 10

static int64_t
ahora_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
 * Curva de los cambios de sitio y tamaño (maximizar, minimizar, restaurar, mover, modos): cubic-bezier(0.45, 0,
 * 0.15, 1). La ease-out cúbica arranca a 3× la velocidad media: en recorridos largos el primer fotograma daba un
 * salto (Manuel 09-12: «transiciones más suaves y limpias»). 13-12 («más lentas, suaves y limpias»): arranque
 * más tranquilo (0.4 → 0.45) y llegada más larga (0.2 → 0.15).
 */
float
nel_curva_estandar(float x)
{
	if (x <= 0.0f) {
		return 0.0f;
	}
	if (x >= 1.0f) {
		return 1.0f;
	}
	const float x1 = 0.45f, x2 = 0.15f;
	float t = x;
	for (int i = 0; i < 8; i++) {		/* Newton: el t de la curva cuya x es «x» */
		float u = 1.0f - t;
		float bx = 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t - x;
		float dx = 3 * u * u * x1 + 6 * u * t * (x2 - x1) + 3 * t * t * (1.0f - x2);
		if (bx > -1e-4f && bx < 1e-4f) {
			break;
		}
		if (dx > 1e-6f) {
			t -= bx / dx;
		}
		t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
	}
	float u = 1.0f - t;
	return 3 * u * t * t + t * t * t;
}

/* La función de animación única: ease-out cúbica sobre [0, 1] */
float
nel_interpolar(float t)
{
	if (t <= 0.0f) {
		return 0.0f;
	}
	if (t >= 1.0f) {
		return 1.0f;
	}
	float u = 1.0f - t;
	return 1.0f - u * u * u;
}

static int
mezcla(int a, int b, float p)
{
	return a + (int)((float)(b - a) * p + (b >= a ? 0.5f : -0.5f));
}

/* ---------- instantáneas ---------- */

static float
suave(float x, float a, float b)
{
	float t = (x - a) / (b - a);
	t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
	return t * t * (3.0f - 2.0f * t);
}

/*
 * Opacidad de las ventanas que viajan al dock y vuelven (13-12, «más limpio»): al minimizar sigue opaca el primer
 * tercio y se desvanece al acercarse al dock (antes se transparentaba desde el principio y se veía un fantasma
 * cruzando la pantalla); al restaurar ya es opaca a mitad de camino.
 */
static float
alfa_avance(struct anim *a, float p)
{
	switch (a->tipo) {
	case MINIMIZAR:
		return suave(p, 0.30f, 1.0f);
	case RESTAURAR:
		return suave(p, 0.0f, 0.55f);
	default:
		return p;
	}
}

static bool
nunca_acepta_input(struct wlr_scene_buffer *b, double *sx, double *sy)
{
	(void)b; (void)sx; (void)sy;
	return false;
}

static bool
copia_sin_entrada(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	(void)buffer; (void)sx; (void)sy;
	return false;
}

/* la escala más alta de las pantallas (las piezas de la barra se dibujan para ella) */
static double
escala_mayor(void)
{
	double s = 1.0;
	struct output *o;
	if (g_server) {
		wl_list_for_each(o, &g_server->outputs, link) {
			if (o->wlr_output && o->wlr_output->scale > s) {
				s = o->wlr_output->scale;
			}
		}
	}
	return s;
}

static void
capturar_nodo(struct anim *a, struct wlr_scene_node *node, int x, int y, bool raiz)
{
	if (!raiz && !node->enabled) {
		return;
	}
	x += node->x;
	y += node->y;
	struct elemento e = { .x = x, .y = y, .opacidad = 1.0f };

	switch (node->type) {
	case WLR_SCENE_NODE_TREE: {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			capturar_nodo(a, child, x, y, false);
		}
		return;
	}
	case WLR_SCENE_NODE_BUFFER: {
		struct wlr_scene_buffer *src = wlr_scene_buffer_from_node(node);
		if (!src->buffer) {
			/* piezas de la barra que nunca se han visto (tapadas): se dibujan ahora o la copia sale sin
			 * esquinas ni botones (esquinas cuadradas en Atenuar/Profundidad) */
			scaled_scene_buffer_ensure(src, escala_mayor());
		}
		if (!src->buffer) {
			return;
		}
		e.w = src->dst_width ? src->dst_width : src->buffer->width;
		e.h = src->dst_height ? src->dst_height : src->buffer->height;
		if (e.w <= 0 || e.h <= 0) {
			return;
		}
		struct wlr_fbox fuente = src->src_box;
		if (wlr_fbox_empty(&fuente)) {
			fuente = (struct wlr_fbox){ 0, 0, src->buffer->width, src->buffer->height };
		}
		if (recortar) {
			struct wlr_box r = { e.x, e.y, e.w, e.h }, i;
			if (!wlr_box_intersection(&i, &r, &caja_recorte)) {
				return;		/* fuera de la ventana (menú, emergente): no va en la miniatura */
			}
			if (src->transform == WL_OUTPUT_TRANSFORM_NORMAL
					&& (i.x != r.x || i.y != r.y || i.width != r.width || i.height != r.height)) {
				double kx = fuente.width / r.width, ky = fuente.height / r.height;
				fuente = (struct wlr_fbox){ fuente.x + (i.x - r.x) * kx, fuente.y + (i.y - r.y) * ky,
					i.width * kx, i.height * ky };
				e.x = i.x; e.y = i.y; e.w = i.width; e.h = i.height;
			}
			/* esquinas de la miniatura: las del buffer que toca el borde de arriba o de abajo */
			if (e.x <= caja_recorte.x + 1 && e.x + e.w >= caja_recorte.x + caja_recorte.width - 1) {
				if (e.y <= caja_recorte.y + 1) {
					e.esquinas |= CORNER_LOCATION_TOP;
				}
				if (e.y + e.h >= caja_recorte.y + caja_recorte.height - 1) {
					e.esquinas |= CORNER_LOCATION_BOTTOM;
				}
			}
		}
		struct wlr_scene_buffer *b = wlr_scene_buffer_create(a->copia, src->buffer);
		if (!b) {
			return;
		}
		/* las copias solo se ven: el puntero las atraviesa (si no, el fundido «bloquea» el escritorio) */
		b->point_accepts_input = copia_sin_entrada;
		wlr_scene_buffer_set_source_box(b, &fuente);
		wlr_scene_buffer_set_transform(b, src->transform);
		wlr_scene_buffer_set_filter_mode(b, src->filter_mode);
		wlr_scene_buffer_set_corner_radius(b, src->corner_radius, src->corners);
		wlr_scene_buffer_set_backdrop_blur(b, src->backdrop_blur);
		wlr_scene_buffer_set_backdrop_blur_optimized(b, src->backdrop_blur_optimized);
		wlr_scene_buffer_set_backdrop_blur_ignore_transparent(b,
			src->backdrop_blur_ignore_transparent);
		b->point_accepts_input = nunca_acepta_input;
		e.node = &b->node;
		e.opacidad = src->opacity;
		e.blur = src->backdrop_blur;
		e.radio = src->corner_radius;
		break;
	}
	case WLR_SCENE_NODE_RECT: {
		struct wlr_scene_rect *src = wlr_scene_rect_from_node(node);
		e.w = src->width;
		e.h = src->height;
		struct wlr_scene_rect *r = wlr_scene_rect_create(a->copia, e.w, e.h, src->color);
		if (!r) {
			return;
		}
		wlr_scene_rect_set_corner_radius(r, src->corner_radius, src->corners);
		wlr_scene_rect_set_clipped_region(r, src->clipped_region);
		wlr_scene_rect_set_backdrop_blur(r, src->backdrop_blur);
		wlr_scene_rect_set_backdrop_blur_optimized(r, src->backdrop_blur_optimized);
		r->accepts_input = false;
		e.node = &r->node;
		e.blur = src->backdrop_blur;
		memcpy(e.color, src->color, sizeof(e.color));
		e.radio = src->corner_radius;
		e.recorte = src->clipped_region;
		break;
	}
	case WLR_SCENE_NODE_SHADOW: {
		if (recortar) {
			return;		/* la vista pone su propia sombra suave a cada miniatura */
		}
		struct wlr_scene_shadow *src = wlr_scene_shadow_from_node(node);
		e.w = src->width;
		e.h = src->height;
		struct wlr_scene_shadow *s = wlr_scene_shadow_create(a->copia, e.w, e.h,
			src->corner_radius, src->blur_sigma, src->color);
		if (!s) {
			return;
		}
		wlr_scene_shadow_set_clipped_region(s, src->clipped_region);
		e.node = &s->node;
		memcpy(e.color, src->color, sizeof(e.color));
		e.radio = src->corner_radius;
		e.recorte = src->clipped_region;
		break;
	}
	default:
		return;
	}
	struct elemento *dst = wl_array_add(&a->elementos, sizeof(*dst));
	if (dst) {
		*dst = e;
	}
}

static void
aplicar(struct anim *a, float p)
{
	if (a->tipo == AREA) {
		int x = mezcla(0, -a->dx, p);
		wlr_scene_node_set_position(&a->area_sale->node, x, 0);
		wlr_scene_node_set_position(&a->area_entra->node, x + a->dx, 0);
		return;
	}
	if ((a->tipo == CERRAR || a->tipo == MINIMIZAR) && a->copia) {
		/*
		 * La copia de la que se va, encima de todas las ventanas de su área: al cerrarse, labwc da el foco a
		 * la de debajo y la SUBE, y la tapaba (si era más grande, la animación de cerrar no se veía nada)
		 */
		wlr_scene_node_raise_to_top(&a->copia->node);
	}
	struct wlr_box c = {
		.x = mezcla(a->desde.x, a->hacia.x, p),
		.y = mezcla(a->desde.y, a->hacia.y, p),
		.width = mezcla(a->desde.width, a->hacia.width, p),
		.height = mezcla(a->desde.height, a->hacia.height, p),
	};
	float alfa = a->a_desde + (a->a_hacia - a->a_desde) * alfa_avance(a, p);
	/*
	 * Ventana desvaneciéndose (abrir, cerrar, minimizar, restaurar), sin desenfoque: el blur «light» enseña el
	 * FONDO de pantalla desenfocado, no las ventanas de debajo, y se veía un cristal beis tapándolas. Las copias
	 * de los modos/vista se quedan como la real (cristal; los vuelos aterrizan sin salto).
	 */
	bool blur = a->reutilizable || alfa >= 0.999f;
	float sx = a->base.width > 0 ? (float)c.width / a->base.width : 1.0f;
	float sy = a->base.height > 0 ? (float)c.height / a->base.height : 1.0f;
	float sm = sx < sy ? sx : sy;

	struct elemento *e;
	wl_array_for_each(e, &a->elementos) {
		int x = c.x + (int)((float)(e->x - a->base.x) * sx);
		int y = c.y + (int)((float)(e->y - a->base.y) * sy);
		int w = (int)((float)e->w * sx + 0.5f);
		int h = (int)((float)e->h * sy + 0.5f);
		/* lo que mide 0 (bordes vacíos de la decoración) se queda en 0: si no, salía un marco de 1 px
		 * cuadrado alrededor de las esquinas redondas */
		w = e->w == 0 ? 0 : w < 1 ? 1 : w;
		h = e->h == 0 ? 0 : h < 1 ? 1 : h;
		wlr_scene_node_set_position(e->node, x, y);
		switch (e->node->type) {
		case WLR_SCENE_NODE_BUFFER: {
			struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(e->node);
			wlr_scene_buffer_set_dest_size(b, w, h);
			wlr_scene_buffer_set_opacity(b, e->opacidad * alfa);
			if (b->backdrop_blur != (e->blur && blur)) {
				wlr_scene_buffer_set_backdrop_blur(b, e->blur && blur);
			}
			if (e->esquinas) {
				int r = (int)(e->radio * sm);
				wlr_scene_buffer_set_corner_radius(b, r > RADIO_MINI ? r : RADIO_MINI,
					e->esquinas | (e->radio > 0 ? b->corners : 0));
			} else if (e->radio > 0) {
				wlr_scene_buffer_set_corner_radius(b, (int)(e->radio * sm), b->corners);
			}
			break;
		}
		case WLR_SCENE_NODE_RECT: {
			struct wlr_scene_rect *r = wlr_scene_rect_from_node(e->node);
			wlr_scene_rect_set_size(r, w, h);
			float col[4];
			for (int i = 0; i < 4; i++) {
				col[i] = e->color[i] * alfa;	/* premultiplicado */
			}
			wlr_scene_rect_set_color(r, col);
			if (r->backdrop_blur != (e->blur && blur)) {
				wlr_scene_rect_set_backdrop_blur(r, e->blur && blur);
			}
			break;
		}
		case WLR_SCENE_NODE_SHADOW: {
			struct wlr_scene_shadow *s = wlr_scene_shadow_from_node(e->node);
			wlr_scene_shadow_set_size(s, w, h);
			float col[4];
			for (int i = 0; i < 4; i++) {
				col[i] = e->color[i] * alfa;
			}
			wlr_scene_shadow_set_color(s, col);
			struct clipped_region r = e->recorte;
			r.area.x = (int)(r.area.x * sx);
			r.area.y = (int)(r.area.y * sy);
			r.area.width = (int)(r.area.width * sx);
			r.area.height = (int)(r.area.height * sy);
			r.corner_radius = (int)(r.corner_radius * sm);
			wlr_scene_shadow_set_clipped_region(s, r);
			break;
		}
		default:
			break;
		}
	}
}

/* ---------- ciclo de vida de una animación ---------- */

static void
handle_oculto_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct anim *a = wl_container_of(listener, a, oculto_destroy);
	wl_list_remove(&a->oculto_destroy.link);
	wl_list_init(&a->oculto_destroy.link);
	a->oculto = NULL;
	a->view = NULL;
	a->capa = NULL;
}

static void
terminar(struct anim *a)
{
	if (a->nuevo) {
		terminar(a->nuevo);
		a->nuevo = NULL;
	}
	aplicar(a, 1.0f);
	if (a->tipo == AREA) {
		wlr_scene_node_set_enabled(&a->area_sale->node, false);
		wlr_scene_node_set_position(&a->area_sale->node, 0, 0);
		wlr_scene_node_set_position(&a->area_entra->node, 0, 0);
	}
	if (a->oculto) {
		bool mostrar = true;
		if (a->view) {
			mostrar = a->view->mapped && !a->view->minimized;
		} else if (a->capa) {
			mostrar = a->capa->surface->mapped;
		}
		if (mostrar) {
			wlr_scene_node_set_enabled(a->oculto, true);
		}
	}
	if (getenv("NEL_WM_STATS") && a->t0) {	/* t0 = 0: no llegó a animarse */
		wlr_log(WLR_INFO, "nel-anim: %s, %d ms, %d fotogramas", NOMBRES[a->tipo],
			(int)(ahora_ms() - a->t0), a->fotogramas);
	}
	/* 0.9.6: si aún esperaba su captura (idle_abrir/idle_capa), cancelarla: antes se ejecutaba sobre la
	 * animación ya liberada y dejaba una copia «fantasma» de la ventana en pantalla */
	if (a->idle) {
		wl_event_source_remove(a->idle);
		a->idle = NULL;
	}
	wl_list_remove(&a->oculto_destroy.link);
	if (a->copia) {
		wlr_scene_node_destroy(&a->copia->node);
	}
	wl_array_release(&a->elementos);
	wl_list_remove(&a->link);
	free(a);
}

/* los cambios de sitio/tamaño con la curva estándar; los fundidos (abrir, cerrar, paneles), ease-out */
static float
curva(struct anim *a, float lineal)
{
	switch (a->tipo) {
	case MINIMIZAR:
	case RESTAURAR:
	case MAXIMIZAR:
	case AREA:
		return nel_curva_estandar(lineal);
	default:
		return nel_interpolar(lineal);
	}
}

#define ESPERA_MS 250	/* lo más que la copia espera a que la app dibuje su tamaño nuevo */
#define CRUCE_MS 180
#define ESPERA_ABRIR_MS 300
static void idle_abrir(void *data);	/* maximizar: lo viejo se funde sobre lo nuevo en cuanto la app lo ha dibujado */
static void maxi_nuevo(struct anim *a, int64_t t);
static void maxi_aplicar(struct anim *a, int64_t t, float p);
#define FUNDIDO_MS 100	/* la copia (contenido viejo estirado) se desvanece sobre la real ya dibujada */

/*
 * Final de maximizar/mover: la copia se queda en la caja nueva hasta que la app ha dibujado ese tamaño
 * (current == pending; como mucho ESPERA_MS) y entonces se ve la real DEBAJO y la copia se funde en FUNDIDO_MS:
 * sin el salto de contenido estirado → contenido nuevo. Devuelve true cuando ha terminado del todo.
 */
static bool
aterrizar(struct anim *a, int64_t t)
{
	if (!a->t_fin) {
		struct view *v = a->view;
		bool lista = !v || !v->mapped || v->minimized || wlr_box_equal(&v->current, &v->pending)
			|| t - a->t0 > a->dur_ms + ESPERA_MS;
		aplicar(a, 1.0f);
		if (!lista) {
			return false;
		}
		if (a->oculto && v && v->mapped && !v->minimized) {
			wlr_scene_node_set_enabled(a->oculto, true);
		}
		a->t_fin = t;
		return false;
	}
	float f = (float)(t - a->t_fin) / FUNDIDO_MS;
	if (f >= 1.0f) {
		return true;
	}
	a->a_desde = a->a_hacia = 1.0f - f;
	aplicar(a, 1.0f);
	return false;
}

static int
tick(void *data)
{
	(void)data;
	int64_t t = ahora_ms();
	struct anim *a, *tmp;
	wl_list_for_each_safe(a, tmp, &anims, link) {
		if (a->t0 == 0) {
			if (a->espera0 && !a->idle) {
				idle_abrir(a);	/* esperando el tamaño Nel: ¿ya lo ha dibujado? */
			}
			continue;	/* aún esperando su primera imagen */
		}
		float lineal = (float)(t - a->t0) / (float)a->dur_ms;
		if (lineal >= 1.0f && a->tipo == MAXIMIZAR && a->nuevo) {
			/* lo nuevo ya está debajo, en su sitio: termina cuando lo viejo acaba de fundirse */
			if (t - a->t_nuevo >= CRUCE_MS) {
				terminar(a);
			} else {
				maxi_aplicar(a, t, 1.0f);
			}
		} else if (lineal >= 1.0f && a->tipo == MAXIMIZAR) {
			if (aterrizar(a, t)) {
				terminar(a);
			}
		} else if (lineal >= 1.0f) {
			terminar(a);
		} else if (a->tipo == MAXIMIZAR) {
			maxi_nuevo(a, t);
			maxi_aplicar(a, t, curva(a, lineal));
		} else {
			aplicar(a, curva(a, lineal));
		}
	}
	if (!wl_list_empty(&anims)) {
		wl_event_source_timer_update(temporizador, 8);
	}
	return 0;
}

/* antes de dibujar cada fotograma (output.c): cada animación en marcha, colocada para la hora de ese fotograma
 * (el temporizador de 8 ms va desfasado con la pantalla; él solo termina las animaciones) */
void
nel_anim_fotograma(void)
{
	int64_t t = ahora_ms();
	struct anim *a;
	wl_list_for_each(a, &anims, link) {
		if (a->t0 == 0) {
			continue;
		}
		float lineal = (float)(t - a->t0) / (float)a->dur_ms;
		if (lineal < 1.0f && a->tipo == MAXIMIZAR) {
			maxi_nuevo(a, t);
			maxi_aplicar(a, t, curva(a, lineal));
		} else if (lineal < 1.0f) {
			aplicar(a, curva(a, lineal));
		} else if (a->tipo == MAXIMIZAR && a->nuevo) {
			maxi_aplicar(a, t, 1.0f);
		} else if (a->tipo == MAXIMIZAR && a->t_fin) {
			aterrizar(a, t);	/* el fundido final, también a la hora de cada fotograma */
		}
	}
}

void
nel_anim_frame(void)
{
	struct anim *a;
	wl_list_for_each(a, &anims, link) {
		a->fotogramas++;
	}
}

static int
duracion(int completa)
{
	return (rc.nel_anim >= 2 ? completa : 120) * lento;
}

bool
nel_anim_ocultando(struct view *view)
{
	/* an open/restore/maximize animation is showing a copy of this window and keeps the real one hidden
	 * until it ends (then terminar() shows it): nobody else must show it meanwhile */
	struct anim *a;
	wl_list_for_each(a, &anims, link) {
		if (a->view == view && a->oculto && a->oculto == &view->scene_tree->node) {
			return true;
		}
	}
	return false;
}

int
nel_anim_duracion(int completa)
{
	/* the same rule for every Nel animation: <animations> off → 0 (no animation), reduced → 120 ms */
	return rc.nel_anim <= 0 ? 0 : duracion(completa);
}

static struct anim *
nueva(enum tipo tipo)
{
	struct anim *a = znew(*a);
	a->tipo = tipo;
	wl_array_init(&a->elementos);
	wl_list_init(&a->oculto_destroy.link);
	wl_list_insert(&anims, &a->link);
	return a;
}

static void
arrancar(struct anim *a)
{
	a->t0 = ahora_ms();
	aplicar(a, 0.0f);
	wl_event_source_timer_update(temporizador, 8);
}

static void
ocultar(struct anim *a, struct wlr_scene_node *node)
{
	a->oculto = node;
	wlr_scene_node_set_enabled(node, false);
	a->oculto_destroy.notify = handle_oculto_destroy;
	wl_list_remove(&a->oculto_destroy.link);
	wl_signal_add(&node->events.destroy, &a->oculto_destroy);
}

/*
 * Crea la copia de «real» como hermana de «encima», justo por encima de él.
 * Para ventanas, encima = la propia ventana (mismo nivel). Para paneles (capas), encima =
 * el árbol de su capa: la copia NO puede ir dentro del árbol de la capa, porque labwc y
 * nel-barra recorren esos árboles dando por hecho que todo son paneles reales.
 */
static void
crear_copia_en(struct anim *a, struct wlr_scene_node *real, struct wlr_scene_node *encima)
{
	a->copia = wlr_scene_tree_create(encima->parent);
	wlr_scene_node_place_above(&a->copia->node, encima);
	int qx = 0, qy = 0;
	wlr_scene_node_coords(&encima->parent->node, &qx, &qy);
	/* las copias usan coordenadas absolutas: compensar la posición del padre */
	wlr_scene_node_set_position(&a->copia->node, -qx, -qy);
	int px = 0, py = 0;
	wlr_scene_node_coords(&real->parent->node, &px, &py);
	capturar_nodo(a, real, px, py, true);
}

static void
crear_copia(struct anim *a, struct wlr_scene_node *real)
{
	crear_copia_en(a, real, real);
}

/* Termina en seco las animaciones de una ventana (p. ej. si empieza otra) */
static void
cortar_view(struct view *view)
{
	struct anim *a, *tmp;
	wl_list_for_each_safe(a, tmp, &anims, link) {
		if (a->view == view) {
			terminar(a);
		}
	}
}

/*
 * Maximizar/restaurar/encajar más limpio (13-12): en cuanto la app ha dibujado su tamaño nuevo (normalmente en
 * 1–3 fotogramas), se copia ESE contenido y viaja debajo de la copia vieja, que se funde en CRUCE_MS. Antes la
 * copia vieja viajaba estirada todo el recorrido y al final cambiaba al contenido nuevo (se veía el texto
 * deformado y un salto al aterrizar).
 */
static void
maxi_nuevo(struct anim *a, int64_t t)
{
	struct view *v = a->view;
	if (a->nuevo || !v || !a->oculto || !v->mapped || v->minimized || !a->copia
			|| v->pending_configure_serial || !wlr_box_equal(&v->current, &v->pending)
			|| t - a->t0 < 16) {
		return;
	}
	struct anim *n = nueva(MAXIMIZAR);
	wl_list_remove(&n->link);		/* la lleva la animación de la vieja, no el ciclo general */
	wl_list_init(&n->link);
	crear_copia(n, &v->scene_tree->node);
	if (n->elementos.size == 0) {
		terminar(n);
		return;
	}
	wlr_scene_node_place_above(&a->copia->node, &n->copia->node);	/* la vieja, encima */
	n->base = nel_anim_caja_visible(v, v->current);
	n->desde = a->desde;
	n->hacia = a->hacia;
	n->a_desde = n->a_hacia = 1.0f;
	a->nuevo = n;
	a->t_nuevo = t;
}

static void
maxi_aplicar(struct anim *a, int64_t t, float p)
{
	if (a->nuevo) {
		float f = (float)(t - a->t_nuevo) / CRUCE_MS;
		f = f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
		a->a_desde = a->a_hacia = 1.0f - suave(f, 0.0f, 1.0f);
		aplicar(a->nuevo, p);
	}
	aplicar(a, p);
}

/* ---------- ventanas ---------- */

struct wlr_box
nel_anim_caja_visible(struct view *view, struct wlr_box geo)
{
	struct border m = ssd_get_margin(view->ssd);
	return (struct wlr_box){
		.x = geo.x - m.left, .y = geo.y - m.top,
		.width = geo.width + m.left + m.right,
		.height = geo.height + m.top + m.bottom,
	};
}

static struct wlr_box
escalar_centro(struct wlr_box b, float s)
{
	int w = (int)(b.width * s), h = (int)(b.height * s);
	return (struct wlr_box){ b.x + (b.width - w) / 2, b.y + (b.height - h) / 2, w, h };
}

/*
 * Destino de minimizar (y origen de restaurar): el botón de la ventana en la barra de tareas, si la barra
 * lo ha dicho (view->nel_icono, set_rectangle); la ventana encoge con su proporción hasta el alto del
 * botón, centrada en él. Si no: centro de la barra inferior de la salida de la ventana.
 */
static struct wlr_box
caja_barra(struct view *view, struct wlr_box b)
{
	struct wlr_box ic = view->nel_icono;
	if (ic.width > 0 && ic.height > 0 && b.width > 0 && b.height > 0) {
		int h = ic.height, w = (int)((double)b.width * h / b.height);
		if (w > ic.width) {
			w = ic.width;
			h = (int)((double)b.height * w / b.width);
		}
		w = w < 1 ? 1 : w;
		h = h < 1 ? 1 : h;
		return (struct wlr_box){ ic.x + (ic.width - w) / 2, ic.y + (ic.height - h) / 2, w, h };
	}
	/*
	 * waybar 0.12 does not send set_rectangle: go to the open-apps zone of the dock (its buttons sit at
	 * the right end, just before the clock), resting on top of the dock: the copy is drawn below the
	 * layers, so aiming at the middle of the dock hid the end of the effect behind it
	 */
	struct wlr_box dock;
	if (b.width > 0 && b.height > 0 && nel_barra_caja_dock(view->output, &dock)) {
		int h = dock.height * 2 / 3, w = (int)((double)b.width * h / b.height);
		int cx = dock.x + dock.width - 150, abajo = dock.y + 6;
		return (struct wlr_box){ cx - w / 2, abajo - h, w < 1 ? 1 : w, h < 1 ? 1 : h };
	}
	struct wlr_box out = { 0 };
	if (view->output && view->output->wlr_output) {
		wlr_output_layout_get_box(g_server->output_layout,
			view->output->wlr_output, &out);
	}
	int w = b.width / 4, h = b.height / 4;
	return (struct wlr_box){ out.x + out.width / 2 - w / 2, out.y + out.height - h, w, h };
}

static void
idle_abrir(void *data)
{
	struct anim *a = data;
	a->idle = NULL;
	/* ¿sigue la ventana ahí y con contenido? */
	if (!a->view || !a->oculto || !a->view->mapped) {
		terminar(a);
		return;
	}
	struct view *view = a->view;
	/*
	 * Nel WM la encogió al mapearla (forma Nel, 13-12): su primera imagen aún es la grande. Se espera (oculta) a
	 * que dibuje la buena, como mucho ESPERA_ABRIR_MS: así aparece ya con su tamaño, sin salto.
	 */
	if (view->pending_configure_serial) {
		int64_t t = ahora_ms();
		if (!a->espera0) {
			a->espera0 = t;
		}
		if (t - a->espera0 < ESPERA_ABRIR_MS) {
			wl_event_source_timer_update(temporizador, 8);
			return;		/* tick() vuelve a llamar */
		}
	}
	crear_copia(a, &view->scene_tree->node);
	if (a->elementos.size == 0) {
		terminar(a);	/* sin contenido todavía: se muestra tal cual */
		return;
	}
	struct wlr_box caja = nel_anim_caja_visible(view, view->current);
	a->base = caja;
	a->hacia = caja;
	a->a_desde = 0.0f;
	a->a_hacia = 1.0f;
	if (a->tipo == RESTAURAR && rc.nel_anim >= 2) {
		a->desde = caja_barra(view, caja);
	} else {
		a->desde = rc.nel_anim >= 2 ? escalar_centro(caja, 0.95f) : caja;
	}
	arrancar(a);
}

void
nel_anim_terminar_todas(void)
{
	struct anim *a, *tmp;
	wl_list_for_each_safe(a, tmp, &anims, link) {
		terminar(a);
	}
}

void
nel_anim_view_map(struct view *view)
{
	if (rc.nel_anim <= 0 || !g_server || !view->scene_tree) {
		return;
	}
	cortar_view(view);
	struct anim *a = nueva(nel_anim_pista == NEL_PISTA_RESTAURAR ? RESTAURAR : ABRIR);
	a->view = view;
	/* restore travels from the dock: a bit longer (same curve) */
	a->dur_ms = duracion(a->tipo == RESTAURAR ? 440 : 260);	/* 13-12: más lentas (320/200) */
	ocultar(a, &view->scene_tree->node);
	/* la primera imagen llega en el mismo commit: capturar cuando termine de procesarse */
	a->idle = wl_event_loop_add_idle(g_server->wl_event_loop, idle_abrir, a);
}

static void
precierre_tirar(struct anim *a)
{
	wl_list_remove(&a->link);
	if (a->copia) {
		wlr_scene_node_destroy(&a->copia->node);
	}
	wl_array_release(&a->elementos);
	free(a);
}

/* el precierre de «view» (NULL si no hay); tira los caducados */
static struct anim *
precierre_de(struct view *view)
{
	struct anim *a, *tmp, *r = NULL;
	int64_t t = ahora_ms();
	wl_list_for_each_safe(a, tmp, &precierres, link) {
		if (t - a->t0 > PRECIERRE_MS) {
			precierre_tirar(a);
		} else if (view && a->view == view) {
			r = a;
		}
	}
	return r;
}

static int
precierres_limpiar(void *data)
{
	(void)data;
	precierre_de(NULL);
	if (!wl_list_empty(&precierres)) {
		wl_event_source_timer_update(temporizador_pre, PRECIERRE_MS);
	}
	return 0;
}

/* ¿la copia tiene el contenido de la ventana? (un buffer de al menos media ventana) */
static bool
tiene_contenido(struct anim *a, struct wlr_box caja)
{
	struct elemento *e;
	wl_array_for_each(e, &a->elementos) {
		if (e->node->type == WLR_SCENE_NODE_BUFFER && (int64_t)e->w * e->h * 2 >= (int64_t)caja.width * caja.height) {
			return true;
		}
	}
	return false;
}

void
nel_anim_view_cerrar_pedido(struct view *view)
{
	if (rc.nel_anim <= 0 || !g_server || !view->scene_tree || !view->mapped || view->minimized) {
		return;
	}
	if (!view->scene_tree->node.enabled) {
		return;		/* oculta (en los modos se ve su copia en otro sitio): saldría un fantasma donde está la real */
	}
	struct anim *a = precierre_de(view);
	if (a) {
		precierre_tirar(a);
	}
	a = znew(*a);
	a->tipo = CERRAR;
	a->view = view;
	wl_array_init(&a->elementos);
	wl_list_init(&a->oculto_destroy.link);
	wl_list_insert(&precierres, &a->link);
	crear_copia(a, &view->scene_tree->node);
	wlr_scene_node_set_enabled(&a->copia->node, false);
	a->base = nel_anim_caja_visible(view, view->current);
	a->t0 = ahora_ms();		/* hora de la copia (aquí no hay animación) */
	if (!tiene_contenido(a, a->base)) {
		precierre_tirar(a);
		return;
	}
	wl_event_source_timer_update(temporizador_pre, PRECIERRE_MS + 50);
}

void
nel_anim_view_unmap(struct view *view)
{
	if (rc.nel_anim <= 0 || !g_server || !view->scene_tree) {
		return;
	}
	cortar_view(view);
	bool minimizar = nel_anim_pista == NEL_PISTA_MINIMIZAR;
	struct anim *pre = minimizar ? NULL : precierre_de(view);
	struct wlr_box caja = nel_anim_caja_visible(view, view->current);
	struct anim *a;
	if (pre) {
		/* la copia de cuando se pidió cerrar: con su contenido */
		a = pre;
		wl_list_remove(&a->link);
		wl_list_insert(&anims, &a->link);
		a->t0 = 0;
		wlr_scene_node_set_enabled(&a->copia->node, true);
		wlr_scene_node_place_above(&a->copia->node, &view->scene_tree->node);
		caja = a->base;
	} else {
		a = nueva(minimizar ? MINIMIZAR : CERRAR);
		crear_copia(a, &view->scene_tree->node);
	}
	/* ligada a la ventana: si vuelve a abrirse/restaurarse, esta copia se corta en seco */
	a->view = view;
	a->dur_ms = duracion(minimizar ? 440 : 220);	/* minimize travels to the dock; 13-12: 320/200 → 440/220 */
	if (a->elementos.size == 0 || (!minimizar && !tiene_contenido(a, caja))) {
		/* sin el contenido (la app ya lo soltó) solo quedaba la barra de título desvaneciéndose: mejor nada */
		terminar(a);
		return;
	}
	a->base = caja;
	a->desde = caja;
	a->a_desde = 1.0f;
	a->a_hacia = 0.0f;
	if (rc.nel_anim >= 2) {
		a->hacia = minimizar ? caja_barra(view, caja) : escalar_centro(caja, 0.95f);
	} else {
		a->hacia = caja;
	}
	arrancar(a);
}

void
nel_anim_view_maximize(struct view *view, struct wlr_box antes)
{
	if (rc.nel_anim < 2 || !g_server || !view->mapped || view->minimized) {
		return;
	}
	cortar_view(view);
	struct wlr_box hacia = nel_anim_caja_visible(view, view->pending);
	if (wlr_box_equal(&antes, &hacia) || wlr_box_empty(&antes)) {
		return;		/* no cambia nada (p. ej. ya estaba en ese borde) */
	}
	struct anim *a = nueva(MAXIMIZAR);
	a->view = view;
	a->dur_ms = duracion(440);	/* 13-12: «más lento y suave» (300) */
	crear_copia(a, &view->scene_tree->node);
	if (a->elementos.size == 0) {
		terminar(a);
		return;
	}
	ocultar(a, &view->scene_tree->node);
	a->base = antes;
	a->desde = antes;
	a->hacia = nel_anim_caja_visible(view, view->pending);
	a->a_desde = a->a_hacia = 1.0f;
	arrancar(a);
}

void
nel_anim_view_destroy(struct view *view)
{
	struct anim *pre = precierre_de(view);
	if (pre) {
		precierre_tirar(pre);
	}
	struct anim *a;
	wl_list_for_each(a, &anims, link) {
		if (a->view == view) {
			a->view = NULL;
		}
	}
}

/* ---------- panel de áreas: crece desde la isla ---------- */

static bool
es_panel_areas(struct wlr_scene_layer_surface_v1 *layer)
{
	const char *ns = layer->layer_surface->namespace;
	return ns && !strcmp(ns, "nel-areas");
}

/* La isla de la barra superior: píldora centrada arriba (≈ 190 × 30, y = 4) */
static struct wlr_box
caja_isla(struct wlr_box panel)
{
	int w = 190, h = 30;
	return (struct wlr_box){ panel.x + panel.width / 2 - w / 2, panel.y + 1, w, h };
}

static void
idle_capa(void *data)
{
	struct anim *a = data;
	a->idle = NULL;
	if (!a->capa || !a->oculto || !a->capa->surface->mapped) {
		terminar(a);
		return;
	}
	/* fuera del árbol de la capa: encima de él */
	crear_copia_en(a, a->oculto, &a->oculto->parent->node);
	if (a->elementos.size == 0) {
		terminar(a);
		return;
	}
	int x = 0, y = 0;
	wlr_scene_node_coords(a->oculto, &x, &y);
	struct wlr_box caja = { x, y, a->capa->current.actual_width, a->capa->current.actual_height };
	a->base = caja;
	a->hacia = caja;
	a->desde = rc.nel_anim >= 2 ? caja_isla(caja) : caja;
	a->a_desde = rc.nel_anim >= 2 ? 0.6f : 0.0f;
	a->a_hacia = 1.0f;
	arrancar(a);
}

void
nel_anim_layer_map(struct wlr_scene_layer_surface_v1 *layer)
{
	if (rc.nel_anim <= 0 || !g_server || !es_panel_areas(layer)) {
		return;
	}
	struct anim *a = nueva(CAPA_ABRIR);
	a->capa = layer->layer_surface;
	a->dur_ms = duracion(200);
	ocultar(a, &layer->tree->node);
	a->idle = wl_event_loop_add_idle(g_server->wl_event_loop, idle_capa, a);
}

/*
 * Al cerrarse, el panel ya no tiene su contenido en la escena cuando llega el aviso
 * (el cliente destruye la superficie). Por eso se guarda una referencia a su última
 * imagen en cada commit (sin copiar píxeles) y es la que se anima de vuelta a la isla.
 */
static struct wlr_buffer *panel_buf;
static struct wlr_box panel_caja;

void
nel_anim_layer_commit(struct wlr_scene_layer_surface_v1 *layer)
{
	if (!es_panel_areas(layer)) {
		return;
	}
	struct wlr_surface *surface = layer->layer_surface->surface;
	if (!surface->buffer || !surface->mapped) {
		return;
	}
	struct wlr_buffer *b = wlr_buffer_lock(&surface->buffer->base);
	if (panel_buf) {
		wlr_buffer_unlock(panel_buf);
	}
	panel_buf = b;
	int x = 0, y = 0;
	wlr_scene_node_coords(&layer->tree->node, &x, &y);
	panel_caja = (struct wlr_box){ x, y, surface->current.width, surface->current.height };
}

void
nel_anim_layer_unmap(struct wlr_scene_layer_surface_v1 *layer)
{
	if (!es_panel_areas(layer)) {
		return;
	}
	struct wlr_buffer *b = panel_buf;
	panel_buf = NULL;
	if (!b) {
		return;
	}
	if (rc.nel_anim <= 0 || !g_server || wlr_box_empty(&panel_caja)) {
		wlr_buffer_unlock(b);
		return;
	}
	struct anim *a = nueva(CAPA_CERRAR);
	a->dur_ms = duracion(200);
	/* encima de todo (el panel es una capa overlay) */
	a->copia = wlr_scene_tree_create(&g_server->scene->tree);
	nel_bloqueo_encima(g_server);
	struct wlr_scene_buffer *sb = wlr_scene_buffer_create(a->copia, b);
	wlr_buffer_unlock(b);	/* el nodo tiene su propia referencia */
	if (!sb) {
		terminar(a);
		return;
	}
	sb->point_accepts_input = nunca_acepta_input;
	wlr_scene_buffer_set_dest_size(sb, panel_caja.width, panel_caja.height);
	struct elemento *e = wl_array_add(&a->elementos, sizeof(*e));
	if (!e) {
		terminar(a);
		return;
	}
	*e = (struct elemento){ .node = &sb->node, .x = panel_caja.x, .y = panel_caja.y,
		.w = panel_caja.width, .h = panel_caja.height, .opacidad = 1.0f };
	a->base = panel_caja;
	a->desde = panel_caja;
	a->hacia = rc.nel_anim >= 2 ? caja_isla(panel_caja) : panel_caja;
	a->a_desde = 1.0f;
	a->a_hacia = 0.0f;
	arrancar(a);
}

/* ---------- áreas de trabajo ---------- */

static int
indice(struct server *server, struct workspace *ws)
{
	int i = 0;
	struct workspace *w;
	wl_list_for_each(w, &server->workspaces.all, link) {
		if (w == ws) {
			return i;
		}
		i++;
	}
	return -1;
}

bool
nel_anim_workspace(struct server *server, struct workspace *desde, struct workspace *hacia)
{
	/* termina cualquier deslizamiento anterior para empezar desde un estado limpio */
	struct anim *a, *tmp;
	wl_list_for_each_safe(a, tmp, &anims, link) {
		if (a->tipo == AREA) {
			terminar(a);
		}
	}
	if (rc.nel_anim < 2 || nel_anim_sin_deslizar) {
		return false;
	}
	struct output *out = output_nearest_to_cursor(server);
	if (!out || !out->wlr_output) {
		return false;
	}
	int ancho = 0, alto = 0;
	wlr_output_effective_resolution(out->wlr_output, &ancho, &alto);
	int dir = indice(server, hacia) > indice(server, desde) ? 1 : -1;
	a = nueva(AREA);
	a->dur_ms = duracion(300);	/* 13-12: 200 → 300 */
	a->area_sale = desde->tree;
	a->area_entra = hacia->tree;
	a->dx = dir * ancho;
	arrancar(a);
	return true;
}

void
nel_anim_init(struct server *server)
{
	g_server = server;
	wl_list_init(&anims);
	temporizador = wl_event_loop_add_timer(server->wl_event_loop, tick, NULL);
	wl_list_init(&precierres);
	temporizador_pre = wl_event_loop_add_timer(server->wl_event_loop, precierres_limpiar, NULL);
	const char *l = getenv("NEL_WM_ANIM_LENTO");
	if (l && atoi(l) > 1) {
		lento = atoi(l);
	}
}

/* ---------- copias reutilizables (vista de áreas) ---------- */

struct nel_copia *
nel_copia_crear_recortada(struct wlr_scene_tree *padre, struct wlr_scene_node *real, struct wlr_box base)
{
	recortar = true;
	caja_recorte = base;
	struct nel_copia *c = nel_copia_crear(padre, real, base);
	recortar = false;
	return c;
}

struct nel_copia *
nel_copia_crear(struct wlr_scene_tree *padre, struct wlr_scene_node *real, struct wlr_box base)
{
	struct anim *a = znew(*a);
	a->reutilizable = true;
	wl_array_init(&a->elementos);
	wl_list_init(&a->link);
	wl_list_init(&a->oculto_destroy.link);
	a->copia = wlr_scene_tree_create(padre);
	/* los elementos usan coordenadas absolutas: compensar la posición del padre */
	int qx = 0, qy = 0;
	wlr_scene_node_coords(&padre->node, &qx, &qy);
	wlr_scene_node_set_position(&a->copia->node, -qx, -qy);
	int px = 0, py = 0;
	if (real->parent) {
		wlr_scene_node_coords(&real->parent->node, &px, &py);
	}
	capturar_nodo(a, real, px, py, true);
	a->base = base;
	return (struct nel_copia *)a;
}

bool
nel_copia_vacia(struct nel_copia *c)
{
	return ((struct anim *)c)->elementos.size == 0;
}

void
nel_copia_colocar(struct nel_copia *c, struct wlr_box caja, float alfa)
{
	struct anim *a = (struct anim *)c;
	a->desde = a->hacia = caja;
	a->a_desde = a->a_hacia = alfa;
	aplicar(a, 1.0f);
}

struct wlr_scene_tree *
nel_copia_arbol(struct nel_copia *c)
{
	return ((struct anim *)c)->copia;
}

void
nel_copia_destruir(struct nel_copia *c)
{
	struct anim *a = (struct anim *)c;
	if (!a) {
		return;
	}
	wlr_scene_node_destroy(&a->copia->node);
	wl_array_release(&a->elementos);
	free(a);
}
