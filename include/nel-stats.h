/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: medidor de rendimiento opcional (NEL_WM_STATS=1) */
#ifndef NEL_STATS_H
#define NEL_STATS_H
#include <stdint.h>

/* Llamar tras dibujar y enviar un fotograma; ns = tiempo de dibujado */
void nel_stats_frame(const char *output_name, int64_t ns);
int64_t nel_stats_now_ns(void);

#endif
