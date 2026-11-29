/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: efectos visuales sobre SceneFX (esquinas, sombras) */
#ifndef NEL_EFFECTS_H
#define NEL_EFFECTS_H
#include <stdbool.h>

struct view;

/* 0 = sin sombras, 1 = suaves, 2 = fuertes (<nel><shadows>, o dropShadows si no está) */
int nel_shadow_level(void);

/* ¿Lleva esquinas redondeadas esta ventana en su estado actual? */
bool nel_view_rounded(struct view *view);

/* Redondea las esquinas del contenido (superficies del cliente) según el estado de la ventana */
void nel_view_update_corners(struct view *view);

/* ---- Blur ---- */
struct server;
struct output;
struct wlr_scene_layer_surface_v1;
struct wlr_scene_tree;

/* Modo efectivo (tras el apagado automático): 0 off, 1 light, 2 full */
int nel_blur_mode(void);
/* Arranque: parámetros + temporizador de batería/GPU */
void nel_blur_init(struct server *server);
/* Tras recargar rc.xml (--reconfigure) */
void nel_blur_reconfigure(struct server *server);
/* El nodo de blur cacheado cubre toda la salida */
void nel_blur_output_arrange(struct output *output);
/* Commit de una superficie layer-shell (barra, paneles, notificaciones, fondo) */
void nel_blur_layer_commit(struct output *output, struct wlr_scene_layer_surface_v1 *layer);
/* El fondo o la capa inferior han cambiado: recalcular la caché */
void nel_blur_mark_dirty(struct server *server);
/* Menús de nel-wm: blur detrás de los fondos translúcidos */
void nel_blur_menu(struct wlr_scene_tree *menu_tree);

#endif
