/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: modos de ventana (libre, atenuar, escenario, mosaico, bordes, profundidad) */
#ifndef NEL_MODOS_H
#define NEL_MODOS_H
#include <stdbool.h>
#include <stdint.h>

struct server;
struct view;

void nel_modos_init(struct server *server);
/* Algo cambió (modo, foco, ventanas, área, maximizar…): recolocar (agrupado en un idle) */
void nel_modos_cambio(struct server *server);
/* Entrada: pulsar una ventana reducida la activa (devuelve true si se queda el evento) */
bool nel_modos_boton(struct server *server, uint32_t boton, bool pulsado);
/* Bordes: la ventana bajo el puntero asoma */
void nel_modos_movimiento(struct server *server);
/* La vista de áreas/ventanas necesita las ventanas reales tal cual mientras está abierta */
void nel_modos_pausar(bool pausar);
/* Orden «reparar»: todo visible y sin atenuar, y se vuelve a colocar */
void nel_modos_reparar(void);
/* El usuario ha arrastrado esta ventana (interactive_finish) */
void nel_modos_arrastrada(struct view *view);
void nel_modos_view_destroy(struct view *view);
/* Commit de la ventana o sombra rehecha: lo nuevo de una ventana atenuada se atenúa también */
void nel_modos_retocar(struct view *view);
/* output.c, before rendering each frame: places the running animation for that frame's time */
void nel_modos_fotograma(void);
/* Recarga de la configuración: devolver las piezas antes (antes = true) y volver a atenuar después */
void nel_modos_recarga(bool antes);

#endif
