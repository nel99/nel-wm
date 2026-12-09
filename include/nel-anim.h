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
/* La vista de áreas cambia de área con su propia animación: no deslizar */
extern bool nel_anim_sin_deslizar;

/* La función de animación única: ease-out cúbica sobre [0, 1] */
float nel_interpolar(float t);
/* Duration of a Nel animation of «completa» ms with <animations> (off → 0, reduced → 120) */
int nel_anim_duracion(int completa);
/* True while an animation keeps the real window hidden (it shows it itself when it ends) */
bool nel_anim_ocultando(struct view *view);

/* Copias de ventanas reutilizables (las usa la vista de áreas) */
struct nel_copia;
struct wlr_scene_tree;
/* como nel_copia_crear, pero recortada a «base» (sin margen de sombra, emergentes ni sombra) y con
 * esquinas redondeadas: para las miniaturas de la vista de áreas y de ventanas */
struct nel_copia *nel_copia_crear_recortada(struct wlr_scene_tree *padre, struct wlr_scene_node *real,
	struct wlr_box base);
struct nel_copia *nel_copia_crear(struct wlr_scene_tree *padre, struct wlr_scene_node *real,
	struct wlr_box base);
bool nel_copia_vacia(struct nel_copia *c);
void nel_copia_colocar(struct nel_copia *c, struct wlr_box caja, float alfa);
struct wlr_scene_tree *nel_copia_arbol(struct nel_copia *c);
void nel_copia_destruir(struct nel_copia *c);

void nel_anim_init(struct server *server);

/* Ventanas */
/* termina al instante todas las animaciones en curso (orden «reparar») */
void nel_anim_terminar_todas(void);
void nel_anim_view_map(struct view *view);
void nel_anim_view_unmap(struct view *view);
/* view_close(): copy the window now (apps drop their content before the unmap arrives) */
void nel_anim_view_cerrar_pedido(struct view *view);
/* la ventana cambió de caja (maximizar, ajustar a un borde o a una región, mover/crecer con el teclado):
 * se desliza de «antes» (caja visible) a la nueva */
void nel_anim_view_maximize(struct view *view, struct wlr_box antes);
/* curva de los cambios de sitio y tamaño: cubic-bezier(0.4, 0, 0.2, 1) */
float nel_curva_estandar(float x);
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
/* output.c, before rendering each frame: running animations placed for that frame's time */
void nel_anim_fotograma(void);

#endif
