/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: barra inferior automática (se oculta al maximizar, vuelve con el ratón al borde) */
#ifndef NEL_BARRA_H
#define NEL_BARRA_H
#include <stdbool.h>

struct server;
struct output;
struct wlr_scene_layer_surface_v1;

void nel_barra_init(struct server *server);
/* Algo pudo cambiar (maximizar, pantalla completa, área, ventanas): comprobar en un idle */
void nel_barra_cambio(struct server *server);
/* ¿Es parte de la barra inferior? (waybar anclada abajo o el campo de búsqueda de Nel) */
bool nel_barra_es_barra(struct wlr_scene_layer_surface_v1 *layer);
/* ¿Debe colocarse sin restar su zona reservada? */
bool nel_barra_ignora_zona(struct output *output);
/* Tras recolocar las capas: volver a aplicar el desplazamiento de la barra */
void nel_barra_tras_colocar(struct output *output);
/* Movimiento del puntero: borde inferior (250 ms) y salida de la barra (500 ms) */
void nel_barra_movimiento(struct server *server);

#endif
