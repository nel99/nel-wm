/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: which part of the animated wallpaper (layer «nel-ambiente») can be seen */
#ifndef NEL_FONDO_H
#define NEL_FONDO_H

struct server;

void nel_fondo_init(struct server *server);
void nel_fondo_fin(void);
/* after a committed frame: something may have changed on screen */
void nel_fondo_frame(void);

#endif
