// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: efectos visuales sobre SceneFX.
 *
 * Esquinas: con decoración del servidor (barra de título de Nel) la barra ya trae
 * las esquinas superiores redondeadas (theme cornerRadius); aquí se redondean las
 * inferiores del contenido con el mismo radio. Sin barra de título pero con SSD,
 * las cuatro. Las ventanas con decoración propia (CSD: GTK4, Firefox…) no se tocan:
 * traen sus propias esquinas y sombras.
 */
#include <scenefx/types/wlr_scene.h>
#include "config/rcxml.h"
#include "nel-effects.h"
#include "view.h"

int
nel_shadow_level(void)
{
	if (rc.nel_shadows >= 0) {
		return rc.nel_shadows;
	}
	return rc.shadows_enabled ? 1 : 0;
}

bool
nel_view_rounded(struct view *view)
{
	if (!view || view->fullscreen || rc.corner_radius <= 0) {
		return false;
	}
	/* en mosaico, cuadradas (como labwc); maximizadas, según <nel><roundMaximized> */
	if (view_is_tiled(view)) {
		return false;
	}
	if (view->maximized == VIEW_AXIS_BOTH && !rc.nel_round_maximized) {
		return false;
	}
	return true;
}

static void blur_buffer(struct wlr_scene_buffer *buffer, int sx, int sy, void *data);

struct corners_ctx {
	int width, height, radius;
	bool titlebar;	/* la barra de título ya redondea las de arriba */
};

static void
round_buffer(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
	struct corners_ctx *c = data;
	enum corner_location loc = CORNER_LOCATION_NONE;

	if (c->radius > 0) {
		int w = buffer->dst_width;
		int h = buffer->dst_height;
		if (w <= 0 && buffer->buffer) {
			w = buffer->buffer->width;
		}
		if (h <= 0 && buffer->buffer) {
			h = buffer->buffer->height;
		}
		/* solo las esquinas que tocan las de la ventana (tolerancia 1 px) */
		bool left = sx <= 1;
		bool right = sx + w >= c->width - 1;
		bool top = sy <= 1;
		bool bottom = sy + h >= c->height - 1;
		if (bottom && left) {
			loc |= CORNER_LOCATION_BOTTOM_LEFT;
		}
		if (bottom && right) {
			loc |= CORNER_LOCATION_BOTTOM_RIGHT;
		}
		if (!c->titlebar && top && left) {
			loc |= CORNER_LOCATION_TOP_LEFT;
		}
		if (!c->titlebar && top && right) {
			loc |= CORNER_LOCATION_TOP_RIGHT;
		}
	}
	wlr_scene_buffer_set_corner_radius(buffer,
		loc != CORNER_LOCATION_NONE ? c->radius : 0, loc);
}

void
nel_view_update_corners(struct view *view)
{
	if (!view || !view->content_tree) {
		return;
	}
	struct corners_ctx c = {
		.width = view->current.width,
		.height = view->current.height,
		.radius = 0,
		.titlebar = view->ssd_enabled && !view->ssd_titlebar_hidden,
	};
	if (view->ssd_enabled && nel_view_rounded(view)) {
		c.radius = rc.corner_radius;
	}
	wlr_scene_node_for_each_buffer(&view->content_tree->node, round_buffer, &c);
	/* Nel WM: blur detrás de las ventanas con transparencia */
	wlr_scene_node_for_each_buffer(&view->content_tree->node, blur_buffer, NULL);
}

/* ======================================================================
 * Blur (cristal esmerilado)
 *
 * - Ligero (light): blur «optimizado» de SceneFX. Un nodo por salida, encima de la capa
 *   inferior, guarda el fondo de pantalla (+ capa inferior) ya desenfocado; las superficies
 *   lo reutilizan. Solo se recalcula cuando se marca como sucio (cambia el fondo, un widget,
 *   el tamaño de la salida o los parámetros). Coste por fotograma casi nulo.
 * - Completo (full): blur real de lo que hay detrás (también ventanas). SceneFX solo lo
 *   recalcula en la zona dañada; si nada cambia, no se recalcula.
 * - Apagado automático (cada 2 s): GPU > 85 % durante 6 s → de completo a ligero (vuelve
 *   tras 30 s por debajo del 50 %); batería ≤ 20 % descargando → off (vuelve al cargar
 *   o > 25 %). Rutas sustituibles para pruebas: NEL_WM_POWER_DIR, NEL_WM_GPU_BUSY.
 * ====================================================================== */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include "labwc.h"

static struct server *nel_server;
static struct wl_event_source *nel_timer;
static int efectivo = -1;	/* modo efectivo aplicado */
static bool por_gpu, por_bateria;
static int gpu_alta_n, gpu_baja_n;

int
nel_blur_mode(void)
{
	int m = rc.nel_blur_mode;
	if (por_bateria) {
		return 0;
	}
	if (por_gpu && m > 1) {
		m = 1;
	}
	return m;
}

static bool
nombre_con_cristal(const char *ns)
{
	if (!ns) {
		return false;
	}
	return !strcmp(ns, "waybar") || !strcmp(ns, "notifications")
		|| !strncmp(ns, "nel", 3);
}

static void
blur_buffer(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
	(void)sx; (void)sy; (void)data;
	struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(buffer);
	if (!ss) {
		return;
	}
	struct wlr_surface *root = wlr_surface_get_root_surface(ss->surface);
	bool quiere = false;
	bool ignorar_transparente = false;

	struct wlr_layer_surface_v1 *ls = wlr_layer_surface_v1_try_from_wlr_surface(root);
	if (ls) {
		/* barras, isla, paneles de Nel y notificaciones (capas superior y overlay) */
		quiere = ls->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP
			&& nombre_con_cristal(ls->namespace);
		/* cristal solo donde hay píxeles: sigue la forma de la píldora */
		ignorar_transparente = true;
	} else {
		struct wlr_xdg_surface *xs = wlr_xdg_surface_try_from_wlr_surface(root);
		if (xs && xs->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL && xs->data) {
			struct view *view = xs->data;
			/* solo ventanas con decoración de Nel (las CSD traen márgenes de sombra) */
			quiere = view->ssd_enabled;
		}
	}

	int modo = nel_blur_mode();
	/* <blur bars="yes">: las barras de Nel (waybar: barra de arriba, dock de Cristal...) siempre con
	 * blur ligero, aunque el resto esté sin blur (salvo con la batería baja: entonces nada) */
	if (ls && modo == 0 && rc.nel_blur_barra && !por_bateria && ls->namespace
			&& !strcmp(ls->namespace, "waybar")) {
		modo = 1;
	}
	/* «Hoy» (nel-hoy): su velo siempre con blur completo, aunque el resto esté sin blur (decisión de Manuel,
	 * 14-12); con la GPU muy ocupada, ligero; con la batería baja, nada (como todo lo demás) */
	if (ls && quiere && !por_bateria && ls->namespace && !strcmp(ls->namespace, "nel-hoy")) {
		modo = por_gpu ? 1 : 2;
	}
	bool activo = quiere && modo > 0;
	wlr_scene_buffer_set_backdrop_blur(buffer, activo);
	if (activo) {
		wlr_scene_buffer_set_backdrop_blur_optimized(buffer, modo == 1);
		wlr_scene_buffer_set_backdrop_blur_ignore_transparent(buffer, ignorar_transparente);
	}
}

static void
blur_rect_tree(struct wlr_scene_node *node, bool activo, bool optimizado)
{
	if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *rect = wlr_scene_rect_from_node(node);
		bool translucido = rect->color[3] < 1.0f;
		wlr_scene_rect_set_backdrop_blur(rect, activo && translucido);
		if (activo && translucido) {
			wlr_scene_rect_set_backdrop_blur_optimized(rect, optimizado);
		}
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			blur_rect_tree(child, activo, optimizado);
		}
	}
}

void
nel_blur_menu(struct wlr_scene_tree *menu_tree)
{
	if (!menu_tree) {
		return;
	}
	int modo = nel_blur_mode();
	blur_rect_tree(&menu_tree->node, modo > 0, modo == 1);
}

void
nel_blur_mark_dirty(struct server *server)
{
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output->nel_blur) {
			wlr_scene_optimized_blur_mark_dirty(output->nel_blur);
		}
	}
}

void
nel_blur_output_arrange(struct output *output)
{
	if (!output->nel_blur) {
		return;
	}
	struct wlr_box box;
	wlr_output_layout_get_box(output->server->output_layout, output->wlr_output, &box);
	wlr_scene_node_set_position(&output->nel_blur->node, box.x, box.y);
	wlr_scene_optimized_blur_set_size(output->nel_blur, box.width, box.height);
}

static void
blur_completo(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
	(void)sx; (void)sy;
	if (buffer->backdrop_blur && !buffer->backdrop_blur_optimized) {
		*(bool *)data = true;
	}
}

void
nel_blur_layer_commit(struct output *output, struct wlr_scene_layer_surface_v1 *layer)
{
	struct wlr_layer_surface_v1 *ls = layer->layer_surface;
	if (ls->current.layer <= ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM) {
		/* fondo o widgets: lo que guarda la caché ha cambiado */
		if (output->nel_blur) {
			wlr_scene_optimized_blur_mark_dirty(output->nel_blur);
		}
		/* por si pasó de una capa superior a una inferior */
		wlr_scene_node_for_each_buffer(&layer->tree->node, blur_buffer, NULL);
		return;
	}
	wlr_scene_node_for_each_buffer(&layer->tree->node, blur_buffer, NULL);

	/* «Hoy»: el blur completo con daño parcial deja costuras (SceneFX solo lo recalcula en la zona dañada); mientras
	 * algo se mueve en «Hoy» (entrada, puntero encima, fichas temblando en Editar) se repinta la salida entera.
	 * Con el blur ligero (caché) no hace falta. */
	if (ls->namespace && !strcmp(ls->namespace, "nel-hoy") && output->scene_output
			&& pixman_region32_not_empty(&ls->surface->buffer_damage)) {
		bool completo = false;
		wlr_scene_node_for_each_buffer(&layer->tree->node, blur_completo, &completo);
		if (completo) {
			wlr_damage_ring_add_whole(&output->scene_output->damage_ring);
			wlr_output_schedule_frame(output->wlr_output);
		}
	}
}

static void
aplicar_parametros(struct server *server)
{
	struct blur_data d = blur_data_get_default();
	d.num_passes = rc.nel_blur_passes;
	d.radius = rc.nel_blur_radius;
	d.saturation = rc.nel_blur_saturation;
	/* ojo: cambiar los parámetros marca sucias las cachés */
	wlr_scene_set_blur_data(server->scene, d);
}

static void
aplicar_a_todo(struct server *server)
{
	wlr_scene_node_for_each_buffer(&server->scene->tree.node, blur_buffer, NULL);
	nel_blur_menu(server->menu_tree);
	efectivo = nel_blur_mode();
}

/* ---- apagado automático ---- */

static int
leer_int(const char *path)
{
	FILE *f = fopen(path, "r");
	int v = -1;
	if (f) {
		if (fscanf(f, "%d", &v) != 1) {
			v = -1;
		}
		fclose(f);
	}
	return v;
}

static bool
leer_texto(const char *path, char *buf, size_t n)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	bool ok = fgets(buf, (int)n, f) != NULL;
	fclose(f);
	buf[strcspn(buf, "\n")] = '\0';
	return ok;
}

/* batería del sistema (no la de periféricos como el lápiz: scope=Device) */
static void
leer_bateria(int *capacidad, bool *descargando)
{
	const char *dir = getenv("NEL_WM_POWER_DIR");
	if (!dir) {
		dir = "/sys/class/power_supply";
	}
	*capacidad = -1;
	*descargando = false;
	DIR *d = opendir(dir);
	if (!d) {
		return;
	}
	struct dirent *e;
	char path[512], txt[64];
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') {
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s/type", dir, e->d_name);
		if (!leer_texto(path, txt, sizeof(txt)) || strcmp(txt, "Battery")) {
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s/scope", dir, e->d_name);
		if (leer_texto(path, txt, sizeof(txt)) && !strcasecmp(txt, "Device")) {
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s/capacity", dir, e->d_name);
		*capacidad = leer_int(path);
		snprintf(path, sizeof(path), "%s/%s/status", dir, e->d_name);
		*descargando = leer_texto(path, txt, sizeof(txt)) && !strcmp(txt, "Discharging");
		break;
	}
	closedir(d);
}

static int
tick(void *data)
{
	struct server *server = data;
	const char *gpu_path = getenv("NEL_WM_GPU_BUSY");
	if (!gpu_path) {
		gpu_path = "/sys/class/drm/card0/device/gpu_busy_percent";
	}
	int gpu = leer_int(gpu_path);
	int bat;
	bool desc;
	leer_bateria(&bat, &desc);

	/* batería: off a ≤ 20 % descargando; vuelve al cargar o > 25 % */
	if (!por_bateria && desc && bat >= 0 && bat <= 20) {
		por_bateria = true;
		wlr_log(WLR_INFO, "nel-blur: batería al %d %% → blur desactivado", bat);
	} else if (por_bateria && (!desc || bat > 25)) {
		por_bateria = false;
		wlr_log(WLR_INFO, "nel-blur: batería %d %% %s → blur restaurado", bat,
			desc ? "" : "(cargando)");
	}

	/* GPU: > 85 % durante 6 s → ligero; < 50 % durante 30 s → vuelve */
	if (gpu >= 0) {
		gpu_alta_n = gpu > 85 ? gpu_alta_n + 1 : 0;
		gpu_baja_n = gpu < 50 ? gpu_baja_n + 1 : 0;
		if (!por_gpu && gpu_alta_n >= 3 && rc.nel_blur_mode == 2) {
			por_gpu = true;
			wlr_log(WLR_INFO, "nel-blur: GPU al %d %% → de completo a ligero", gpu);
		} else if (por_gpu && gpu_baja_n >= 15) {
			por_gpu = false;
			wlr_log(WLR_INFO, "nel-blur: GPU al %d %% → blur completo restaurado", gpu);
		}
	}

	if (nel_blur_mode() != efectivo) {
		aplicar_a_todo(server);
	}
	wl_event_source_timer_update(nel_timer, 2000);
	return 0;
}

void
nel_blur_init(struct server *server)
{
	nel_server = server;
	aplicar_parametros(server);
	efectivo = nel_blur_mode();
	nel_timer = wl_event_loop_add_timer(server->wl_event_loop, tick, server);
	wl_event_source_timer_update(nel_timer, 2000);
}

void
nel_blur_reconfigure(struct server *server)
{
	/*
	 * Nel WM: el radio de las esquinas puede haber cambiado (Ajustes › Apariencia):
	 * reaplicarlo ya a todas las ventanas, sin esperar a que se redibujen.
	 */
	struct view *view;
	wl_list_for_each(view, &server->views, link) {
		nel_view_update_corners(view);
	}
	aplicar_parametros(server);
	aplicar_a_todo(server);
	wlr_log(WLR_INFO, "nel-blur: modo %d (configurado %d), pasadas %d, radio %d, saturación %.2f",
		nel_blur_mode(), rc.nel_blur_mode, rc.nel_blur_passes, rc.nel_blur_radius,
		rc.nel_blur_saturation);
}
