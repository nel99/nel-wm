/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NEL_ATAJOS_H
#define NEL_ATAJOS_H
#include <stdbool.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>
struct server;

/* Nel WM: protocolo keyboard-shortcuts-inhibit (la ventana con el foco puede pedir todas las teclas,
 * p. ej. Ajustes › Atajos al leer una combinación nueva, o un escritorio remoto / máquina virtual). */
void nel_atajos_init(struct server *server);
/* true = el atajo no se aplica ahora: la superficie con el foco de teclado lo ha pedido para ella.
 * Super + Escape (reparar) se respeta siempre. */
bool nel_atajos_inhibido(struct server *server, uint32_t modifiers, xkb_keysym_t sym);
#endif
