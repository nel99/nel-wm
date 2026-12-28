/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: where the pointer is and when something was last typed, for the ñu of Nel IA (see nel-puntero.c) */
#ifndef NEL_PUNTERO_H
#define NEL_PUNTERO_H

struct server;

void nel_puntero_init(struct server *server);
void nel_puntero_fin(void);
/* the pointer (or the only finger) has moved */
void nel_puntero_movido(struct server *server);
/* a key went to a program: only that it happened, never which one */
void nel_puntero_tecla(struct server *server);

#endif
