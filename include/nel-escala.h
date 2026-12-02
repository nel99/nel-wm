/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: cambiar el tamaño de una ventana en proporción (acción ResizeScale) */
#ifndef NEL_ESCALA_H
#define NEL_ESCALA_H
#include <stdbool.h>

struct server;
struct view;

void nel_escala_init(struct server *server);

/* ¿Se puede escalar? (no: maximizada, pantalla completa, diálogo / tamaño fijo, sin salida) */
bool nel_escala_puede(struct view *view);

/* Porcentaje actual (100 = el máximo: el 90 % del área útil con la proporción de la ventana) */
double nel_escala_porcentaje(struct view *view);

/* Sube o baja «delta» puntos, encajando en múltiplos de 5 (ResizeScale delta="+5") */
void nel_escala_paso(struct view *view, int delta);

/* Lleva la ventana a «pct» % (ResizeScale to="100"); se aplica agrupado (un cambio cada 16 ms) */
void nel_escala_a(struct view *view, double pct);

void nel_escala_view_destroy(struct view *view);

#endif
