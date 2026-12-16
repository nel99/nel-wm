/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Nel WM: ventanas de autenticación del sistema (depósito de claves de gnome-keyring = gcr-prompter, agente de
 * polkit = lxpolkit y otros). Van a un árbol propio ENCIMA de las capas layer-shell («Hoy», lanzador, barras) y
 * debajo de la pantalla bloqueada, y reciben el teclado aunque una capa lo tenga en modo exclusivo. Al cerrarse,
 * el teclado vuelve a esa capa. (Si no, la petición se abre debajo de «Hoy», no se puede traer al frente y la
 * app que espera la respuesta se queda colgada.)
 */
#ifndef NEL_AVISOS_H
#define NEL_AVISOS_H
#include <stdbool.h>

struct server;
struct view;

/* Crea el árbol (en server_init, tras menu_tree) */
void nel_avisos_init(struct server *server);

/* ¿Es una ventana de autenticación? (por app_id) */
bool nel_aviso_es(struct view *view);

/* ¿Está ya en el árbol de los avisos? */
bool nel_aviso_en_arbol(struct view *view);

/* Al mapear (antes de darle el foco): al árbol de avisos, que sube encima de todo salvo el bloqueo */
void nel_aviso_al_mapear(struct view *view);

/* Dar el teclado a un aviso aunque una capa lo tenga en exclusiva (nunca con la pantalla bloqueada) */
void nel_aviso_enfocar(struct view *view);

/* Al desmapear: si una capa tenía el teclado en exclusiva, vuelve a ella */
void nel_aviso_al_desmapear(struct view *view);

#endif
