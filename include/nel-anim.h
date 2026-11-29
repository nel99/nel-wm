/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: animaciones (abrir, cerrar, minimizar, restaurar, maximizar, áreas de trabajo) */
#ifndef NEL_ANIM_H
#define NEL_ANIM_H
#include <stdbool.h>
#include <stdint.h>
#include <wlr/util/box.h>

struct server;
struct view;
struct workspace;
struct wlr_scene_node;
struct wlr_scene_layer_surface_v1;

/* Pista para distinguir minimizar/restaurar de cerrar/abrir (labwc usa map/unmap para ambos) */
enum nel_anim_pista {
	NEL_PISTA_NINGUNA = 0,
	NEL_PISTA_MINIMIZAR,
	NEL_PISTA_RESTAURAR,
};
extern enum nel_anim_pista nel_anim_pista;

void nel_anim_init(struct server *server);

/* Ventanas */
void nel_anim_view_map(struct view *view);
void nel_anim_view_unmap(struct view *view);
void nel_anim_view_maximize(struct view *view, struct wlr_box antes);
void nel_anim_view_destroy(struct view *view);
/* Caja visible de una ventana (contenido + decoración), en coordenadas de la escena */
struct wlr_box nel_anim_caja_visible(struct view *view, struct wlr_box geo);

/* Capas: el panel de áreas de trabajo «crece» desde la isla */
void nel_anim_layer_map(struct wlr_scene_layer_surface_v1 *layer);
void nel_anim_layer_unmap(struct wlr_scene_layer_surface_v1 *layer);
/* Commit de una capa: el panel de áreas guarda su última imagen para animar el cierre */
void nel_anim_layer_commit(struct wlr_scene_layer_surface_v1 *layer);

/*
 * Cambio de área de trabajo con deslizamiento horizontal. Devuelve true si la animación
 * se encarga de ocultar el área saliente al terminar.
 */
bool nel_anim_workspace(struct server *server, struct workspace *desde, struct workspace *hacia);

/* Llamar tras cada fotograma enviado (cuenta fotogramas por animación) */
void nel_anim_frame(void);

#endif
