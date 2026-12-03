/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Nel WM: pantalla bloqueada (ext-session-lock). Lo propio de Nel (vista de áreas, pastilla «Arrastrar»,
 * animaciones, fundido, órdenes de la FIFO) no puede enseñar ni tocar nada mientras está bloqueada.
 */
#ifndef NEL_BLOQUEO_H
#define NEL_BLOQUEO_H
#include <stdbool.h>

struct server;

/* ¿Pantalla bloqueada? (también si el programa de bloqueo se cayó: sigue bloqueada) */
bool nel_bloqueada(struct server *server);

/* Las capas del bloqueo, por encima de todo (llamar tras subir/crear un árbol propio encima de todo) */
void nel_bloqueo_encima(struct server *server);

/* Al bloquear: cancelar vista, fundido, animaciones y pastilla; bloqueo encima */
void nel_bloqueo_al_bloquear(struct server *server);

#endif
