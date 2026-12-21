/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: arrastrar una ventana a la isla para mandarla a otro escritorio (la «bandeja») */
#ifndef NEL_BANDEJA_H
#define NEL_BANDEJA_H
#include <stdbool.h>
struct server;
struct view;

/* En cada movimiento de un arrastre de ventana: abre/cierra la bandeja y marca la miniatura bajo el puntero */
void nel_bandeja_mover(struct server *server);
/* Al soltar: si está sobre otro escritorio, manda allí la ventana (devuelve true: no hay más que hacer) */
bool nel_bandeja_soltar(struct view *view);
/* Arrastre terminado o cancelado: la isla recoge la bandeja si seguía abierta */
void nel_bandeja_cancelar(void);

#endif
