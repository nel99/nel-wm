/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_NEL_PANTALLA_H
#define LABWC_NEL_PANTALLA_H
#include <stdbool.h>
#include <wlr/util/box.h>

struct view;
struct server;

/*
 * Nel WM: when the output of a view changes size (screen rotated, other resolution), the view is fitted in:
 * shrunk if it no longer fits the usable area (never below the app's minimum) and placed fully inside it,
 * with its centre at the same relative place. labwc only keeps the centre on screen, so a wide window ended
 * up half outside a portrait screen. antes = the output box *geo was meant for (NULL: the output's box at the
 * last arrange). Returns true if *geo was changed.
 */
bool nel_pantalla_encajar(struct view *view, const struct wlr_box *antes, struct wlr_box *geo);

/* after arranging all views: remember the size of every output */
void nel_pantalla_recordar(struct server *server);

#endif
