/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: fundido suave al cambiar el estilo del escritorio (barras, widgets y paneles) */
#ifndef NEL_FUNDIDO_H
#define NEL_FUNDIDO_H

struct server;

void nel_fundido_init(struct server *server);
/*
 * Congela una copia de las capas de paneles (inferior, superior y superpuesta) encima de todo,
 * espera «espera_ms» mientras el escritorio se redibuja debajo y la desvanece en 250 ms.
 */
void nel_fundido(struct server *server, int espera_ms);
/* Quita al instante cualquier fundido en curso (orden «reparar») */
void nel_fundido_cancelar(void);

#endif
