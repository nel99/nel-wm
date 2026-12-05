/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: canal local de áreas de trabajo para el panel de la isla (nel areas) */
#ifndef NEL_AREAS_H
#define NEL_AREAS_H
struct server;

/* Tras crear el socket Wayland: FIFO de órdenes + primer estado */
void nel_areas_init(struct server *server);
/* Algo cambió (área actual, ventanas): publicar el estado (agrupado en un idle) */
void nel_areas_cambio(struct server *server);
/* Solo reescribir el JSON de estado (sin tocar barra ni modos) */
void nel_areas_publicar(struct server *server);
/* Modo de ventanas actual («libre», «atenuar», …; lo cambia la orden «modo X») */
const char *nel_areas_modo(void);
/* Al salir: borra la tubería y el fichero de estado */
void nel_areas_fin(void);

#endif
