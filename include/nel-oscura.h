/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: per-window light/dark title bar (an app with its own dark mode, e.g. Nel Terminal) */
#ifndef NEL_OSCURA_H
#define NEL_OSCURA_H

struct server;
struct view;

/* (re)load the light and dark variants of the current theme (Nel / Nel-dark) */
void nel_oscura_cargar(struct server *server);
void nel_oscura_terminar(void);
/* theme to decorate this view with */
struct theme *nel_tema_de(struct view *view);
/* FIFO «tema-ventana PID claro|oscuro|sistema» */
void nel_oscura_orden(struct server *server, const char *args);
/* first map of a view: windows of a process that asked for a theme get it */
void nel_oscura_mapeada(struct view *view);

#endif
