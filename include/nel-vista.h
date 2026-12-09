/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: vista de áreas de trabajo (cuadrícula 2×2 con miniaturas, arrastrar entre áreas) */
#ifndef NEL_VISTA_H
#define NEL_VISTA_H
#include <stdbool.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

struct server;
struct view;

void nel_vista_init(struct server *server);
bool nel_vista_activa(void);
void nel_vista_abrir(struct server *server);
/* Ventanas del área actual repartidas en cuadrícula (orden «ventanas», Super+Tab) */
void nel_vista_ventanas(struct server *server);
/* las ventanas de TODAS las áreas (2.º acercamiento a la esquina activa; orden «todas» de la FIFO) */
void nel_vista_todas(struct server *server);
/* Cierra al instante, sin animación (p. ej. antes de un cambio de área externo) */
void nel_vista_cancelar(void);

/* Entrada: devuelven true si la vista se queda el evento (no llega a las aplicaciones) */
bool nel_vista_movimiento(struct server *server);	/* también la esquina activa */
bool nel_vista_boton(struct server *server, uint32_t boton, bool pulsado);
bool nel_vista_tecla(struct server *server, xkb_keysym_t sym, bool pulsado);

void nel_vista_view_destroy(struct view *view);
/* Tras cada fotograma enviado (recuento con NEL_WM_STATS) */
void nel_vista_frame(void);
/* output.c, before rendering each frame: opening/closing placed for that frame's time */
void nel_vista_fotograma(void);

#endif
