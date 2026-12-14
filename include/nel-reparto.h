/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: «Dividir pantalla» (2, 3 o 4 ventanas repartidas con líneas arrastrables), nel-reparto.c */
#ifndef NEL_REPARTO_H
#define NEL_REPARTO_H

struct output;
struct wlr_box;
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

struct server;
struct view;
struct workspace;

void nel_reparto_init(struct server *server);
 /* Orden de la FIFO (lo que va detrás de «dividir»): "" = el botón (dividir o deshacer), "2h" "3h" "4"
 * ("2v"/"3v" = lo mismo de lado a lado; ya no hay «arriba y abajo»),
 * "deshacer" ("girar" ya no hace nada) */
void nel_reparto_orden(struct server *server, const char *args);
/* Algo cambió (ventanas, maximizar, área, salidas…): revisar los repartos (agrupado en un idle) */
void nel_reparto_cambio(struct server *server);
/* view_move_to_front(): las repartidas se quedan debajo de las flotantes y las asas encima de ellas */
void nel_reparto_subida(struct view *view);
/* Entrada: asas (devuelven true si se quedan el evento) */
bool nel_reparto_movimiento(struct server *server);
bool nel_reparto_boton(struct server *server, uint32_t boton, bool pulsado, uint32_t msec);
/* interactive_finish(): la ventana repartida que el usuario arrastra o redimensiona sale del reparto */
void nel_reparto_arrastrada(struct view *view);	/* redimensionada a mano: sale del reparto */
bool nel_reparto_soltar(struct view *view);	/* al soltar un arrastre: true = cambiada/entró (no pegar al borde) */
void nel_reparto_tras_mover(struct view *view);	/* movida sin destino: vuelve a su hueco */
void nel_reparto_view_destroy(struct view *view);
/* ¿Hay reparto en ese escritorio? (los modos lo respetan) */
bool nel_reparto_activo(struct workspace *ws);
/* Orden «reparar»: deshace todos los repartos */
void nel_reparto_reparar(void);
/* JSON de áreas: el bloque «"division": {…}» del escritorio actual (con la coma delante) */
void nel_reparto_json(FILE *f);

/* Mosaico usa el mismo reparto (huecos, línea arrastrable, mínimos); ver nel-reparto.c */
int nel_reparto_mosaico(struct workspace *ws, struct output *out, struct view **vs, int n,
	struct wlr_box *huecos, bool *cabe);
void nel_reparto_mosaico_fin(struct workspace *ws);
bool nel_reparto_arrastrando_mosaico(void);

/* touch.c: ¿el dedo cae en una línea? (entonces se emula el ratón, aunque haya una app debajo) */
bool nel_reparto_toque(struct server *server, double x, double y);

/* ¿hay un reparto (no Mosaico) en ese escritorio y pantalla? (la barra de abajo se oculta) */
bool nel_reparto_en_salida(struct workspace *ws, struct output *output);

#endif
