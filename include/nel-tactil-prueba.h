/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NEL_TACTIL_PRUEBA_H
#define NEL_TACTIL_PRUEBA_H
struct server;
/* «toque abajo|mover|arriba X Y» por la FIFO, solo con NEL_WM_PRUEBAS_TACTIL=1 (nel-tactil-prueba.c) */
void nel_tactil_prueba(struct server *server, const char *args);
#endif
