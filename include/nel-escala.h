/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: cambiar el tamaño de una ventana en proporción (acción ResizeScale) */
#ifndef NEL_ESCALA_H
#define NEL_ESCALA_H
#include <stdbool.h>
#include <stdint.h>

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

/* Pastilla «Arrastrar» de la barra de título: pulsar (true = el clic es suyo), mover y soltar */
bool nel_escala_pulsar(struct view *view);
bool nel_escala_mover(void);
bool nel_escala_soltar(void);
bool nel_escala_arrastrando(void);
/* Rueda sobre la pastilla; durante 0,5 s la rueda sigue con esa ventana aunque la pastilla se mueva */
void nel_escala_rueda(struct view *view, double delta, uint32_t ms);
struct view *nel_escala_rueda_activa(uint32_t ms);

void nel_escala_view_destroy(struct view *view);

#endif
