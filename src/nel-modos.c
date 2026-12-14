// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: modos de ventana (escritorio de la demo, docs/referencia/nel-desktop-demo.html).
 *
 * Un modo global para todos los escritorios (orden «modo X» de nel-areas.c; lo elige la isla):
 *   libre        como siempre, nada se mueve solo
 *   atenuar      la activa grande; las demás, copias translúcidas más pequeñas en escalera hacia la esquina
 *                inferior izquierda (cada una asoma PASO_ESCALERA px de la anterior)
 *   escenario    la activa en el centro; las demás reducidas en una columna a la izquierda
 *   mosaico      ventanas reales repartidas sin taparse: la activa en la parte grande, las demás al lado
 *   bordes       la activa en el centro; las demás pegadas a los bordes (asoman al pasar el puntero)
 *   profundidad  la activa delante; las demás detrás, más pequeñas y apagadas, por orden de uso, asomando
 *                por arriba al menos NEL_MODOS_ASOMA px cada una
 *
 * Las ventanas reducidas son copias (nel_copia, sin copiar píxeles) que no reciben el puntero: pulsarlas
 * activa su ventana. La real se oculta mientras tanto. La activa es siempre la ventana real (se mueve y,
 * si no cabe, se redimensiona; Mosaico redimensiona todas respetando su tamaño mínimo). Quedan fuera:
 * maximizadas, pantalla completa, diálogos y ventanas de tamaño fijo. Si el usuario arrastra la activa,
 * se queda donde la deja hasta que cambie el modo o se cierre. Cambiar de modo o reordenar anima las
 * copias y la atenuación (~0,5 s); al volver a «libre», cada ventana vuelve a su sitio y tamaño.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <linux/input-event-codes.h>
#include <pixman.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/util/log.h>
#include "common/mem.h"
#include "labwc.h"
#include "nel-anim.h"
#include "nel-areas.h"
#include "nel-modos.h"
#include "nel-reparto.h"
#include "ssd.h"
#include "view.h"
#include "workspaces.h"

#define ESPERA_MS 250	/* lo más que una copia espera al final a que la app dibuje su tamaño nuevo */
#define DUR_MS 400	/* revision-errores: 480 → 320; 13-12 (Manuel: «más lentas y suaves»): 400 */
#define ALFA_ATENUAR 0.45f
#define MARGEN 16
/*
 * Lo mínimo que asoma (visible y pulsable) de cada ventana no activa en todos los modos que las solapan
 * (Atenuar, Profundidad, Escenario y Bordes; Mosaico no las tapa nunca): un cuadrado de NEL_MODOS_ASOMA × NEL_MODOS_ASOMA px que no tape ninguna ventana de encima ni
 * quede fuera del área útil. Si la distribución da menos, asegurar_asoma() la corrige.
 */
#define NEL_MODOS_ASOMA 50

struct mini {
	struct view *view;
	struct nel_copia *copia;
	struct wlr_box base;		/* caja real al capturar (la copia se escala desde ella) */
	struct wlr_box desde, ahora, hacia;
	float a_desde, a_ahora, a_hacia;
	int orden;			/* 0 = la más cercana (la de encima entre las copias) */
	bool usada;
	bool volver;			/* el modo ya no reduce ventanas: la copia vuelve a su sitio y luego se va */
};

/* «vuelo»: una ventana REAL que cambia de sitio o de tamaño (Mosaico, la activa al centro, volver a Libre…) se
 * ve como una copia que se desliza de la caja vieja a la nueva; la real aparece al terminar (sin saltos) */
struct vuelo {
	struct view *view;
	struct wlr_scene_tree *arbol;
	struct nel_copia *copia;
	struct wlr_box desde, ahora, hacia;
	float a0;			/* opacidad de Atenuar con la que se copió (la copia la sigue en el vuelo) */
};

struct pieza {			/* una pieza (buffer, rect o sombra) de una ventana real atenuada */
	struct wl_list link;
	struct wlr_scene_node *node;
	struct view *view;
	float opacidad;		/* original (buffers) */
	float color[4];		/* original (rects y sombras) */
	struct wl_listener destroy;
};

struct alfa_vista {
	struct view *view;
	float desde, ahora, hacia;
};

static struct {
	struct server *server;
	struct wl_event_source *idle, *timer;
	struct wl_array minis;		/* struct mini */
	struct wl_array alfas;		/* struct alfa_vista (Atenuar) */
	struct wl_array vuelos;		/* struct vuelo */
	struct wl_list piezas;		/* struct pieza */
	struct wlr_scene_tree *raiz;	/* padre de las copias: abajo del todo en el área actual */
	struct workspace *ws;
	int64_t t0;
	int dur;			/* ms of the running animation (nel_anim_duracion) */
	bool animando;
	bool pausado;
	bool consumir_soltar;
	struct view *asomada;		/* Bordes: la copia bajo el puntero asoma más */
	const char *modo;		/* el último aplicado */
} M;

static int64_t
ahora_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int
mezcla(int a, int b, float p)
{
	return a + (int)((float)(b - a) * p);
}

static bool
es(const char *modo)
{
	return !strcmp(nel_areas_modo(), modo);
}

/* ---------------------------------------------------------------- atenuar (piezas de ventanas reales) */
static void
pieza_destruida(struct wl_listener *l, void *data)
{
	(void)data;
	struct pieza *p = wl_container_of(l, p, destroy);
	wl_list_remove(&p->destroy.link);
	wl_list_remove(&p->link);
	free(p);
}

static bool
pieza_conocida(struct wlr_scene_node *node)
{
	struct pieza *p;
	wl_list_for_each(p, &M.piezas, link) {
		if (p->node == node) {
			return true;
		}
	}
	return false;
}

static void pieza_aplicar(struct pieza *p, float alfa);

/* piezas de la ventana que aún no se conocían; las nuevas se atenúan ya a «alfa» */
static void
recoger_piezas(struct view *view, struct wlr_scene_node *node, float alfa)
{
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *t = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *h;
		wl_list_for_each(h, &t->children, link) {
			recoger_piezas(view, h, alfa);
		}
		return;
	}
	if (pieza_conocida(node)) {
		return;
	}
	struct pieza *p = NULL;
	switch (node->type) {
	case WLR_SCENE_NODE_BUFFER:
		p = znew(*p);
		p->opacidad = wlr_scene_buffer_from_node(node)->opacity;
		break;
	case WLR_SCENE_NODE_RECT:
		p = znew(*p);
		memcpy(p->color, wlr_scene_rect_from_node(node)->color, sizeof(p->color));
		break;
	case WLR_SCENE_NODE_SHADOW:
		p = znew(*p);
		memcpy(p->color, wlr_scene_shadow_from_node(node)->color, sizeof(p->color));
		break;
	default:
		return;
	}
	p->node = node;
	p->view = view;
	p->destroy.notify = pieza_destruida;
	wl_signal_add(&node->events.destroy, &p->destroy);
	wl_list_insert(&M.piezas, &p->link);
	if (alfa < 1.0f) {
		pieza_aplicar(p, alfa);
	}
}

static void
pieza_aplicar(struct pieza *p, float alfa)
{
	float c[4];
	for (int i = 0; i < 4; i++) {
		c[i] = p->color[i] * alfa;	/* premultiplicado */
	}
	switch (p->node->type) {
	case WLR_SCENE_NODE_BUFFER:
		wlr_scene_buffer_set_opacity(wlr_scene_buffer_from_node(p->node), p->opacidad * alfa);
		break;
	case WLR_SCENE_NODE_RECT:
		wlr_scene_rect_set_color(wlr_scene_rect_from_node(p->node), c);
		break;
	case WLR_SCENE_NODE_SHADOW:
		wlr_scene_shadow_set_color(wlr_scene_shadow_from_node(p->node), c);
		break;
	default:
		break;
	}
}

static struct alfa_vista *
alfa_de(struct view *view, bool crear)
{
	struct alfa_vista *a;
	wl_array_for_each(a, &M.alfas) {
		if (a->view == view) {
			return a;
		}
	}
	if (!crear) {
		return NULL;
	}
	a = wl_array_add(&M.alfas, sizeof(*a));
	if (a) {
		*a = (struct alfa_vista){ .view = view, .desde = 1.0f, .ahora = 1.0f, .hacia = 1.0f };
	}
	return a;
}

/* quita de la lista la vista y devuelve sus piezas a como estaban */
static void
soltar_alfa(struct view *view)
{
	struct pieza *p, *tmp;
	wl_list_for_each_safe(p, tmp, &M.piezas, link) {
		if (p->view == view) {
			pieza_aplicar(p, 1.0f);
			wl_list_remove(&p->destroy.link);
			wl_list_remove(&p->link);
			free(p);
		}
	}
	struct alfa_vista *a = alfa_de(view, false);
	if (a) {
		struct alfa_vista *ultimo = (struct alfa_vista *)((char *)M.alfas.data + M.alfas.size) - 1;
		*a = *ultimo;
		M.alfas.size -= sizeof(*a);
	}
}

static void
pintar_alfas(void)
{
	struct pieza *p;
	wl_list_for_each(p, &M.piezas, link) {
		struct alfa_vista *a = alfa_de(p->view, false);
		pieza_aplicar(p, a ? a->ahora : 1.0f);
	}
}

/* ---------------------------------------------------------------- copias (ventanas reducidas) */
static struct mini *
mini_de(struct view *view)
{
	struct mini *m;
	wl_array_for_each(m, &M.minis) {
		if (m->view == view) {
			return m;
		}
	}
	return NULL;
}

static void
mostrar_real(struct view *view, bool si)
{
	if (si && nel_anim_ocultando(view)) {
		return;		/* restoring/opening: the animation shows it when it ends (no double window) */
	}
	wlr_scene_node_set_enabled(&view->scene_tree->node, si && view->mapped && !view->minimized);
}

static void
mini_quitar(struct mini *m, bool mostrar)
{
	if (m->copia) {
		nel_copia_destruir(m->copia);
	}
	if (mostrar && m->view) {
		mostrar_real(m->view, true);
	}
	struct mini *ultimo = (struct mini *)((char *)M.minis.data + M.minis.size) - 1;
	*m = *ultimo;
	M.minis.size -= sizeof(*m);
}

static void
quitar_minis(bool mostrar)
{
	while (M.minis.size) {
		mini_quitar((struct mini *)M.minis.data, mostrar);
	}
	if (M.raiz) {
		wlr_scene_node_destroy(&M.raiz->node);
		M.raiz = NULL;
	}
	M.ws = NULL;
}

/* ---------------------------------------------------------------- vuelos (ventanas reales que se mueven) */
static struct vuelo *
vuelo_de(struct view *view)
{
	struct vuelo *v;
	wl_array_for_each(v, &M.vuelos) {
		if (v->view == view) {
			return v;
		}
	}
	return NULL;
}

static void
vuelo_fin(struct vuelo *v, bool mostrar)
{
	if (v->copia) {
		nel_copia_destruir(v->copia);
	}
	if (v->arbol) {
		wlr_scene_node_destroy(&v->arbol->node);
	}
	if (mostrar && v->view && !mini_de(v->view)) {
		mostrar_real(v->view, true);
	}
	struct vuelo *ultimo = (struct vuelo *)((char *)M.vuelos.data + M.vuelos.size) - 1;
	*v = *ultimo;
	M.vuelos.size -= sizeof(*v);
}

static bool
misma_caja(struct wlr_box a, struct wlr_box b)
{
	return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

/* ¿la app ya ha entregado la geometría que se le pidió? (sin configure pendiente) */
static bool
real_lista(struct view *view)
{
	return !view || !view->mapped || misma_caja(view->current, view->pending);
}

static void
vuelos_fin(bool mostrar)
{
	while (M.vuelos.size) {
		vuelo_fin((struct vuelo *)M.vuelos.data, mostrar);
	}
}

/* la real «view» pasa de «desde» a «hacia» (cajas visibles): copia que se desliza, real oculta mientras tanto */
static void
vuelo(struct view *view, struct wlr_box desde, struct wlr_box hacia)
{
	if (M.pausado || desde.width <= 0 || desde.height <= 0 || hacia.width <= 0 || hacia.height <= 0
			|| !view->mapped || view->minimized) {
		return;
	}
	struct vuelo *ya = vuelo_de(view);
	if (ya) {
		desde = ya->ahora;		/* ya volaba: sigue desde donde está */
		vuelo_fin(ya, false);
	}
	if (misma_caja(desde, hacia)) {
		return;
	}
	struct wlr_box base = nel_anim_caja_visible(view, view->current);
	if (base.width <= 0 || base.height <= 0 || !view->scene_tree->node.parent) {
		return;
	}
	struct wlr_scene_tree *arbol = wlr_scene_tree_create(view->scene_tree->node.parent);
	wlr_scene_node_place_above(&arbol->node, &view->scene_tree->node);
	struct nel_copia *c = nel_copia_crear_recortada(arbol, &view->scene_tree->node, base);
	if (nel_copia_vacia(c)) {
		nel_copia_destruir(c);
		wlr_scene_node_destroy(&arbol->node);
		return;
	}
	struct vuelo *v = wl_array_add(&M.vuelos, sizeof(*v));
	if (!v) {
		nel_copia_destruir(c);
		wlr_scene_node_destroy(&arbol->node);
		return;
	}
	struct alfa_vista *av = alfa_de(view, false);
	*v = (struct vuelo){ .view = view, .arbol = arbol, .copia = c, .desde = desde, .ahora = desde, .hacia = hacia,
		.a0 = av && av->ahora > 0.01f ? av->ahora : 1.0f };
	nel_copia_colocar(c, desde, 1.0f);
	mostrar_real(view, false);
}

/* pide una copia de «view» en «hacia» con «alfa»; la real se oculta */
static void
mini_poner(struct view *view, struct wlr_box hacia, float alfa, int orden)
{
	struct mini *m = mini_de(view);
	if (!m) {
		struct wlr_box real = nel_anim_caja_visible(view, view->current);
		/* en vuelo (p. ej. volviendo a su sitio al cambiar de modo) la real está oculta pero dibujada */
		struct vuelo *vu = vuelo_de(view);
		if (real.width <= 0 || real.height <= 0 || (!view->scene_tree->node.enabled && !vu)) {
			return;			/* sin imagen que copiar (aún no se ha dibujado) */
		}
		struct wlr_box desde = real;
		/* atenuada (venía de Atenuar): la copia se hace con sus piezas como estaban y empieza igual de tenue */
		struct alfa_vista *av = alfa_de(view, false);
		float a_desde = av ? av->ahora : 1.0f;
		if (av) {
			soltar_alfa(view);
		}
		if (vu) {
			desde = vu->ahora;	/* la copia sale de donde iba el vuelo */
			vuelo_fin(vu, false);
		}
		struct nel_copia *c = nel_copia_crear_recortada(M.raiz, &view->scene_tree->node, real);
		if (nel_copia_vacia(c)) {
			nel_copia_destruir(c);
			return;
		}
		m = wl_array_add(&M.minis, sizeof(*m));
		if (!m) {
			nel_copia_destruir(c);
			return;
		}
		*m = (struct mini){ .view = view, .copia = c, .base = real, .desde = desde, .ahora = desde,
			.a_desde = a_desde, .a_ahora = a_desde };
		nel_copia_colocar(c, desde, a_desde);
		mostrar_real(view, false);
	}
	m->desde = m->ahora;
	m->a_desde = m->a_ahora;
	m->hacia = hacia;
	m->a_hacia = alfa;
	m->orden = orden;
	m->usada = true;
	m->volver = false;
}

/* caja de una copia con la escala «s» de la ventana real, con su esquina en (x, y) */
static struct wlr_box
caja_escala(struct view *view, int x, int y, float s)
{
	struct wlr_box r = nel_anim_caja_visible(view, view->current);
	return (struct wlr_box){ x, y, (int)(r.width * s), (int)(r.height * s) };
}

/* ---------------------------------------------------------------- lo que asoma de las de detrás */
enum lado { ARRIBA, IZQUIERDA, DERECHA, ABAJO };

/* ¿cabe en la región un cuadrado de NEL_MODOS_ASOMA? (se prueban las esquinas de cada rectángulo) */
static bool
cabe_cuadro(pixman_region32_t *r, int *qx, int *qy)
{
	const int A = NEL_MODOS_ASOMA;
	int nr = 0;
	pixman_box32_t *b = pixman_region32_rectangles(r, &nr);
	for (int i = 0; i < nr; i++) {
		int xs[2] = { b[i].x1, b[i].x2 - A }, ys[2] = { b[i].y1, b[i].y2 - A };
		for (int k = 0; k < 4; k++) {
			pixman_box32_t q = { xs[k & 1], ys[k >> 1], xs[k & 1] + A, ys[k >> 1] + A };
			if (pixman_region32_contains_rectangle(r, &q) == PIXMAN_REGION_IN) {
				if (qx) {
					*qx = q.x1;
					*qy = q.y1;
				}
				return true;
			}
		}
	}
	return false;
}

/* lo que se ve de «c» en «pant» con «encima» (n cajas) tapándola */
static void
region_visible(pixman_region32_t *r, struct wlr_box c, const struct wlr_box *encima, int n, struct wlr_box pant)
{
	pixman_region32_init_rect(r, c.x, c.y, c.width, c.height);
	pixman_region32_intersect_rect(r, r, pant.x, pant.y, pant.width, pant.height);
	for (int i = 0; i < n; i++) {
		pixman_region32_t e;
		pixman_region32_init_rect(&e, encima[i].x, encima[i].y, encima[i].width, encima[i].height);
		pixman_region32_subtract(r, r, &e);
		pixman_region32_fini(&e);
	}
}

static bool
asoma(struct wlr_box c, const struct wlr_box *encima, int n, struct wlr_box pant)
{
	pixman_region32_t r;
	region_visible(&r, c, encima, n, pant);
	bool si = cabe_cuadro(&r, NULL, NULL);
	pixman_region32_fini(&r);
	return si;
}

/*
 * Devuelve «c» movida lo justo para que asome al menos NEL_MODOS_ASOMA: primero hacia fuera por su lado (y
 * luego por los otros), de 8 en 8 px; si no hay manera, se coloca sobre cualquier hueco libre de la pantalla.
 * Solo falla si no queda en toda el área útil un cuadrado sin tapar (muchísimas ventanas).
 */
static struct wlr_box
asegurar_asoma(struct wlr_box c, enum lado lado, const struct wlr_box *encima, int n, struct wlr_box pant)
{
	if (asoma(c, encima, n, pant)) {
		return c;
	}
	static const int dx[4] = { 0, -1, 1, 0 }, dy[4] = { -1, 0, 0, 1 };
	int lejos = pant.width > pant.height ? pant.width : pant.height;
	for (int k = 0; k < 4; k++) {
		int l = (lado + k) % 4;
		for (int paso = 8; paso <= lejos; paso += 8) {
			struct wlr_box p = c;
			p.x += dx[l] * paso;
			p.y += dy[l] * paso;
			if (p.x + p.width <= pant.x || p.x >= pant.x + pant.width
					|| p.y + p.height <= pant.y || p.y >= pant.y + pant.height) {
				break;
			}
			if (asoma(p, encima, n, pant)) {
				return p;
			}
		}
	}
	pixman_region32_t libre;
	region_visible(&libre, pant, encima, n, pant);
	int qx, qy;
	if (cabe_cuadro(&libre, &qx, &qy)) {
		/* el cuadrado libre dentro de la ventana, lo más cerca posible de donde iba */
		int x0 = qx + NEL_MODOS_ASOMA - c.width, y0 = qy + NEL_MODOS_ASOMA - c.height;
		c.x = c.x < x0 ? x0 : c.x > qx ? qx : c.x;
		c.y = c.y < y0 ? y0 : c.y > qy ? qy : c.y;
	} else {
		wlr_log(WLR_INFO, "nel-modos: no queda sitio para que asome otra ventana");
	}
	pixman_region32_fini(&libre);
	return c;
}

static void
ordenar_minis(void)
{
	/* de la más lejana (abajo) a la más cercana (arriba); todas por debajo de las ventanas reales */
	int n = M.minis.size / sizeof(struct mini);
	for (int o = 64; o >= 0; o--) {
		for (int i = 0; i < n; i++) {
			struct mini *m = &((struct mini *)M.minis.data)[i];
			if (m->orden == o) {
				wlr_scene_node_raise_to_top(&nel_copia_arbol(m->copia)->node);
			}
		}
	}
}

/* ---------------------------------------------------------------- animación (copias + atenuación) */
/*
 * Curva de los modos: cubic-bezier(0.4, 0, 0.2, 1) (la «estándar» de Material). La ease-out cúbica de
 * nel_interpolar arranca a 3× la velocidad media: en los cambios de modo (recorridos de cientos de px) el primer
 * fotograma saltaba ~180 px y luego se arrastraba. Esta acelera en el primer cuarto y frena igual de suave.
 */
static float
curva_modos(float x)
{
	return nel_curva_estandar(x);
}

/* coloca copias, opacidades y vuelos para el instante «t»; devuelve el avance lineal (≥1 = terminado) */
static float
avanzar(int64_t t)
{
	float lineal = M.dur > 0 ? (float)(t - M.t0) / M.dur : 1.0f;
	float p = curva_modos(lineal > 1.0f ? 1.0f : lineal);
	struct mini *m;
	wl_array_for_each(m, &M.minis) {
		m->ahora = (struct wlr_box){ mezcla(m->desde.x, m->hacia.x, p), mezcla(m->desde.y, m->hacia.y, p),
			mezcla(m->desde.width, m->hacia.width, p), mezcla(m->desde.height, m->hacia.height, p) };
		m->a_ahora = m->a_desde + (m->a_hacia - m->a_desde) * p;
		nel_copia_colocar(m->copia, m->ahora, m->a_ahora);
		/* a 0 se apaga: la opacidad no llega al desenfoque de la copia (se veía un recuadro gris) */
		wlr_scene_node_set_enabled(&nel_copia_arbol(m->copia)->node, m->a_ahora > 0.01f);
	}
	struct alfa_vista *a;
	wl_array_for_each(a, &M.alfas) {
		a->ahora = a->desde + (a->hacia - a->desde) * p;
	}
	struct vuelo *vu;
	wl_array_for_each(vu, &M.vuelos) {
		vu->ahora = (struct wlr_box){ mezcla(vu->desde.x, vu->hacia.x, p), mezcla(vu->desde.y, vu->hacia.y, p),
			mezcla(vu->desde.width, vu->hacia.width, p), mezcla(vu->desde.height, vu->hacia.height, p) };
		struct alfa_vista *av = alfa_de(vu->view, false);
		nel_copia_colocar(vu->copia, vu->ahora, (av ? av->ahora : 1.0f) / vu->a0);
	}
	pintar_alfas();
	return lineal;
}

/*
 * Justo antes de dibujar cada fotograma (output.c): todo se coloca para la hora de ESE fotograma. Con solo el
 * temporizador de 8 ms, cada fotograma (16,7 ms a 60 Hz) enseñaba un estado de 0 a 8 ms de antigüedad, distinta
 * cada vez: al principio de la curva (lo más rápido) eran saltos de hasta ~40 px y el movimiento temblaba.
 */
void
nel_modos_fotograma(void)
{
	if (M.animando && M.dur > 0) {
		avanzar(ahora_ms());
	}
}

static int
tick(void *data)
{
	(void)data;
	float lineal = avanzar(ahora_ms());
	struct mini *m;
	struct alfa_vista *a;
	if (lineal < 1.0f) {
		wl_event_source_timer_update(M.timer, 8);
		return 0;
	}
	/*
	 * Aterrizar: la copia deja paso a la real solo cuando la app ya ha dibujado su tamaño nuevo (si no, se veía
	 * un fotograma con el tamaño viejo y luego el salto). Como mucho ESPERA_MS después del final.
	 */
	bool tarde = ahora_ms() - M.t0 - M.dur > ESPERA_MS, espera = false;
	for (size_t i = 0; i < M.vuelos.size / sizeof(struct vuelo);) {
		struct vuelo *vu = &((struct vuelo *)M.vuelos.data)[i];
		if (tarde || real_lista(vu->view)) {
			if (getenv("NEL_WM_STATS")) {
				wlr_log(WLR_INFO, "nel-modos: aterriza %s tras %d ms%s",
					vu->view ? view_get_string_prop(vu->view, "app_id") : "?",
					(int)(ahora_ms() - M.t0 - M.dur), tarde ? " (sin esperar más)" : "");
			}
			vuelo_fin(vu, true);	/* pone la última en su hueco: no avanzar */
		} else {
			espera = true;
			i++;
		}
	}
	/* copias que volvían a su ventana: ya están en su sitio, se va la copia y se ve la real */
	bool vuelve = true;
	while (vuelve) {
		vuelve = false;
		wl_array_for_each(m, &M.minis) {
			if (m->volver && (tarde || real_lista(m->view))) {
				mini_quitar(m, true);
				vuelve = true;
				break;
			} else if (m->volver) {
				espera = true;
			}
		}
	}
	if (espera) {
		wl_event_source_timer_update(M.timer, 8);
		return 0;
	}
	M.animando = false;
	if (M.dur > 0 && getenv("NEL_WM_STATS")) {
		wlr_log(WLR_INFO, "nel-modos: animación de %d ms (pedidos %d)", (int)(ahora_ms() - M.t0), M.dur);
	}
	if (!M.minis.size && M.raiz) {
		wlr_scene_node_destroy(&M.raiz->node);
		M.raiz = NULL;
		M.ws = NULL;
	}
	/* las que han vuelto del todo a 1: sus piezas, como estaban */
	bool otra = true;
	while (otra) {
		otra = false;
		wl_array_for_each(a, &M.alfas) {
			if (a->hacia >= 1.0f) {
				soltar_alfa(a->view);
				otra = true;
				break;
			}
		}
	}
	return 0;
}

static void
animar(void)
{
	M.t0 = ahora_ms();
	M.dur = nel_anim_duracion(DUR_MS);	/* respects <animations> off/reduced */
	if (!M.minis.size && !M.vuelos.size && !M.alfas.size) {
		M.dur = 0;			/* nothing moves (Libre): one tick to tidy up, not 40 wakeups */
	}
	M.animando = true;
	wl_event_source_timer_update(M.timer, 1);
}

/* ---------------------------------------------------------------- geometría de las ventanas reales */
static bool
fuera_de_modo(struct view *view)
{
	return view->maximized != VIEW_AXIS_NONE || view->fullscreen
		|| view_contains_window_type(view, NET_WM_WINDOW_TYPE_DIALOG)
		|| view_is_always_on_top(view) || view->visible_on_all_workspaces
		|| view->nel_div.en;	/* «Dividir pantalla»: las repartidas, en pausa */
}

/* mueve/redimensiona la real para que su caja VISIBLE (con decoración) sea «caja» */
static void
real_a(struct view *view, struct wlr_box caja, bool respetar_min)
{
	if (view->nel_modo.libre) {
		return;			/* la ha colocado el usuario en este modo */
	}
	if (!view->nel_modo.guardada) {
		view->nel_modo.orig = view->pending;
		view->nel_modo.guardada = true;
	}
	struct border b = ssd_thickness(view);
	struct wlr_box g = { caja.x + b.left, caja.y + b.top,
		caja.width - b.left - b.right, caja.height - b.top - b.bottom };
	if (respetar_min) {
		struct view_size_hints h = view_get_size_hints(view);
		g.width = g.width < h.min_width ? h.min_width : g.width;
		g.height = g.height < h.min_height ? h.min_height : g.height;
	}
	if (g.width < 80 || g.height < 60) {
		return;
	}
	if (g.x != view->pending.x || g.y != view->pending.y || g.width != view->pending.width
			|| g.height != view->pending.height) {
		bool visible = view->scene_tree->node.enabled || vuelo_de(view);
		struct vuelo *ya = vuelo_de(view);
		struct wlr_box antes = ya ? ya->ahora : nel_anim_caja_visible(view, view->current);
		view_move_resize(view, g);
		/* arrastrando la línea de Mosaico, la ventana sigue al puntero (sin deslizarse) */
		if (visible && !mini_de(view) && !nel_reparto_arrastrando_mosaico()) {
			vuelo(view, antes, nel_anim_caja_visible(view, g));
		}
	}
}

/* centra la real en «zona»; solo se encoge si no cabe (nunca se agranda) */
static void
real_centrar(struct view *view, struct wlr_box zona)
{
	struct wlr_box r = nel_anim_caja_visible(view, view->pending);
	int w = r.width < zona.width ? r.width : zona.width;
	int h = r.height < zona.height ? r.height : zona.height;
	real_a(view, (struct wlr_box){ zona.x + (zona.width - w) / 2, zona.y + (zona.height - h) / 2, w, h }, true);
}

static void
devolver_geometria(struct view *view)
{
	if (view->nel_modo.guardada) {
		view->nel_modo.guardada = false;
		if (!fuera_de_modo(view) && view->mapped) {
			bool visible = view->scene_tree->node.enabled || vuelo_de(view);
			struct vuelo *ya = vuelo_de(view);
			struct wlr_box antes = ya ? ya->ahora : nel_anim_caja_visible(view, view->current);
			view_move_resize(view, view->nel_modo.orig);
			if (visible && !mini_de(view)) {
				vuelo(view, antes, nel_anim_caja_visible(view, view->nel_modo.orig));
			}
		}
	}
	view->nel_modo.libre = false;
}

/*
 * Atenuar (Manuel, 09-12): la activa GRANDE (hasta el 80 % × 86 % del área útil) y las demás detrás de ella en
 * escalera hacia la esquina inferior izquierda: copias translúcidas, cada una más pequeña que la de delante y
 * asomando PASO_ESCALERA px por la izquierda y por abajo de la anterior. Pulsar una la trae delante y la agranda
 * (la activa pasa a su sitio y se encoge: lo hace solo la animación de copias y vuelos).
 */
#define PASO_ESCALERA 60
#define ESCALERA_MAX 4
static void
colocar_atenuar(struct view **vs, int n, struct wlr_box z, struct wlr_box pant)
{
	const int P = PASO_ESCALERA;
	int detras = n - 1 < ESCALERA_MAX ? n - 1 : ESCALERA_MAX;
	int hueco = detras * P;
	struct wlr_box zona = { z.x + hueco, z.y, z.width - hueco, z.height - hueco };
	/* Manuel 13-12: la forma Nel de abrir (<nel><open ratio>), algo más grande: menos alargada que el 80 × 86 % */
	int h = (int)(z.height * 0.78f), w = (int)(h * rc.nel_open_ratio);
	w = w < zona.width ? w : zona.width;
	h = h < zona.height ? h : zona.height;
	real_a(vs[0], (struct wlr_box){ zona.x + (zona.width - w) / 2, zona.y + (zona.height - h) / 2, w, h }, true);
	struct wlr_box cajas[ESCALERA_MAX + 1];
	cajas[0] = nel_anim_caja_visible(vs[0], vs[0]->pending);
	struct wlr_box act = cajas[0];
	float bw, bh;		/* la caja en la que cabe cada una: la de delante × 0,88 */
	static const float alfa[ESCALERA_MAX] = { 0.55f, 0.46f, 0.38f, 0.30f };
	for (int i = 1; i <= detras; i++) {
		struct wlr_box r = nel_anim_caja_visible(vs[i], vs[i]->current);
		bw = cajas[i - 1].width * 0.88f;	/* más estrecha Y más baja que la de delante */
		bh = cajas[i - 1].height * 0.88f;
		float s = 0.5f;
		if (r.width > 0 && r.height > 0) {
			float sw = bw / r.width, sh = bh / r.height;
			s = sw < sh ? sw : sh;
			s = s > 1.0f ? 1.0f : s;	/* nunca más grande que la real */
		}
		struct wlr_box c = caja_escala(vs[i], 0, 0, s);
		/* su esquina inferior izquierda, P px más fuera que la de la anterior */
		c.x = act.x - i * P;
		c.y = act.y + act.height + i * P - c.height;
		c.x = c.x < pant.x ? pant.x : c.x;
		c.y = c.y + c.height > pant.y + pant.height ? pant.y + pant.height - c.height : c.y;
		c = asegurar_asoma(c, IZQUIERDA, cajas, i, pant);
		cajas[i] = c;
		mini_poner(vs[i], c, alfa[i - 1], i);
	}
	/* las más antiguas no se ven (se llega a ellas con la barra o Super+Tab) */
	for (int i = detras + 1; i < n; i++) {
		mini_poner(vs[i], caja_escala(vs[i], act.x - detras * P, act.y + act.height, 0.3f), 0.0f, 9);
	}
}

/*
 * Mosaico: la activa en la parte grande (real) y las demás en una columna PEGADA a ella, cada una entera en su
 * hueco (Manuel 09-12: antes las apps con tamaño mínimo grande —Firefox, Ajustes— se salían por la derecha y por
 * abajo). La columna se ensancha hasta lo que pidan sus apps (como mucho la mitad); la que aun así no cabe en su
 * hueco se ve entera reducida (copia, pegada a la izquierda del hueco); pulsarla la hace la activa.
 */
static void
colocar_mosaico(struct view **vs, int n, struct wlr_box z, struct output *out)
{
	if (n == 1) {
		nel_reparto_mosaico_fin(M.server->workspaces.current);
		real_centrar(vs[0], z);
		return;
	}
	/*
	 * Los huecos, la línea arrastrable y los mínimos son los de «Dividir pantalla» (nel-reparto.c, el mismo
	 * código): la activa grande y las demás en una columna pegada. Aquí solo se colocan: reales si caben enteras
	 * en su hueco; si no, la copia a escala dentro del hueco (pulsarla = activa).
	 */
	struct wlr_box huecos[64];
	bool cabe[64];
	int m = nel_reparto_mosaico(M.server->workspaces.current, out, vs, n, huecos, cabe);
	for (int i = 0; i < m; i++) {
		if (cabe[i]) {
			real_a(vs[i], huecos[i], true);
			continue;		/* si era una copia, vuelve a su ventana (la marca «volver» de arriba) */
		}
		struct wlr_box r = nel_anim_caja_visible(vs[i], vs[i]->current);
		float s = 0.3f;
		if (r.width > 0 && r.height > 0) {
			float sw = (float)huecos[i].width / r.width, sh = (float)huecos[i].height / r.height;
			s = sw < sh ? sw : sh;
			s = s > 1.0f ? 1.0f : s;
		}
		struct wlr_box c = caja_escala(vs[i], huecos[i].x, 0, s);
		c.y = huecos[i].y + (huecos[i].height - c.height) / 2;
		mini_poner(vs[i], c, 1.0f, i);
	}
}

/* NEL_WM_STATS: cajas finales de delante a detrás (el banco comprueba con ellas lo que asoma) */
static void
registrar_cajas(struct view **vs, int n)
{
	char txt[4096];
	int k = snprintf(txt, sizeof(txt), "nel-modos-cajas: %s", nel_areas_modo());
	struct wlr_box a = nel_anim_caja_visible(vs[0], vs[0]->pending);
	k += snprintf(txt + k, sizeof(txt) - k, " %s=%d,%d,%dx%d", view_get_string_prop(vs[0], "app_id"),
		a.x, a.y, a.width, a.height);
	for (int o = 1; o < 64 && k < (int)sizeof(txt) - 128; o++) {
		for (int i = 1; i < n; i++) {
			struct mini *m = mini_de(vs[i]);
			struct wlr_box c;
			if (es("mosaico") && i == o && (!m || m->volver)) {
				c = nel_anim_caja_visible(vs[i], vs[i]->pending);	/* real en su hueco */
			} else if (!m || m->volver || m->orden != o || m->a_hacia <= 0.0f) {
				continue;
			} else {
				c = m->hacia;
			}
			k += snprintf(txt + k, sizeof(txt) - k, " %s=%d,%d,%dx%d",
				view_get_string_prop(vs[i], "app_id"), c.x, c.y, c.width, c.height);
		}
	}
	wlr_log(WLR_INFO, "%s", txt);
}

/* ---------------------------------------------------------------- colocar según el modo */
static void
colocar(void *data)
{
	(void)data;
	M.idle = NULL;
	struct server *server = M.server;
	if (M.pausado) {
		return;
	}
	const char *modo = nel_areas_modo();
	bool cambio_modo = M.modo != modo;
	struct view *v;
	if (cambio_modo) {
		/* al cambiar de modo, cada ventana vuelve a su sitio de antes (y deja de estar «libre») */
		wl_list_for_each(v, &server->views, link) {
			devolver_geometria(v);
		}
		M.modo = modo;
	}
	struct workspace *ws = server->workspaces.current;
	if (M.ws != ws && M.ws) {
		/* otra área: fuera las copias de la de antes, sin animar */
		quitar_minis(true);
		vuelos_fin(true);
	} else if (es("libre") || es("mosaico")) {
		/* modo sin copias: cada copia vuelve a su ventana (y al terminar se ve la real) */
		struct mini *mv;
		wl_array_for_each(mv, &M.minis) {
			mv->volver = true;
		}
	}
	if (!M.raiz && (es("atenuar") || es("mosaico") || es("escenario") || es("bordes") || es("profundidad"))) {
		M.raiz = wlr_scene_tree_create(ws->tree);
		wlr_scene_node_lower_to_bottom(&M.raiz->node);
		M.ws = ws;
	}

	/* ventanas que entran en la distribución, de la más reciente a la más antigua */
	struct view *vs[64];
	int n = 0;
	wl_list_for_each(v, &server->views, link) {
		if (v->workspace == ws && v->mapped && !v->minimized && !fuera_de_modo(v) && n < 64) {
			vs[n++] = v;
		}
	}
	struct view *activa = server->active_view;
	bool activa_dentro = false;
	for (int i = 0; i < n; i++) {
		if (vs[i] == activa) {
			activa_dentro = true;
			/* la activa primero */
			for (int k = i; k > 0; k--) {
				vs[k] = vs[k - 1];
			}
			vs[0] = activa;
			break;
		}
	}
	/*
	 * «Dividir pantalla»: trabajando en una repartida (el modo se pausa en ellas), las flotantes del modo no son la
	 * activa: se quedan donde están y, en Atenuar, tenues como las demás de detrás
	 */
	bool en_reparto = server->active_view && server->active_view->workspace == ws
		&& server->active_view->nel_div.en;
	if (en_reparto) {
		activa = server->active_view;
	} else if (!activa_dentro && n) {
		activa = vs[0];
	}
	/* «Dividir pantalla» activo en esta área: Mosaico se suspende (las nuevas flotan) */
	if (es("mosaico") && nel_reparto_activo(ws)) {
		n = 0;
	}
	/* el reparto de Mosaico (huecos y línea), solo mientras Mosaico coloca algo en esta área */
	if (!es("mosaico")) {
		nel_reparto_mosaico_fin(NULL);
	} else if (n < 2) {
		nel_reparto_mosaico_fin(ws);
	}

	/* zona útil (sin barras) de la salida de la activa */
	struct output *out = activa && activa->output ? activa->output : output_nearest_to_cursor(server);
	struct wlr_box z = out ? output_usable_area_in_layout_coords(out) : (struct wlr_box){ 0, 0, 1280, 720 };
	z.x += MARGEN; z.y += MARGEN; z.width -= 2 * MARGEN; z.height -= 2 * MARGEN;

	struct mini *m;
	wl_array_for_each(m, &M.minis) {
		m->usada = false;
	}

	/* Atenuar: la activa a 1; las demás de esta área, translúcidas */
	struct alfa_vista *a;
	wl_array_for_each(a, &M.alfas) {
		a->desde = a->ahora;
		a->hacia = 1.0f;
	}
	if (es("atenuar")) {
		/* todas las de esta área menos la activa: también maximizadas o a pantalla completa (no se mueven) */
		wl_list_for_each(v, &server->views, link) {
			if (v->workspace != ws || !v->mapped || v->minimized || v == activa
					|| v == server->active_view || view_is_always_on_top(v)
					|| view_contains_window_type(v, NET_WM_WINDOW_TYPE_DIALOG)
					|| (!fuera_de_modo(v) && !en_reparto) || v->nel_div.en) {
				continue;		/* las del modo van como copias en la escalera */
			}
			a = alfa_de(v, true);
			if (a) {
				recoger_piezas(v, &v->scene_tree->node, a->ahora);
				a->desde = a->ahora;
				a->hacia = ALFA_ATENUAR;
			}
		}
	}

	if (en_reparto) {
		n = 0;			/* nada que colocar: ya están tenues (Atenuar) o tal cual */
	}
	if (n && es("atenuar")) {
		colocar_atenuar(vs, n, z, out ? output_usable_area_in_layout_coords(out) : z);
	} else if (n && es("mosaico")) {
		colocar_mosaico(vs, n, z, out);
	} else if (n && es("escenario")) {
		/*
		 * Side column sized by how many windows it holds (Manuel, 05-12): 1–2 → up to 480 px wide and
		 * 320 high, 3 → 420/300, 4 or more → 360/270 (more does not fit in height on 1080 px). Never more
		 * than 30 % of the width. The active window starts 24 px after the column (real_centrar keeps it
		 * inside, narrowing it only if it does not fit), so they never overlap.
		 */
		int otros = n - 1, hueco = 10;
		int ancho_max = otros <= 2 ? 480 : otros == 3 ? 420 : 360;
		int alto_max = otros <= 2 ? 320 : otros == 3 ? 300 : 270;
		int col = 0;
		if (otros > 0) {
			col = (int)(z.width * 0.30f);
			col = col < ancho_max ? col : ancho_max;
		}
		real_centrar(vs[0], (struct wlr_box){ z.x + col + 24, z.y, z.width - col - 24, z.height });
		struct wlr_box pant = out ? output_usable_area_in_layout_coords(out) : z;
		struct wlr_box cajas[64];
		cajas[0] = nel_anim_caja_visible(vs[0], vs[0]->pending);
		int hh = otros ? (z.height - (otros - 1) * hueco) / otros : 0;
		hh = hh > alto_max ? alto_max : hh;
		for (int i = 1; i < n; i++) {
			struct wlr_box r = nel_anim_caja_visible(vs[i], vs[i]->current);
			float s = r.width > 0 && r.height > 0 ? (float)col / r.width : 0.2f;
			float s2 = r.height > 0 ? (float)hh / r.height : s;
			s = s < s2 ? s : s2;
			struct wlr_box c = caja_escala(vs[i], z.x, 0, s);
			c.y = z.y + (i - 1) * (hh + hueco) + (hh - c.height) / 2;
			c.x = z.x + (col - c.width) / 2;
			cajas[i] = c = asegurar_asoma(c, ABAJO, cajas, i, pant);
			mini_poner(vs[i], c, 0.96f, i);
		}
	} else if (n && es("bordes")) {
		real_centrar(vs[0], (struct wlr_box){ z.x + (int)(z.width * 0.14f), z.y, (int)(z.width * 0.72f), z.height });
		static const float alto[3] = { 0.06f, 0.5f, 0.28f };
		struct wlr_box cajas[64];
		cajas[0] = nel_anim_caja_visible(vs[0], vs[0]->pending);
		for (int i = 1; i < n; i++) {
			struct wlr_box r = nel_anim_caja_visible(vs[i], vs[i]->current);
			float s = r.height > 0 ? (z.height * 0.42f) / r.height : 0.4f;
			s = s > 0.55f ? 0.55f : s;
			struct wlr_box c = caja_escala(vs[i], 0, 0, s);
			int tira = 64, asoma = vs[i] == M.asomada ? (int)(c.width * 0.55f) : 0;
			bool izq = (i - 1) % 2 == 0;
			struct wlr_box pant = out ? output_usable_area_in_layout_coords(out) : z;
			c.x = izq ? pant.x - c.width + tira + asoma : pant.x + pant.width - tira - asoma;
			c.y = z.y + (int)(alto[(i - 1) % 3] * (z.height - c.height));
			/* la que asoma al pasar el puntero no se corrige (se ve entera); las demás, al menos la tira */
			if (vs[i] != M.asomada) {
				c = asegurar_asoma(c, ABAJO, cajas, i, pant);
			}
			cajas[i] = c;
			mini_poner(vs[i], c, 1.0f, i);
		}
	} else if (n && es("profundidad")) {
		/*
		 * La activa delante y las de detrás (hasta 4) en pila hacia arriba: cada una sube NEL_MODOS_ASOMA
		 * px más que la anterior desde el borde de arriba de la activa (no desde su centro: así asoman igual
		 * aunque sean más pequeñas), con el abanico a los lados. La activa baja lo justo para dejar ese hueco.
		 */
		static const int abanico[4] = { 0, 0, 0, 0 };	/* Manuel 09-12: centradas, sin abanico */
		const int A = PASO_ESCALERA;	/* Manuel 09-12: más borde para pulsarlas */
		int detras = n - 1 < 4 ? n - 1 : 4;
		int arriba = detras * A + 16;
		arriba = arriba > 34 + (int)(z.height * 0.14f) ? arriba : 34 + (int)(z.height * 0.14f);
		int alto = (int)(z.height * 0.72f);
		alto = alto < z.height - arriba ? alto : z.height - arriba;
		/* Manuel 13-12: con la forma Nel de abrir (alto × <nel><open ratio>), como mucho el 70 % del ancho */
		int ancho = (int)(alto * rc.nel_open_ratio);
		ancho = ancho < (int)(z.width * 0.7f) ? ancho : (int)(z.width * 0.7f);
		struct wlr_box zona = { z.x + (z.width - ancho) / 2, z.y + arriba, ancho, alto };
		real_a(vs[0], zona, true);	/* Manuel 09-12: grande, para que las de detrás también lo sean */
		struct wlr_box pant = out ? output_usable_area_in_layout_coords(out) : z;
		struct wlr_box cajas[5];
		cajas[0] = nel_anim_caja_visible(vs[0], vs[0]->pending);
		struct wlr_box act = cajas[0];
		/* cada una cabe en la de delante × 0,88 (Manuel 09-12: siempre más pequeña que la anterior) */
		float bw, bh;
		for (int i = 1; i <= detras; i++) {
			struct wlr_box r = nel_anim_caja_visible(vs[i], vs[i]->current);
			bw = cajas[i - 1].width * 0.88f;	/* más estrecha Y más baja que la de delante */
			bh = cajas[i - 1].height * 0.88f;
			float s = 0.5f;
			if (r.width > 0 && r.height > 0) {
				float sw = bw / r.width, sh = bh / r.height;
				s = sw < sh ? sw : sh;
				s = s > 1.0f ? 1.0f : s;	/* nunca más grande que la real */
			}
			struct wlr_box c = caja_escala(vs[i], 0, 0, s);
			c.x = act.x + (act.width - c.width) / 2 + abanico[i % 4];
			c.y = act.y - i * A;
			c.x = c.x < z.x ? z.x : c.x + c.width > z.x + z.width ? z.x + z.width - c.width : c.x;
			c.y = c.y < z.y ? z.y : c.y;
			c = asegurar_asoma(c, ARRIBA, cajas, i, pant);
			cajas[i] = c;
			float alfa = 1.0f - 0.14f * i;
			mini_poner(vs[i], c, alfa < 0.35f ? 0.35f : alfa, i);
		}
		/* las más antiguas no se ven (se llega a ellas con la barra o Super+Tab) */
		for (int i = 5; i < n; i++) {
			mini_poner(vs[i], caja_escala(vs[i], z.x + z.width / 2, z.y, 0.3f), 0.0f, 9);
		}
	}

	/* la activa (y lo que está fuera del modo) se ve siempre como ventana real */
	if (activa) {
		struct mini *ma = mini_de(activa);
		if (ma && !ma->volver) {
			struct wlr_box desde = ma->ahora;
			mini_quitar(ma, false);
			vuelo(activa, desde, nel_anim_caja_visible(activa, activa->pending));
		}
		if (!vuelo_de(activa) && !mini_de(activa)) {
			mostrar_real(activa, true);
		}
	}
	/* copias que vuelven: hacia la caja (ya colocada) de su ventana */
	wl_array_for_each(m, &M.minis) {
		if (m->volver && m->view) {
			m->desde = m->ahora;
			m->a_desde = m->a_ahora;
			m->hacia = nel_anim_caja_visible(m->view, m->view->pending);
			m->a_hacia = 1.0f;
			m->usada = true;
		}
	}
	/* copias que ya no hacen falta (cerrada, minimizada…) */
	bool otra = true;
	while (otra) {
		otra = false;
		wl_array_for_each(m, &M.minis) {
			if (!m->usada) {
				mini_quitar(m, true);
				otra = true;
				break;
			}
		}
	}
	ordenar_minis();
	if (getenv("NEL_WM_STATS") && n && !es("libre")) {
		registrar_cajas(vs, n);
	}
	animar();
}

void
nel_modos_cambio(struct server *server)
{
	if (!M.server) {
		return;
	}
	if (!M.idle) {
		M.idle = wl_event_loop_add_idle(server->wl_event_loop, colocar, NULL);
	}
}

/* ---------------------------------------------------------------- entrada */
static struct mini *
mini_en(double x, double y)
{
	struct mini *mejor = NULL;
	struct mini *m;
	wl_array_for_each(m, &M.minis) {
		if (m->a_ahora > 0.05f && x >= m->ahora.x && x < m->ahora.x + m->ahora.width
				&& y >= m->ahora.y && y < m->ahora.y + m->ahora.height
				&& (!mejor || m->orden < mejor->orden)) {
			mejor = m;
		}
	}
	return mejor;
}

bool
nel_modos_boton(struct server *server, uint32_t boton, bool pulsado)
{
	if (!pulsado) {
		bool c = M.consumir_soltar;
		M.consumir_soltar = false;
		return c;
	}
	if (M.pausado || boton != BTN_LEFT || !M.minis.size) {
		return false;
	}
	/* una ventana real encima (la activa) manda: solo se activan copias que no estén tapadas */
	double x = server->seat.cursor->x, y = server->seat.cursor->y;
	struct mini *m = mini_en(x, y);
	if (!m) {
		return false;
	}
	struct view *activa = server->active_view;
	if (activa && activa->scene_tree->node.enabled) {
		struct wlr_box r = nel_anim_caja_visible(activa, activa->current);
		if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) {
			return false;
		}
	}
	struct view *view = m->view;
	desktop_focus_view(view, /* raise */ true);
	M.consumir_soltar = true;
	return true;
}

void
nel_modos_movimiento(struct server *server)
{
	if (M.pausado || !es("bordes") || !M.minis.size) {
		return;
	}
	struct mini *m = mini_en(server->seat.cursor->x, server->seat.cursor->y);
	struct view *v = m ? m->view : NULL;
	if (v != M.asomada) {
		M.asomada = v;
		nel_modos_cambio(server);
	}
}

/* ---------------------------------------------------------------- otros módulos */
void
nel_modos_pausar(bool pausar)
{
	if (!M.server || M.pausado == pausar) {
		return;
	}
	M.pausado = pausar;
	if (pausar) {
		/* la vista de áreas/ventanas copia las ventanas reales: que se vean todas, sin atenuar */
		quitar_minis(true);
		vuelos_fin(true);
		while (M.alfas.size) {
			soltar_alfa(((struct alfa_vista *)M.alfas.data)->view);
		}
	} else {
		nel_modos_cambio(M.server);
	}
}

void
nel_modos_reparar(void)
{
	if (!M.server) {
		return;
	}
	quitar_minis(true);
	vuelos_fin(true);
	while (M.alfas.size) {
		soltar_alfa(((struct alfa_vista *)M.alfas.data)->view);
	}
	M.pausado = false;
	nel_modos_cambio(M.server);
}

void
nel_modos_arrastrada(struct view *view)
{
	/* el usuario ha movido la activa en un modo que coloca ventanas: se queda donde la deja */
	if (M.server && !es("libre") && view == M.server->active_view) {
		view->nel_modo.libre = true;
	}
}

void
nel_modos_retocar(struct view *view)
{
	if (!M.server || !M.alfas.size) {
		return;
	}
	struct alfa_vista *a = alfa_de(view, false);
	if (!a || !view->scene_tree) {
		return;
	}
	recoger_piezas(view, &view->scene_tree->node, a->ahora);
	/* las sombras las repinta ssd-shadow.c con su color de siempre: otra vez atenuadas */
	struct pieza *p;
	wl_list_for_each(p, &M.piezas, link) {
		if (p->view == view && p->node->type == WLR_SCENE_NODE_SHADOW) {
			pieza_aplicar(p, a->ahora);
		}
	}
}

void
nel_modos_recarga(bool antes)
{
	if (!M.server) {
		return;
	}
	if (antes) {
		/* el tema puede cambiar colores: piezas como estaban (las atenuadas siguen en M.alfas) */
		struct pieza *p, *tmp;
		wl_list_for_each_safe(p, tmp, &M.piezas, link) {
			pieza_aplicar(p, 1.0f);
			wl_list_remove(&p->destroy.link);
			wl_list_remove(&p->link);
			free(p);
		}
		return;
	}
	struct alfa_vista *a;
	wl_array_for_each(a, &M.alfas) {
		recoger_piezas(a->view, &a->view->scene_tree->node, a->ahora);
	}
	nel_modos_cambio(M.server);
}

void
nel_modos_view_destroy(struct view *view)
{
	if (!M.server) {
		return;
	}
	struct mini *m = mini_de(view);
	if (m) {
		m->view = NULL;
		mini_quitar(m, false);
	}
	struct vuelo *vu = vuelo_de(view);
	if (vu) {
		vu->view = NULL;
		vuelo_fin(vu, false);
	}
	soltar_alfa(view);
	if (M.asomada == view) {
		M.asomada = NULL;
	}
}

void
nel_modos_init(struct server *server)
{
	M.server = server;
	wl_array_init(&M.minis);
	wl_array_init(&M.alfas);
	wl_array_init(&M.vuelos);
	wl_list_init(&M.piezas);
	M.modo = nel_areas_modo();
	M.timer = wl_event_loop_add_timer(server->wl_event_loop, tick, NULL);
}
