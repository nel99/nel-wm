// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: «Dividir pantalla» (encargo referencias/PROMPT_CODE_dividir_pantalla.md, demo nel-dividir-demo.html).
 *
 * Reparte las ventanas normales, visibles y no minimizadas del escritorio actual (en la pantalla del puntero)
 * en 2, 3 o 4 huecos del área útil, con 10 px de margen y 10 px entre ellas. En el centro de cada hueco hay
 * un asa negra (cápsula de 5 × 54 px que crece a 7 × 90 al pasar el puntero; responde en 22 px) que se arrastra
 * para cambiar la proporción en vivo (22 %…78 %, y nunca bajo el tamaño mínimo de las apps). Doble pulsación
 * sobre una línea: con 2 o 3 gira la división; con 4 vuelve a 50/50.
 *
 * Cada escritorio guarda su propio reparto (struct division). Las repartidas se quedan debajo de las flotantes
 * (nel_reparto_subida) y las asas justo encima de ellas: una ventana flotante tapa las asas. Cada repartida
 * guarda su geometría de antes (view->nel_div) y la recupera al deshacer; las que el botón minimizó porque
 * sobraban vuelven también. Cerrar, minimizar, maximizar, poner a pantalla completa, mandar a otro escritorio o
 * arrastrar una repartida la saca del reparto (si queda una, se deshace).
 *
 * La geometría (slot) es la de la demo; la usarán también los modos (Mosaico) en la fase 4.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <linux/input-event-codes.h>
#include <scenefx/types/fx/clipped_region.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/util/log.h>
#include <wlr/types/wlr_output_layout.h>
#include "config/rcxml.h"
#include "nel-barra.h"
#include "nel-bloqueo.h"
#include "desktop-entry.h"
#include "input/cursor.h"
#include "labwc.h"
#include "nel-anim.h"
#include "nel-areas.h"
#include "nel-modos.h"
#include "nel-reparto.h"
#include "ssd.h"
#include "view.h"
#include "workspaces.h"

#define G 10			/* hueco entre ventanas */
#define MARGEN 10		/* margen dentro del área útil */
#define ZONA G			/* con el ratón, la línea responde solo en el hueco: si entraba en las ventanas tapaba sus barras de desplazamiento */
#define ZONA_DEDO 44		/* con el dedo, más ancha (y el punto central, más grande) */
#define LIM_MIN 0.22f
#define LIM_MAX 0.78f
#define CRECE_MS 260
#define DOBLE_MS 400
#define MAX_DIV 32
#define MAX_HUECOS 16		/* Mosaico: la grande + una columna de hasta 15 */
#define RX_MOSAICO 0.66f	/* Mosaico: la grande, 66 % del ancho (como siempre) */

struct division {
	struct workspace *ws;
	struct output *out;
	int n;				/* 0 = sin dividir (en Mosaico, cuántos huecos) */
	bool mosaico;			/* el reparto del modo Mosaico: la grande + una columna (lo coloca nel-modos) */
	bool vert;			/* 2 o 3: la principal es horizontal (una arriba y otra abajo) */
	float rx, ry;			/* proporciones de la línea principal y de la segunda */
	struct view *v[MAX_HUECOS];	/* ventana de cada hueco (NULL = se cerró) */
	struct wlr_scene_tree *arbol;	/* asas, justo encima de las repartidas */
	struct wlr_scene_rect *asa[2];	/* 0 = principal, 1 = segunda (3 y 4) */
	struct wlr_scene_rect *punto_borde, *punto;	/* 4: punto central */
	struct wlr_box zona;		/* la última zona usada (si cambia, se recoloca) */
};

/* una línea del reparto: dónde responde y dónde va su asa */
struct linea {
	bool existe;
	bool vertical;			/* la línea va de arriba abajo (separa izquierda y derecha) */
	struct wlr_box zona;		/* lo que responde al puntero */
	int cx, cy;			/* centro del asa */
};

static struct {
	struct server *server;
	struct division d[MAX_DIV];
	struct wl_event_source *idle, *timer_asa, *timer_arr, *timer_modos;
	/* asa bajo el puntero (k: 0, 1 o 2 = punto) y su crecimiento animado */
	struct division *sobre_d;
	int sobre;
	float crece;			/* 0 = reposo, 1 = grande */
	float crece_desde, crece_hacia;
	int64_t t_crece;
	/* arrastre de un asa */
	struct division *arr_d;
	int arr;
	bool arr_movido, consumir_soltar, aplicar_pendiente;
	double arr_x0, arr_y0;
	uint32_t ult_msec;
	struct division *ult_d;
	int ult_k;
	/* arrastrar una ventana sobre el reparto: hueco de destino (contorno negro de 3 px) */
	struct division *dest_d;
	int dest_i;
	struct wlr_scene_rect *marco;
	struct view *enfocar;		/* la que pasa a flotar: foco en cuanto acabe el arrastre */
	bool dedo;			/* un dedo tocó una línea: su zona ancha hasta soltar */
	struct wl_event_source *idle_foco;
	char aviso[320];
	int aviso_n;
} R;

static int64_t
ahora_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static float
clampf(float v, float lo, float hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static void
avisar(const char *texto)
{
	snprintf(R.aviso, sizeof(R.aviso), "%s", texto);
	R.aviso_n++;
	wlr_log(WLR_INFO, "nel-reparto: aviso «%s»", texto);
	nel_areas_cambio(R.server);
}

static int
modos_otra_vez(void *data)
{
	(void)data;
	nel_modos_cambio(R.server);
	return 0;
}

/* ---------------------------------------------------------------- repartos */
/* reparto de un escritorio en una pantalla (con una pantalla externa, cada una el suyo); out NULL = el primero */
static struct division *
div_de(struct workspace *ws, struct output *out, bool crear)
{
	struct division *libre = NULL;
	for (int i = 0; i < MAX_DIV; i++) {
		if (R.d[i].ws == ws && (!out || R.d[i].out == out)) {
			return &R.d[i];
		}
		if (!libre && !R.d[i].ws) {
			libre = &R.d[i];
		}
	}
	if (!crear || !libre) {
		return NULL;
	}
	memset(libre, 0, sizeof(*libre));
	libre->ws = ws;
	libre->out = out;
	return libre;
}

/* el reparto en el que está una ventana (o NULL) */
static struct division *
div_con(struct view *view)
{
	for (int k = 0; view && k < MAX_DIV; k++) {
		for (int i = 0; R.d[k].ws && i < R.d[k].n; i++) {
			if (R.d[k].v[i] == view) {
				return &R.d[k];
			}
		}
	}
	return NULL;
}

/* el reparto del escritorio actual en la pantalla del puntero */
static struct division *
div_aqui(struct server *server, bool crear)
{
	struct output *out = output_nearest_to_cursor(server);
	return out ? div_de(server->workspaces.current, out, crear) : NULL;
}

bool
nel_reparto_activo(struct workspace *ws)
{
	for (int k = 0; k < MAX_DIV; k++) {
		if (R.d[k].ws == ws && R.d[k].n && !R.d[k].mosaico) {
			return true;	/* en alguna pantalla (Mosaico se suspende en todo el escritorio) */
		}
	}
	return false;
}

static bool
salida_existe(struct output *out)
{
	struct output *o;
	wl_list_for_each(o, &R.server->outputs, link) {
		if (o == out) {
			return output_is_usable(o);
		}
	}
	return false;
}

static bool
area_existe(struct workspace *ws)
{
	struct workspace *w;
	wl_list_for_each(w, &R.server->workspaces.all, link) {
		if (w == ws) {
			return true;
		}
	}
	return false;
}

static struct wlr_box
zona_de(struct division *d)
{
	struct wlr_box z = output_usable_area_in_layout_coords(d->out);
	if (!d->mosaico) {
		/* la barra de abajo se oculta con la pantalla dividida (como con una maximizada): repartir ya sin ella */
		struct wlr_box o;
		wlr_output_layout_get_box(R.server->output_layout, d->out->wlr_output, &o);
		int abajo = z.y + z.height + nel_barra_reserva_auto(d->out);
		z.height = (abajo < o.y + o.height ? abajo : o.y + o.height) - z.y;
	}
	z.x += MARGEN;
	z.y += MARGEN;
	z.width -= 2 * MARGEN;
	z.height -= 2 * MARGEN;
	return z;
}

/* caja VISIBLE (con decoración) del hueco i: la función slot() de la demo */
static struct wlr_box
slot(struct division *d, struct wlr_box z, int i)
{
	int x0 = z.x, y0 = z.y;
	float w = z.width - G, h = z.height - G;
	bool vert = (d->n == 2 || d->n == 3) && d->vert;
	struct wlr_box b;
	if (d->mosaico) {
		/* la grande a la izquierda y las demás en una columna, de alturas iguales (con 2 = mitad y mitad) */
		int l = (int)(w * d->rx), k = d->n - 1;
		if (i == 0) {
			return (struct wlr_box){ x0, y0, l, (int)h + G };
		}
		int hc = ((int)h + G - (k - 1) * G) / k;
		return (struct wlr_box){ x0 + l + G, y0 + (i - 1) * (hc + G), (int)w - l, hc };
	}
	if (d->n == 2) {
		if (vert) {
			int t = (int)(h * d->rx);
			b = i ? (struct wlr_box){ x0, y0 + t + G, (int)w + G, (int)h - t }
				: (struct wlr_box){ x0, y0, (int)w + G, t };
		} else {
			int l = (int)(w * d->rx);
			b = i ? (struct wlr_box){ x0 + l + G, y0, (int)w - l, (int)h + G }
				: (struct wlr_box){ x0, y0, l, (int)h + G };
		}
		return b;
	}
	if (d->n == 3) {
		if (vert) {
			int T = (int)(h * d->rx), lw = (int)(w * d->ry);
			return i == 0 ? (struct wlr_box){ x0, y0, (int)w + G, T }
				: i == 1 ? (struct wlr_box){ x0, y0 + T + G, lw, (int)h - T }
				: (struct wlr_box){ x0 + lw + G, y0 + T + G, (int)w - lw, (int)h - T };
		}
		int l = (int)(w * d->rx), t = (int)(h * d->ry);
		return i == 0 ? (struct wlr_box){ x0, y0, l, (int)h + G }
			: i == 1 ? (struct wlr_box){ x0 + l + G, y0, (int)w - l, t }
			: (struct wlr_box){ x0 + l + G, y0 + t + G, (int)w - l, (int)h - t };
	}
	int l = (int)(w * d->rx), t = (int)(h * d->ry), c = i % 2, r = i / 2;
	return (struct wlr_box){ c ? x0 + l + G : x0, r ? y0 + t + G : y0, c ? (int)w - l : l, r ? (int)h - t : t };
}

/* líneas: k = 0 principal, 1 segunda (3 y 4); el punto central (4) va en el cruce */
static struct linea
linea_de(struct division *d, struct wlr_box z, int k)
{
	struct linea L = { 0 };
	int x0 = z.x, y0 = z.y;
	float w = z.width - G, h = z.height - G;
	bool vert = (d->n == 2 || d->n == 3) && d->vert;
	if (k == 0) {
		L.existe = d->n >= 2;
		if (vert) {
			int y = y0 + (int)(h * d->rx) + G / 2;
			L.vertical = false;
			L.zona = (struct wlr_box){ x0, y - ZONA / 2, (int)w + G, ZONA };
			L.cx = x0 + ((int)w + G) / 2;
			L.cy = y;
		} else {
			int x = x0 + (int)(w * d->rx) + G / 2;
			L.vertical = true;
			L.zona = (struct wlr_box){ x - ZONA / 2, y0, ZONA, (int)h + G };
			L.cx = x;
			L.cy = y0 + ((int)h + G) / 2;
		}
		return L;
	}
	if (d->mosaico) {
		return L;		/* Mosaico: solo la línea entre la grande y la columna */
	}
	if (d->n == 3) {
		L.existe = true;
		if (vert) {
			int T = (int)(h * d->rx), x = x0 + (int)(w * d->ry) + G / 2;
			L.vertical = true;
			L.zona = (struct wlr_box){ x - ZONA / 2, y0 + T + G, ZONA, (int)h - T };
			L.cx = x;
			L.cy = y0 + T + G + ((int)h - T) / 2;
		} else {
			int l = (int)(w * d->rx), y = y0 + (int)(h * d->ry) + G / 2;
			L.vertical = false;
			L.zona = (struct wlr_box){ x0 + l + G, y - ZONA / 2, (int)w - l, ZONA };
			L.cx = x0 + l + G + ((int)w - l) / 2;
			L.cy = y;
		}
	} else if (d->n == 4) {
		int y = y0 + (int)(h * d->ry) + G / 2;
		L.existe = true;
		L.vertical = false;
		L.zona = (struct wlr_box){ x0, y - ZONA / 2, (int)w + G, ZONA };
		L.cx = x0 + ((int)w + G) / 2;
		L.cy = y;
	}
	return L;
}

/* tamaño mínimo VISIBLE (con decoración) */
static void
minimo_visible(struct view *view, int *w, int *h)
{
	struct border b = ssd_thickness(view);
	struct view_size_hints sh = view_get_size_hints(view);
	*w = (sh.min_width > 0 ? sh.min_width : 80) + b.left + b.right;
	*h = (sh.min_height > 0 ? sh.min_height : 60) + b.top + b.bottom;
}

/*
 * Límites de la proporción de una línea (eje 0 = rx, 1 = ry) para que ninguna ventana baje de su mínimo.
 * Devuelve false si ni siquiera en el mejor caso caben.
 */
static bool
limites(struct division *d, struct wlr_box z, int eje, float *lo, float *hi)
{
	float w = z.width - G, h = z.height - G;
	*lo = LIM_MIN;
	*hi = LIM_MAX;
	int mw[MAX_HUECOS] = { 0 }, mh[MAX_HUECOS] = { 0 };
	for (int i = 0; i < d->n; i++) {
		if (d->v[i]) {
			minimo_visible(d->v[i], &mw[i], &mh[i]);
		}
	}
	if (d->mosaico) {
		/*
		 * La grande, al menos la mitad y su mínimo; la columna se ensancha hasta el mínimo de las que caben de
		 * alto en su hueco (las que no, se ven como copia)
		 */
		int nb = 0;
		for (int i = 1; i < d->n; i++) {
			struct wlr_box c = slot(d, z, i);
			if (d->v[i] && mh[i] <= c.height && mw[i] > nb) {
				nb = mw[i];
			}
		}
		float l = (float)mw[0] / w, u = 1.0f - (float)nb / w;
		*lo = l > 0.5f ? l : 0.5f;
		*hi = u < *hi ? u : *hi;
		if (*hi < *lo) {
			*hi = *lo;	/* no cabe la columna a lo ancho: la grande manda */
		}
		return eje == 0;
	}
	bool vert = (d->n == 2 || d->n == 3) && d->vert;
	/* qué huecos quedan antes (a) y después (b) de la línea, y en qué dimensión */
	int a[2] = { -1, -1 }, b[2] = { -1, -1 };
	bool alto;			/* la línea reparte el alto */
	float total;
	if (d->n == 2) {
		a[0] = 0; b[0] = 1;
		alto = vert;
	} else if (d->n == 3) {
		if (eje == 0) {
			a[0] = 0; b[0] = 1; b[1] = 2;
			alto = vert;
		} else {
			a[0] = 1; b[0] = 2;
			alto = !vert;
		}
	} else {
		if (eje == 0) {
			a[0] = 0; a[1] = 2; b[0] = 1; b[1] = 3;
			alto = false;
		} else {
			a[0] = 0; a[1] = 1; b[0] = 2; b[1] = 3;
			alto = true;
		}
	}
	total = alto ? h : w;
	int na = 0, nb = 0;
	for (int k = 0; k < 2; k++) {
		if (a[k] >= 0) {
			int m = alto ? mh[a[k]] : mw[a[k]];
			na = m > na ? m : na;
		}
		if (b[k] >= 0) {
			int m = alto ? mh[b[k]] : mw[b[k]];
			nb = m > nb ? m : nb;
		}
	}
	float l = na / total, u = 1.0f - nb / total;
	*lo = l > *lo ? l : *lo;
	*hi = u < *hi ? u : *hi;
	return *lo <= *hi;
}

static void
ajustar_proporciones(struct division *d, struct wlr_box z)
{
	float lo, hi;
	if (limites(d, z, 0, &lo, &hi)) {
		d->rx = clampf(d->rx, lo, hi);
	}
	if (d->n >= 3 && limites(d, z, 1, &lo, &hi)) {
		d->ry = clampf(d->ry, lo, hi);
	}
}

/* con las proporciones ya ajustadas a los mínimos, ¿cada ventana cabe entera en su hueco (en los dos ejes)? */
static bool
cabe_todo(struct division *d, struct wlr_box z)
{
	float lo, hi;
	if (!limites(d, z, 0, &lo, &hi) || (d->n >= 3 && !limites(d, z, 1, &lo, &hi))) {
		return false;
	}
	struct division c = *d;
	ajustar_proporciones(&c, z);
	for (int i = 0; i < c.n; i++) {
		if (!c.v[i]) {
			continue;
		}
		int mw, mh;
		minimo_visible(c.v[i], &mw, &mh);
		struct wlr_box s = slot(&c, z, i);
		if (mw > s.width || mh > s.height) {
			return false;
		}
	}
	return true;
}

/* ---------------------------------------------------------------- asas */
static void
asa_poner(struct wlr_scene_rect *r, int cx, int cy, bool vertical, float c)
{
	int fino = 5 + (int)(2 * c + 0.5f), largo = 54 + (int)(36 * c + 0.5f);
	int w = vertical ? fino : largo, h = vertical ? largo : fino;
	wlr_scene_rect_set_size(r, w, h);
	wlr_scene_rect_set_corner_radius(r, fino / 2, CORNER_LOCATION_ALL);
	wlr_scene_node_set_position(&r->node, cx - w / 2, cy - h / 2);
}

static float
crece_de(struct division *d, int k)
{
	bool activa = (R.arr_d == d && (R.arr == k || R.arr == 2))
		|| (!R.arr_d && R.sobre_d == d && (R.sobre == k || R.sobre == 2));
	return activa ? R.crece : 0.0f;
}

static void
colocar_asas(struct division *d)
{
	if (!d->arbol) {
		return;
	}
	struct wlr_box z = d->zona;
	for (int k = 0; k < 2; k++) {
		struct linea L = linea_de(d, z, k);
		wlr_scene_node_set_enabled(&d->asa[k]->node, L.existe);
		if (L.existe) {
			asa_poner(d->asa[k], L.cx, L.cy, L.vertical, crece_de(d, k));
		}
	}
	bool punto = d->n == 4 && !d->mosaico;
	wlr_scene_node_set_enabled(&d->punto_borde->node, punto);
	wlr_scene_node_set_enabled(&d->punto->node, punto);
	if (punto) {
		struct linea a = linea_de(d, z, 0), b = linea_de(d, z, 1);
		float c = crece_de(d, 2);
		int r = 9 + (int)(3 * c + 0.5f), rb = r + 3;
		wlr_scene_rect_set_size(d->punto_borde, 2 * rb, 2 * rb);
		wlr_scene_rect_set_corner_radius(d->punto_borde, rb, CORNER_LOCATION_ALL);
		wlr_scene_node_set_position(&d->punto_borde->node, a.cx - rb, b.cy - rb);
		wlr_scene_rect_set_size(d->punto, 2 * r, 2 * r);
		wlr_scene_rect_set_corner_radius(d->punto, r, CORNER_LOCATION_ALL);
		wlr_scene_node_set_position(&d->punto->node, a.cx - r, b.cy - r);
	}
}

static void
crear_asas(struct division *d)
{
	if (d->arbol) {
		return;
	}
	/*
	 * Alpha 0.99, not 1: SceneFX 0.3 does not draw a fully opaque rect with rounded corners (it vanished in the
	 * bench). 0.99 looks the same.
	 */
	static const float negro[4] = { 0, 0, 0, 0.99f }, blanco[4] = { 0.99f, 0.99f, 0.99f, 0.99f };
	d->arbol = wlr_scene_tree_create(d->ws->tree);
	for (int k = 0; k < 2; k++) {
		d->asa[k] = wlr_scene_rect_create(d->arbol, 5, 54, negro);
	}
	d->punto_borde = wlr_scene_rect_create(d->arbol, 24, 24, blanco);
	d->punto = wlr_scene_rect_create(d->arbol, 18, 18, negro);
}

static void marcar_destino(struct division *d, int i);

static void
quitar_asas(struct division *d)
{
	if (R.dest_d == d) {
		marcar_destino(NULL, -1);
	}
	if (d->arbol) {
		wlr_scene_node_destroy(&d->arbol->node);
		d->arbol = NULL;
	}
	if (R.sobre_d == d) {
		R.sobre_d = NULL;
	}
	if (R.arr_d == d) {
		R.arr_d = NULL;
	}
}

/* Mosaico deja de usar el reparto de esta área (otro modo, «Dividir pantalla», una sola ventana…) */
static void
mosaico_fin(struct division *d)
{
	if (!d->mosaico) {
		return;
	}
	quitar_asas(d);
	memset(d->v, 0, sizeof(d->v));
	d->n = 0;
	d->mosaico = false;
}

/* el muelle del asa: se pasa un poco y vuelve (como la demo) */
static float
muelle(float t)
{
	const float c1 = 1.70158f, c3 = c1 + 1.0f;
	float u = t - 1.0f;
	return 1.0f + c3 * u * u * u + c1 * u * u;
}

static int
tick_asa(void *data)
{
	(void)data;
	int dur = nel_anim_duracion(CRECE_MS);
	float t = dur > 0 ? (float)(ahora_ms() - R.t_crece) / dur : 1.0f;
	t = clampf(t, 0.0f, 1.0f);
	/* el muelle se pasa y vuelve: con «Animaciones reducidas» (reducir movimiento), sin rebote */
	float p = R.crece_hacia > R.crece_desde && rc.nel_anim >= 2 ? muelle(t) : nel_interpolar(t);
	R.crece = R.crece_desde + (R.crece_hacia - R.crece_desde) * p;
	for (int i = 0; i < MAX_DIV; i++) {
		if (R.d[i].n) {
			colocar_asas(&R.d[i]);
		}
	}
	if (t < 1.0f) {
		wl_event_source_timer_update(R.timer_asa, 16);
	}
	return 0;
}

static void
crecer(bool grande)
{
	float hacia = grande ? 1.0f : 0.0f;
	if (R.crece_hacia == hacia) {
		return;
	}
	R.crece_desde = R.crece;
	R.crece_hacia = hacia;
	R.t_crece = ahora_ms();
	tick_asa(NULL);
}

/* ---------------------------------------------------------------- colocar ventanas */
static void
mover(struct view *v, struct wlr_box caja, bool animar)
{
	struct border b = ssd_thickness(v);
	struct wlr_box g = { caja.x + b.left, caja.y + b.top,
		caja.width - b.left - b.right, caja.height - b.top - b.bottom };
	if (g.width < 40 || g.height < 30 || wlr_box_equal(&g, &v->pending)) {
		return;
	}
	struct wlr_box antes = nel_anim_caja_visible(v, v->current);
	/* como si la hubiera movido el usuario: si no, al ocultarse o volver la barra labwc le devolvía la caja de
	 * antes del cambio (la de antes del reparto, o la del reparto al deshacer) */
	view_invalidate_last_layout_geometry(v);
	view_move_resize(v, g);
	if (animar) {
		nel_anim_view_maximize(v, antes);	/* se desliza con la curva y la duración de siempre */
	}
}

static void
aplicar(struct division *d, bool animar)
{
	if (!d->n) {
		return;
	}
	d->zona = zona_de(d);
	if (d->mosaico) {
		colocar_asas(d);
		nel_modos_cambio(R.server);	/* nel-modos coloca las de Mosaico (reales o copias) en sus huecos */
		return;
	}
	for (int i = 0; i < d->n; i++) {
		if (d->v[i]) {
			mover(d->v[i], slot(d, d->zona, i), animar);
		}
	}
	colocar_asas(d);
}

/* repartidas abajo del todo en su escritorio (las flotantes, encima) y las asas justo encima de ellas */
static void
apilar(struct division *d, struct view *preferida)
{
	if (!d->n || !d->arbol) {
		return;
	}
	if (d->mosaico) {
		/* Mosaico no cambia el apilado: las asas, encima de la más alta de sus ventanas */
		struct wlr_scene_node *nodo, *arriba = NULL;
		wl_list_for_each_reverse(nodo, &d->ws->tree->children, link) {
			for (int i = 0; i < d->n && !arriba; i++) {
				if (d->v[i] && d->v[i]->scene_tree && &d->v[i]->scene_tree->node == nodo) {
					arriba = nodo;
				}
			}
			if (arriba) {
				break;
			}
		}
		if (arriba && arriba != &d->arbol->node) {
			wlr_scene_node_place_above(&d->arbol->node, arriba);
		}
		return;
	}
	/* la que se baja la primera queda la de más arriba de las repartidas: la que se acaba de subir (o se arrastra) */
	struct view *arriba = NULL;
	if (preferida && preferida->nel_div.en && preferida->scene_tree) {
		wlr_scene_node_lower_to_bottom(&preferida->scene_tree->node);
		arriba = preferida;
	}
	for (int i = d->n - 1; i >= 0; i--) {
		if (d->v[i] && d->v[i] != preferida && d->v[i]->scene_tree) {
			wlr_scene_node_lower_to_bottom(&d->v[i]->scene_tree->node);
			if (!arriba) {
				arriba = d->v[i];
			}
		}
	}
	if (arriba) {
		wlr_scene_node_place_above(&d->arbol->node, &arriba->scene_tree->node);
	}
}

void
nel_reparto_subida(struct view *view)
{
	if (!R.server) {
		return;
	}
	struct view *root = view_get_root(view);
	struct division *d = div_con(root);
	if (d && (root->nel_div.en || (d->mosaico && d->n))) {
		apilar(d, root);
	}
}

/* ---------------------------------------------------------------- entrar y salir */
static bool
repartible(struct view *v, struct workspace *ws, struct output *out)
{
	return v->workspace == ws && v->mapped && !v->minimized && !v->fullscreen
		&& !v->visible_on_all_workspaces && !view_is_always_on_top(v)
		&& !view_contains_window_type(v, NET_WM_WINDOW_TYPE_DIALOG)
		&& view_get_root(v) == v && v->output == out;
}

static void
entrar(struct division *d, int i, struct view *v)
{
	d->v[i] = v;
	v->nel_div.en = true;
	v->nel_div.maxi = v->maximized != VIEW_AXIS_NONE;
	v->nel_div.eje = v->maximized;
	v->nel_div.antes = v->nel_div.maxi ? v->natural_geometry : v->pending;
	if (v->nel_div.maxi) {
		view_maximize(v, VIEW_AXIS_NONE, /* store_natural_geometry */ false);
	}
	if (view_is_tiled(v)) {
		view_set_untiled(v);
	}
}

/* la ventana deja el reparto y recupera su geometría de antes */
static void
salir(struct view *v, bool animar)
{
	if (!v || !v->nel_div.en) {
		return;
	}
	v->nel_div.en = false;
	if (v->fullscreen || v->maximized != VIEW_AXIS_NONE || view_is_tiled(v)) {
		v->natural_geometry = v->nel_div.antes;	/* al restaurarla, a su sitio de antes */
		return;
	}
	if (v->nel_div.maxi && v->mapped && !v->minimized) {
		v->natural_geometry = v->nel_div.antes;
		view_maximize(v, v->nel_div.eje, /* store_natural_geometry */ false);
		return;
	}
	struct wlr_box antes = nel_anim_caja_visible(v, v->current);
	view_invalidate_last_layout_geometry(v);
	view_move_resize(v, v->nel_div.antes);
	if (animar && v->mapped && !v->minimized) {
		nel_anim_view_maximize(v, antes);
	}
}

static void
deshacer(struct division *d, bool animar, const char *texto)
{
	if (!d->n || d->mosaico) {
		return;
	}
	for (int i = 0; i < d->n; i++) {
		salir(d->v[i], animar);
		d->v[i] = NULL;
	}
	d->n = 0;
	quitar_asas(d);
	/* las que minimizó el botón porque sobraban, otra vez a la vista */
	bool volvieron = false;
	struct view *v;
	wl_list_for_each(v, &R.server->views, link) {
		if (v->nel_div.min_boton && v->workspace == d->ws) {
			v->nel_div.min_boton = false;
			if (v->minimized) {
				view_minimize(v, false);
				volvieron = true;
			}
		}
	}
	if (!texto) {
		texto = volvieron ? "Cada ventana vuelve a su sitio, y las que se minimizaron reaparecen."
			: "Cada ventana vuelve a su sitio y tamaño de antes.";
	}
	if (*texto) {
		avisar(texto);
	} else {
		nel_areas_cambio(R.server);
	}
	nel_modos_cambio(R.server);
	/*
	 * El modo coloca ya, pero las que vuelven a su sitio se están deslizando (nel-anim las enseña al acabar): al
	 * terminar, otra vez, para que las que el modo enseña como copia (Mosaico sin sitio, Escenario, Bordes,
	 * Profundidad) se oculten detrás de su copia
	 */
	wl_event_source_timer_update(R.timer_modos, animar ? nel_anim_duracion(440) + 80 : 0);
}

static int
ordenar_x(const void *a, const void *b)
{
	struct view *p = *(struct view *const *)a, *q = *(struct view *const *)b;
	return p->pending.x - q->pending.x;
}

static int
ordenar_y(const void *a, const void *b)
{
	struct view *p = *(struct view *const *)a, *q = *(struct view *const *)b;
	return p->pending.y - q->pending.y;
}

/* cuatro: cada ventana al cuadrante más cercano a su centro (la permutación con menos distancia total) */
static void
cuadrantes(struct view *use[4], struct wlr_box z)
{
	static const int P[24][4] = {
		{0,1,2,3},{0,1,3,2},{0,2,1,3},{0,2,3,1},{0,3,1,2},{0,3,2,1},{1,0,2,3},{1,0,3,2},
		{1,2,0,3},{1,2,3,0},{1,3,0,2},{1,3,2,0},{2,0,1,3},{2,0,3,1},{2,1,0,3},{2,1,3,0},
		{2,3,0,1},{2,3,1,0},{3,0,1,2},{3,0,2,1},{3,1,0,2},{3,1,2,0},{3,2,0,1},{3,2,1,0},
	};
	double cx[4], cy[4], mejor = -1;
	int elegida = 0;
	for (int i = 0; i < 4; i++) {
		cx[i] = use[i]->pending.x + use[i]->pending.width / 2.0;
		cy[i] = use[i]->pending.y + use[i]->pending.height / 2.0;
	}
	for (int p = 0; p < 24; p++) {
		double total = 0;
		for (int q = 0; q < 4; q++) {	/* cuadrante q (0 arriba-izq, 1 arriba-der, 2 abajo-izq, 3 abajo-der) */
			double qx = z.x + z.width * (q % 2 ? 0.75 : 0.25), qy = z.y + z.height * (q / 2 ? 0.75 : 0.25);
			int v = P[p][q];
			total += (cx[v] - qx) * (cx[v] - qx) + (cy[v] - qy) * (cy[v] - qy);
		}
		if (mejor < 0 || total < mejor) {
			mejor = total;
			elegida = p;
		}
	}
	struct view *t[4];
	for (int q = 0; q < 4; q++) {
		t[q] = use[P[elegida][q]];
	}
	memcpy(use, t, sizeof(t));
}

static const char *nombre_de(struct view *v);

/* cuánto de la zona pide como mínimo (la mayor de ancho y alto): la que más pide es la que primero se deja fuera */
static float
pide(struct view *v, struct wlr_box z)
{
	int mw, mh;
	minimo_visible(v, &mw, &mh);
	float a = (float)mw / z.width, b = (float)mh / z.height;
	return a > b ? a : b;
}

/*
 * Elige n de las candidatas (de la más reciente a la más antigua) que quepan juntas: si alguna no se puede hacer
 * tan pequeña, se deja fuera (la que más pide, mejor no la activa) y entra la siguiente. use[] = las elegidas;
 * fuera[i] = la candidata i no cabía. false si no hay n que quepan.
 */
static bool
elegir(struct division *d, struct view **c, int nc, int n, bool vert, struct view **use, bool *fuera)
{
	struct wlr_box z = zona_de(d);
	for (;;) {
		int k = 0, idx[4];
		for (int i = 0; i < nc && k < n; i++) {
			if (!fuera[i]) {
				idx[k] = i;
				use[k++] = c[i];
			}
		}
		if (k < n) {
			return false;
		}
		memset(d->v, 0, sizeof(d->v));
		d->n = n;
		d->vert = vert;
		d->rx = n == 3 ? 0.58f : 0.5f;
		d->ry = 0.5f;
		memcpy(d->v, use, n * sizeof(*use));
		if (cabe_todo(d, z)) {
			return true;
		}
		/* fuera la que más pide (la activa, la 0, solo si es ella la que no cabe sola) */
		int peor = -1;
		float max = -1.0f;
		for (int j = n - 1; j >= 0; j--) {
			float p = pide(use[j], z) + (j == 0 ? -0.01f : 0.0f);
			if (p > max) {
				max = p;
				peor = j;
			}
		}
		fuera[idx[peor]] = true;
	}
}

static void
dividir(struct server *server, int n, bool vert, bool bajar)
{
	struct workspace *ws = server->workspaces.current;
	struct output *out = output_nearest_to_cursor(server);
	if (!out || !output_is_usable(out)) {
		return;
	}
	struct division *d = div_de(ws, out, true);
	if (!d) {
		return;
	}
	if (d->mosaico) {
		mosaico_fin(d);
	}
	if (d->n) {
		deshacer(d, false, "");
	}
	/* candidatas, de la más reciente a la más antigua (server->views va de delante atrás) */
	struct view *c[64];
	int nc = 0;
	struct view *v;
	struct view *activa = server->active_view;
	if (activa && repartible(activa, ws, out)) {
		c[nc++] = activa;
	}
	wl_list_for_each(v, &server->views, link) {
		if (v != activa && repartible(v, ws, out) && nc < 64) {
			c[nc++] = v;
		}
	}
	if (nc < 2) {
		avisar("Abre al menos dos ventanas para dividir la pantalla.");
		return;
	}
	if (nc < n) {
		avisar(n == 3 ? "Para dividir en tres hacen falta 3 ventanas abiertas."
			: "Para dividir en cuatro hacen falta 4 ventanas abiertas.");
		return;
	}
	struct view *use[4];
	bool fuera[64] = { false };
	d->out = out;
	/* con el botón (ciclo), si no caben cuatro se prueba con tres y luego con dos */
	while (!elegir(d, c, nc, n, vert, use, fuera)) {
		memset(fuera, 0, sizeof(fuera));
		if (!bajar || n == 2) {
			d->n = 0;
			memset(d->v, 0, sizeof(d->v));
			avisar("Estas ventanas no caben juntas en la pantalla: alguna no se puede hacer tan pequeña.");
			wlr_log(WLR_INFO, "nel-reparto: no caben %d", n);
			return;
		}
		n--;
	}
	/* colocación inicial según dónde estaban (la demo) */
	if (n == 2) {
		qsort(use, 2, sizeof(*use), vert ? ordenar_y : ordenar_x);
	} else if (n == 3) {
		qsort(use + 1, 2, sizeof(*use), vert ? ordenar_x : ordenar_y);
	} else {
		cuadrantes(use, output_usable_area_in_layout_coords(out));
	}
	memset(d->v, 0, sizeof(d->v));
	d->n = n;
	d->vert = vert;
	d->rx = n == 3 ? 0.58f : 0.5f;
	d->ry = 0.5f;
	memcpy(d->v, use, n * sizeof(*use));
	struct wlr_box z = zona_de(d);
	ajustar_proporciones(d, z);
	wlr_log(WLR_INFO, "nel-reparto: dividir en %d (%s), %d candidatas", n, vert ? "arriba y abajo" : "lado a lado", nc);
	for (int i = 0; i < n; i++) {
		entrar(d, i, use[i]);
	}
	/* las que sobran o no caben, a la barra (vuelven al deshacer); la activa, si no cabe, se queda flotando */
	int nfuera = 0;
	const char *quien = NULL;
	for (int i = 0; i < nc; i++) {
		if (c[i]->nel_div.en) {
			continue;
		}
		if (fuera[i]) {
			nfuera++;
			quien = quien ? quien : nombre_de(c[i]);
		}
		if (i == 0 && c[i] == activa) {
			continue;
		}
		c[i]->nel_div.min_boton = true;
		view_minimize(c[i], true);
	}
	crear_asas(d);
	aplicar(d, true);
	apilar(d, NULL);
	char t[320], nf[160] = "";
	const char *ex = nc - nfuera > n ? " Las demás quedan minimizadas en la barra y vuelven al deshacer." : "";
	if (nfuera == 1) {
		snprintf(nf, sizeof(nf), " %s no se puede hacer tan pequeña: queda fuera.", quien);
	} else if (nfuera > 1) {
		snprintf(nf, sizeof(nf), " %d ventanas no se pueden hacer tan pequeñas: quedan fuera.", nfuera);
	}
	snprintf(t, sizeof(t), "%s%s%s",
		n == 2 ? (vert ? "Una arriba y otra abajo. Pulsa otra vez el botón y giran."
			: "Una a cada lado. Pulsa otra vez el botón y giran.")
		: n == 3 ? "La que estabas usando, en grande; las otras dos, al lado. Pulsa otra vez y giran."
		: "Cuatro ventanas en cuadrícula. El punto del centro mueve las dos líneas a la vez.", ex, nf);
	avisar(t);
	nel_modos_cambio(server);
}

static void
girar(struct division *d)
{
	if (d->n != 2 && d->n != 3) {
		return;
	}
	bool antes = d->vert;
	d->vert = !d->vert;
	d->rx = d->n == 3 ? 0.58f : 0.5f;
	d->ry = 0.5f;
	struct wlr_box z = zona_de(d);
	if (!cabe_todo(d, z)) {
		d->vert = antes;
		avisar("Así no caben: alguna ventana no se puede hacer tan pequeña.");
		return;
	}
	ajustar_proporciones(d, z);
	aplicar(d, true);
	avisar(d->n == 3 ? (d->vert ? "Ahora la grande arriba y dos debajo."
			: "Ahora la grande a la izquierda y dos a la derecha.")
		: d->vert ? "Ahora una arriba y otra abajo." : "Ahora una a la izquierda y otra a la derecha.");
}

/* la pantalla en vertical (o el HP en tableta) empieza por «arriba y abajo» */
static bool
empieza_vertical(struct server *server)
{
	struct output *out = output_nearest_to_cursor(server);
	if (!out || !output_is_usable(out)) {
		return false;
	}
	struct wlr_box z = output_usable_area_in_layout_coords(out);
	return z.height > z.width;
}

void
nel_reparto_orden(struct server *server, const char *args)
{
	while (*args == ' ') {
		args++;
	}
	struct workspace *ws = server->workspaces.current;
	struct division *d = div_aqui(server, false);
	bool hay = d && d->n && !d->mosaico;	/* el reparto de Mosaico no cuenta: el botón divide encima */
	if (!strncmp(args, "deshacer", 8)) {
		if (hay) {
			deshacer(d, true, NULL);
		}
		return;
	}
	if (!strncmp(args, "girar", 5)) {
		if (hay) {
			girar(d);
		}
		return;
	}
	if (!*args) {
		/* el ciclo del botón: dividir → girar → deshacer (con 4: dividir → deshacer) */
		bool primero = empieza_vertical(server);
		if (hay && (d->n == 2 || d->n == 3) && d->vert == primero) {
			girar(d);
		} else if (hay) {
			deshacer(d, true, NULL);
		} else {
			int nc = 0;
			struct output *out = output_nearest_to_cursor(server);
			struct view *v;
			wl_list_for_each(v, &server->views, link) {
				nc += out && repartible(v, ws, out);
			}
			/* 2, 3 o 4 (con más, las cuatro más recientes y las demás a la barra) */
			dividir(server, nc < 2 ? 2 : nc > 4 ? 4 : nc, primero, true);
		}
		return;
	}
	/* reparto elegido (menú del botón, fase 3): «2h» «2v» «3h» «3v» «4» */
	int n = args[0] - '0';
	if (n >= 2 && n <= 4) {
		if (hay) {
			deshacer(d, false, "");
		}
		dividir(server, n, n < 4 && args[1] == 'v', false);
	}
}

/* ---------------------------------------------------------------- revisar */
static void
revisar(void *data)
{
	(void)data;
	R.idle = NULL;
	bool cambio = false;
	for (int k = 0; k < MAX_DIV; k++) {
		struct division *d = &R.d[k];
		if (!d->ws) {
			continue;
		}
		if (!area_existe(d->ws)) {
			memset(d, 0, sizeof(*d));
			continue;
		}
		/* las que el usuario recupera desde la barra flotan encima: ya no vuelven al deshacer */
		struct view *v;
		wl_list_for_each(v, &R.server->views, link) {
			if (v->nel_div.min_boton && v->workspace == d->ws && !v->minimized && v->mapped) {
				v->nel_div.min_boton = false;
			}
		}
		if (!d->n || d->mosaico) {
			continue;		/* Mosaico: lo recoloca nel-modos */
		}
		if (!salida_existe(d->out)) {
			deshacer(d, false, NULL);
			memset(d, 0, sizeof(*d));	/* era de esa pantalla */
			cambio = true;
			continue;
		}
		int quedan = 0;
		for (int i = 0; i < d->n; i++) {
			v = d->v[i];
			if (v && (!v->mapped || v->minimized || v->fullscreen || v->maximized != VIEW_AXIS_NONE
					|| view_is_tiled(v) || v->workspace != d->ws)) {
				salir(v, false);
				d->v[i] = NULL;
			}
			quedan += d->v[i] != NULL;
		}
		if (quedan < d->n) {
			cambio = true;
			if (quedan < 2) {
				/* la que queda, a su tamaño de antes; las que minimizó el botón, otra vez a la vista */
				deshacer(d, true, "Solo queda una ventana: vuelve a su tamaño de antes.");
				continue;
			}
			/* de 4 a 3 y de 3 a 2: las que quedan, en el mismo orden (con 3, la primera es la grande) */
			int j = 0;
			for (int i = 0; i < d->n; i++) {
				if (d->v[i]) {
					d->v[j++] = d->v[i];
				}
			}
			for (int i = j; i < MAX_HUECOS; i++) {
				d->v[i] = NULL;
			}
			d->n = quedan;
			d->rx = quedan == 3 ? 0.58f : 0.5f;
			d->ry = 0.5f;
			ajustar_proporciones(d, zona_de(d));
			wlr_log(WLR_INFO, "nel-reparto: quedan %d", quedan);
			aplicar(d, true);
			apilar(d, NULL);
			avisar(quedan == 3 ? "Quedan tres: una grande y dos pequeñas." : "Quedan dos: mitad y mitad.");
			continue;
		}
		/* la zona cambió (barras, resolución, giro): a la nueva */
		struct wlr_box z = zona_de(d);
		if (!wlr_box_equal(&z, &d->zona)) {
			ajustar_proporciones(d, z);
			aplicar(d, false);
		}
	}
	if (cambio) {
		nel_areas_cambio(R.server);
	}
}

bool
nel_reparto_en_salida(struct workspace *ws, struct output *output)
{
	for (int k = 0; k < MAX_DIV; k++) {
		if (R.d[k].ws == ws && R.d[k].out == output && R.d[k].n && !R.d[k].mosaico) {
			return true;
		}
	}
	return false;
}

void
nel_reparto_cambio(struct server *server)
{
	if (!R.server || R.idle) {
		return;
	}
	R.idle = wl_event_loop_add_idle(server->wl_event_loop, revisar, NULL);
}

void
nel_reparto_view_destroy(struct view *view)
{
	if (!R.server) {
		return;
	}
	if (R.enfocar == view) {
		R.enfocar = NULL;
	}
	for (int k = 0; k < MAX_DIV; k++) {
		for (int i = 0; i < MAX_HUECOS; i++) {
			if (R.d[k].v[i] == view) {
				R.d[k].v[i] = NULL;
				nel_reparto_cambio(R.server);
			}
		}
	}
}

/* una repartida redimensionada a mano sale del reparto donde la deja el usuario (no vuelve a su sitio de antes) */
void
nel_reparto_arrastrada(struct view *view)
{
	if (!R.server || !view->nel_div.en) {
		return;
	}
	struct division *d = div_con(view);
	if (!d) {
		return;
	}
	view->nel_div.en = false;
	for (int i = 0; i < d->n; i++) {
		if (d->v[i] == view) {
			d->v[i] = NULL;
		}
	}
	nel_reparto_cambio(R.server);
}

/* ---------------------------------------------------------------- arrastrar ventanas sobre el reparto */
static const char *
nombre_de(struct view *v)
{
	const char *app = view_get_string_prop(v, "app_id");
#if HAVE_LIBSFDO
	const char *n = app && *app ? desktop_entry_name_lookup(R.server, app) : NULL;
	if (n && *n) {
		return n;
	}
#endif
	const char *t = view_get_string_prop(v, "title");
	return t && *t ? t : app && *app ? app : "La ventana";
}

/*
 * Hueco de destino bajo el puntero al arrastrar «view»: si es repartida, el hueco entero de otra; si flota,
 * solo la barra de título de una repartida (así moverla por encima no cambia nada por accidente).
 */
static int
destino_en(struct division *d, struct view *view, double x, double y)
{
	if (!d || !d->n || !d->arbol) {
		return -1;
	}
	bool dentro = view->nel_div.en;
	if (!dentro && (view->workspace != d->ws || view->fullscreen || view_is_always_on_top(view)
			|| view->visible_on_all_workspaces || view_get_root(view) != view
			|| view_contains_window_type(view, NET_WM_WINDOW_TYPE_DIALOG))) {
		return -1;
	}
	for (int i = 0; i < d->n; i++) {
		if (!d->v[i] || d->v[i] == view) {
			continue;
		}
		struct wlr_box s = slot(d, d->zona, i);
		if (!dentro) {
			struct border b = ssd_thickness(d->v[i]);
			s.height = b.top > 0 ? b.top : 46;
		}
		if (wlr_box_contains_point(&s, x, y)) {
			return i;
		}
	}
	return -1;
}

/* contorno negro de 3 px alrededor del hueco de destino (con las esquinas de las ventanas) */
static void
marcar_destino(struct division *d, int i)
{
	if (!d || i < 0 || !d->arbol) {
		d = NULL;
		i = -1;
	}
	if (R.dest_d == d && R.dest_i == i) {
		return;
	}
	if (R.marco) {
		wlr_scene_node_destroy(&R.marco->node);
		R.marco = NULL;
	}
	R.dest_d = d;
	R.dest_i = i;
	if (!d) {
		return;
	}
	static const float negro[4] = { 0, 0, 0, 0.99f };	/* 0.99: ver crear_asas */
	struct wlr_box s = slot(d, d->zona, i);
	int r = rc.corner_radius > 0 ? rc.corner_radius : 0, g = 3;
	R.marco = wlr_scene_rect_create(d->arbol, s.width + 2 * g, s.height + 2 * g, negro);
	wlr_scene_node_set_position(&R.marco->node, s.x - g, s.y - g);
	if (r) {
		wlr_scene_rect_set_corner_radius(R.marco, r + g, CORNER_LOCATION_ALL);
	}
	wlr_scene_rect_set_clipped_region(R.marco, (struct clipped_region){
		.corner_radius = r, .corners = r ? CORNER_LOCATION_ALL : CORNER_LOCATION_NONE,
		.area = { g, g, s.width, s.height },
	});
	wlr_scene_node_lower_to_bottom(&R.marco->node);	/* debajo de las asas */
}

static int
indice_de(struct division *d, struct view *v)
{
	for (int i = 0; i < d->n; i++) {
		if (d->v[i] == v) {
			return i;
		}
	}
	return -1;
}

static void
enfocar_luego(void *data)
{
	(void)data;
	R.idle_foco = NULL;
	struct view *v = R.enfocar;
	R.enfocar = NULL;
	if (v && v->mapped && !v->minimized) {
		desktop_focus_view(v, /* raise */ true);
	}
}

bool
nel_reparto_soltar(struct view *view)
{
	if (!R.server) {
		return false;
	}
	struct division *d = R.dest_d;
	int i = R.dest_i;
	marcar_destino(NULL, -1);
	if (!d || !d->n || d->mosaico || i < 0 || i >= d->n || !d->v[i] || d->v[i] == view) {
		return false;
	}
	struct view *t = d->v[i];
	struct wlr_box z = zona_de(d);
	if (view->nel_div.en) {
		/* entre repartidas: se cambian de sitio */
		int j = indice_de(d, view);
		if (j < 0) {
			return false;
		}
		d->v[i] = view;
		d->v[j] = t;
		if (!cabe_todo(d, z)) {
			d->v[i] = t;
			d->v[j] = view;
			avisar("Así no caben: alguna ventana no se puede hacer tan pequeña.");
			aplicar(d, true);
			apilar(d, view);
			return true;
		}
		ajustar_proporciones(d, z);
		wlr_log(WLR_INFO, "nel-reparto: cambiadas de sitio %d y %d", i, j);
		aplicar(d, true);
		apilar(d, view);
		avisar("Cambiadas de sitio.");
		return true;
	}
	/* una flotante entra en el hueco; la que estaba pasa a flotar encima, a su sitio de antes de dividir */
	d->v[i] = view;
	if (!cabe_todo(d, z)) {
		d->v[i] = t;
		avisar("Esa ventana no cabe en ese hueco: no se puede hacer tan pequeña.");
		return false;
	}
	entrar(d, i, view);
	/* su sitio de antes = donde estaba al empezar a arrastrarla, no donde se soltó */
	if (!view->nel_div.maxi && !wlr_box_empty(&R.server->grab_box)) {
		view->nel_div.antes.x = R.server->grab_box.x;
		view->nel_div.antes.y = R.server->grab_box.y;
	}
	salir(t, true);
	ajustar_proporciones(d, z);
	wlr_log(WLR_INFO, "nel-reparto: entra una flotante en el hueco %d", i);
	aplicar(d, true);
	apilar(d, NULL);
	/* foco a la que pasa a flotar, después de que labwc acabe con el soltar (si no, se lo queda la arrastrada) */
	R.enfocar = t;
	if (!R.idle_foco) {
		R.idle_foco = wl_event_loop_add_idle(R.server->wl_event_loop, enfocar_luego, NULL);
	}
	char txt[320];
	snprintf(txt, sizeof(txt), "%s entra en el reparto y %s pasa a flotar encima.", nombre_de(view), nombre_de(t));
	avisar(txt);
	nel_modos_cambio(R.server);
	return true;
}

/* una repartida que se movió sin soltarla sobre otra vuelve a su hueco (salvo si se pegó a un borde o se maximizó) */
void
nel_reparto_tras_mover(struct view *view)
{
	if (!R.server || !view->nel_div.en) {
		return;
	}
	if (view->maximized != VIEW_AXIS_NONE || view_is_tiled(view)) {
		nel_reparto_cambio(R.server);	/* revisar la saca */
		return;
	}
	struct division *d = div_con(view);
	if (d && d->n) {
		aplicar(d, true);
		apilar(d, view);
	}
}

void
nel_reparto_reparar(void)
{
	if (!R.server) {
		return;
	}
	for (int k = 0; k < MAX_DIV; k++) {
		if (R.d[k].mosaico) {
			mosaico_fin(&R.d[k]);
		} else if (R.d[k].n) {
			deshacer(&R.d[k], false, NULL);
		}
	}
}

/* ---------------------------------------------------------------- entrada */
/* asa bajo el puntero en el escritorio actual: devuelve la división y k (0, 1, 2 = punto) */
static struct division *
asa_en(struct server *server, double x, double y, int *k)
{
	/* las de todas las pantallas del escritorio actual (con el dedo, el puntero aún no ha llegado ahí) */
	int ancho = R.dedo ? ZONA_DEDO : ZONA, radio = R.dedo ? 24 : 9;
	for (int j = 0; j < MAX_DIV; j++) {
		struct division *d = &R.d[j];
		if (d->ws != server->workspaces.current || !d->n || !d->arbol) {
			continue;
		}
		struct wlr_box z = d->zona;
		if (d->n == 4 && !d->mosaico) {
			struct linea a = linea_de(d, z, 0), b = linea_de(d, z, 1);
			if ((x - a.cx) * (x - a.cx) + (y - b.cy) * (y - b.cy) <= radio * radio) {
				*k = 2;
				return d;
			}
		}
		for (int i = 0; i < 2; i++) {
			struct linea L = linea_de(d, z, i);
			if (!L.existe) {
				continue;
			}
			struct wlr_box r = L.zona;
			if (L.vertical) {
				r.x -= (ancho - ZONA) / 2;
				r.width += ancho - ZONA;
			} else {
				r.y -= (ancho - ZONA) / 2;
				r.height += ancho - ZONA;
			}
			if (wlr_box_contains_point(&r, x, y)) {
				*k = i;
				return d;
			}
		}
	}
	return NULL;
}

/*
 * touch.c, al tocar: un dedo que cae en una línea (zona ancha) es para la línea, no para la ventana de al lado ni
 * para el fondo: labwc lo convierte en ratón (y el asa lo recibe por los enganches de cursor.c)
 */
bool
nel_reparto_toque(struct server *server, double x, double y)
{
	if (!R.server || nel_bloqueada(server)) {
		return false;
	}
	int k;
	R.dedo = true;
	R.dedo = asa_en(server, x, y, &k) != NULL;
	return R.dedo;
}

static enum lab_cursors
cursor_de(struct division *d, int k)
{
	if (k == 2) {
		return LAB_CURSOR_GRAB;
	}
	struct linea L = linea_de(d, d->zona, k);
	return L.vertical ? LAB_CURSOR_RESIZE_E : LAB_CURSOR_RESIZE_S;
}

static int
tick_arrastre(void *data)
{
	(void)data;
	if (R.aplicar_pendiente && R.arr_d) {
		R.aplicar_pendiente = false;
		aplicar(R.arr_d, false);
	}
	return 0;
}

static void
arrastrar_a(double x, double y)
{
	struct division *d = R.arr_d;
	struct wlr_box z = d->zona;
	float w = z.width - G, h = z.height - G, lo, hi;
	bool vert = (d->n == 2 || d->n == 3) && d->vert;
	if (R.arr != 1 && limites(d, z, 0, &lo, &hi)) {
		d->rx = clampf(vert ? (y - z.y - G / 2.0f) / h : (x - z.x - G / 2.0f) / w, lo, hi);
	}
	if (R.arr != 0 && d->n >= 3 && limites(d, z, 1, &lo, &hi)) {
		d->ry = clampf(d->n == 3 && vert ? (x - z.x - G / 2.0f) / w : (y - z.y - G / 2.0f) / h, lo, hi);
	}
	colocar_asas(d);
	/* las apps, como mucho un cambio por fotograma */
	if (!R.aplicar_pendiente) {
		R.aplicar_pendiente = true;
		wl_event_source_timer_update(R.timer_arr, 16);
	}
}

bool
nel_reparto_movimiento(struct server *server)
{
	if (!R.server) {
		return false;
	}
	struct seat *seat = &server->seat;
	double x = seat->cursor->x, y = seat->cursor->y;
	/* con varias pantallas, el botón enseña el reparto de la del puntero: publicar al cambiar de pantalla */
	static struct output *ultima;
	struct output *aqui = output_nearest_to_cursor(server);
	if (aqui != ultima) {
		ultima = aqui;
		if (wl_list_length(&server->outputs) > 1) {
			nel_areas_publicar(server);
		}
	}
	if (R.arr_d) {
		if (!R.arr_movido && (x - R.arr_x0) * (x - R.arr_x0) + (y - R.arr_y0) * (y - R.arr_y0) < 25) {
			return true;
		}
		R.arr_movido = true;
		arrastrar_a(x, y);
		cursor_set(seat, cursor_de(R.arr_d, R.arr));
		return true;
	}
	if (server->input_mode == LAB_INPUT_STATE_MOVE && server->grabbed_view) {
		/* arrastrando una ventana: el hueco de destino se marca; la repartida va por encima de las asas */
		struct view *g = server->grabbed_view;
		struct division *suya = div_con(g), *d = div_aqui(server, false);
		if (g->nel_div.en && suya && suya->arbol && g->scene_tree
				&& g->scene_tree->node.parent == suya->arbol->node.parent) {
			wlr_scene_node_place_above(&g->scene_tree->node, &suya->arbol->node);
		}
		int i = d && d->n && !d->mosaico ? destino_en(d, g, x, y) : -1;
		marcar_destino(i >= 0 ? d : NULL, i);
	} else if (R.marco) {
		marcar_destino(NULL, -1);	/* arrastre cancelado */
	}
	if (server->input_mode != LAB_INPUT_STATE_PASSTHROUGH || seat->pressed.surface) {
		if (R.sobre_d) {
			R.sobre_d = NULL;
			crecer(false);
		}
		return false;
	}
	int k = -1;
	struct division *d = asa_en(server, x, y, &k);
	if (d != R.sobre_d || k != R.sobre) {
		if (d && !R.sobre_d) {
			R.crece = 0.0f;
		}
		R.sobre_d = d;
		R.sobre = k;
		if (d) {
			R.crece_hacia = 0.0f;	/* que vuelva a crecer con muelle */
			crecer(true);
		} else {
			crecer(false);
		}
	}
	if (!d) {
		return false;
	}
	wlr_seat_pointer_notify_clear_focus(seat->seat);
	cursor_set(seat, cursor_de(d, k));
	return true;
}

bool
nel_reparto_boton(struct server *server, uint32_t boton, bool pulsado, uint32_t msec)
{
	if (!R.server) {
		return false;
	}
	if (!pulsado) {
		if (R.arr_d) {
			struct division *d = R.arr_d;
			R.arr_d = NULL;
			R.aplicar_pendiente = false;
			aplicar(d, false);
			crecer(R.sobre_d != NULL);
		}
		bool c = R.consumir_soltar;
		R.consumir_soltar = false;
		R.dedo = false;
		return c;
	}
	if (boton != BTN_LEFT || server->input_mode != LAB_INPUT_STATE_PASSTHROUGH) {
		return false;
	}
	double x = server->seat.cursor->x, y = server->seat.cursor->y;
	int k = -1;
	struct division *d = asa_en(server, x, y, &k);
	if (!d) {
		return false;
	}
	R.consumir_soltar = true;
	/* doble pulsación: con 2 o 3 gira; con 4, otra vez 50/50 */
	if (R.ult_d == d && R.ult_k == k && msec - R.ult_msec < DOBLE_MS) {
		R.ult_d = NULL;
		if (d->mosaico) {
			d->rx = RX_MOSAICO;
			ajustar_proporciones(d, d->zona);
			aplicar(d, true);
		} else if (d->n == 2 || d->n == 3) {
			girar(d);
		} else {
			d->rx = d->ry = 0.5f;
			ajustar_proporciones(d, d->zona);
			aplicar(d, true);
		}
		return true;
	}
	R.ult_d = d;
	R.ult_k = k;
	R.ult_msec = msec;
	nel_anim_terminar_todas();	/* si se estaba deslizando, que no pelee con el arrastre */
	R.arr_d = d;
	R.arr = k;
	R.arr_movido = false;
	R.arr_x0 = x;
	R.arr_y0 = y;
	R.sobre_d = d;
	R.sobre = k;
	crecer(true);
	return true;
}

/* ---------------------------------------------------------------- Mosaico */
/*
 * Mosaico (nel-modos) reparte con este mismo código: la grande (vs[0], la activa) + una columna, la misma línea
 * arrastrable con su asa, los mismos límites por el tamaño mínimo de las apps. Devuelve en huecos[i] la caja
 * visible de cada una y en cabe[i] si cabe entera (si no, nel-modos la enseña como copia). Devuelve cuántas
 * reparte (máx. MAX_HUECOS); 0 si no puede (pantalla dividida con el botón en esta área).
 */
int
nel_reparto_mosaico(struct workspace *ws, struct output *out, struct view **vs, int n,
		struct wlr_box *huecos, bool *cabe)
{
	if (!R.server || !ws || !out || n < 2) {
		nel_reparto_mosaico_fin(ws);
		return 0;
	}
	struct division *d = div_de(ws, out, true);
	if (!d || nel_reparto_activo(ws)) {
		return 0;
	}
	if (!d->mosaico) {
		d->mosaico = true;
		d->rx = RX_MOSAICO;
		d->ry = 0.5f;
		d->vert = false;
	}
	n = n > MAX_HUECOS ? MAX_HUECOS : n;
	d->out = out;
	d->n = n;
	memset(d->v, 0, sizeof(d->v));
	for (int i = 0; i < n; i++) {
		d->v[i] = vs[i];
	}
	d->zona = zona_de(d);
	if (!R.arr_d) {
		ajustar_proporciones(d, d->zona);	/* arrastrando ya lo limita arrastrar_a */
	}
	for (int i = 0; i < n; i++) {
		huecos[i] = slot(d, d->zona, i);
		int mw, mh;
		minimo_visible(vs[i], &mw, &mh);
		cabe[i] = i == 0 || (mw <= huecos[i].width && mh <= huecos[i].height);
	}
	crear_asas(d);
	colocar_asas(d);
	apilar(d, NULL);
	return n;
}

void
nel_reparto_mosaico_fin(struct workspace *ws)
{
	for (int k = 0; k < MAX_DIV && R.server; k++) {
		if (R.d[k].mosaico && (!ws || R.d[k].ws == ws)) {
			mosaico_fin(&R.d[k]);
		}
	}
}

/* ¿se está arrastrando la línea de Mosaico? (nel-modos coloca sin deslizar: sigue al puntero) */
bool
nel_reparto_arrastrando_mosaico(void)
{
	return R.arr_d && R.arr_d->mosaico;
}

/* ---------------------------------------------------------------- estado */
void
nel_reparto_json(FILE *f)
{
	struct server *server = R.server;
	if (!server) {
		return;
	}
	struct workspace *ws = server->workspaces.current;
	struct output *out = output_nearest_to_cursor(server);
	struct division *d = out ? div_de(ws, out, false) : NULL;
	int nc = 0;
	struct view *v;
	wl_list_for_each(v, &server->views, link) {
		/* también las que el reparto minimizó: siguen abiertas y vuelven al cambiar de reparto */
		struct division *suya = v->nel_div.en ? div_con(v) : NULL;
		nc += out && (repartible(v, ws, out)
			|| (v->workspace == ws && ((suya && suya->out == out) || v->nel_div.min_boton)));
	}
	/* empieza_vertical: pantalla en vertical → la 1.ª pulsación es «arriba y abajo» (el botón en reposo lo dibuja) */
	fprintf(f, ", \"division\": {\"n\": %d, \"vertical\": %s, \"empieza_vertical\": %s, \"repartibles\": %d, "
		"\"aviso_n\": %d, \"aviso\": \"",
		d && !d->mosaico ? d->n : 0, d && d->n && !d->mosaico && d->vert ? "true" : "false", empieza_vertical(server) ? "true" : "false",
		nc, R.aviso_n);
	for (const char *s = R.aviso; *s; s++) {
		if (*s == '"' || *s == '\\') {
			fputc('\\', f);
		}
		if ((unsigned char)*s >= 0x20) {
			fputc(*s, f);
		}
	}
	fputc('"', f);
	/* la barra de abajo (para colocar el menú del botón encima): distancia de su borde derecho al de la pantalla
	 * y de su borde de arriba al de abajo de la pantalla */
	struct wlr_box b;
	if (out && output_is_usable(out) && nel_barra_caja_dock(out, &b)) {
		struct wlr_box o;
		wlr_output_layout_get_box(server->output_layout, out->wlr_output, &o);
		fprintf(f, ", \"barra\": {\"derecha\": %d, \"abajo\": %d}",
			o.x + o.width - (b.x + b.width), o.y + o.height - b.y);
	}
	fputc('}', f);
}

void
nel_reparto_init(struct server *server)
{
	R.server = server;
	R.timer_asa = wl_event_loop_add_timer(server->wl_event_loop, tick_asa, NULL);
	R.timer_arr = wl_event_loop_add_timer(server->wl_event_loop, tick_arrastre, NULL);
	R.timer_modos = wl_event_loop_add_timer(server->wl_event_loop, modos_otra_vez, NULL);
}
