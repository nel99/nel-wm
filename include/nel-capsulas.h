/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: windows for Nel Cápsulas (list them, place the ones a capsule opens) */
#ifndef NEL_CAPSULAS_H
#define NEL_CAPSULAS_H
#include <stdbool.h>
#include <stdint.h>

struct server;
struct view;

/* FIFO command «capsula …» (listar N | colocar TOKEN APP_ID AREA X Y W H FLAGS | mover ID AREA X Y W H FLAGS |
 * olvidar) */
void nel_capsulas_orden(struct server *server, const char *args);
/* initial configure of a new xdg toplevel: size waiting for this app (without taking it from the queue) */
bool nel_capsulas_tamano(const char *app_id, int *w, int *h);
/* first map of a view (after view_impl_map): if a capsule is waiting for this app, put it in its place */
void nel_capsulas_mapeada(struct view *view);
/* stable id of a view for the listing and «mover» */
uint32_t nel_capsulas_id(struct view *view);
/* on exit: removes the listing file */
void nel_capsulas_fin(void);

#endif
