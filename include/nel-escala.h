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
bool nel_escala_pulsar(struct view *view, uint32_t ms);
bool nel_escala_mover(void);
bool nel_escala_soltar(void);
bool nel_escala_arrastrando(void);
/* Pastilla dibujada por la propia app: órdenes «escala pulsar APP_ID» / «escala paso APP_ID ±1» de la FIFO */
void nel_escala_orden(const char *s);
bool nel_escala_arrastre_de_app(void);
/* Rueda sobre la pastilla; durante 0,5 s la rueda sigue con esa ventana aunque la pastilla se mueva */
void nel_escala_rueda(struct view *view, double delta, uint32_t ms);
struct view *nel_escala_rueda_activa(uint32_t ms);

/* Pastilla flotante (mantener Super): la ventana cuya pastilla está en (x, y), o NULL */
struct view *nel_escala_flotante_en(double x, double y);
/* Teclado: Super pulsado/suelto (cualquier otra tecla cancela la pastilla flotante) */
void nel_escala_tecla(uint32_t sym, bool pulsada);

/* Al abrir una ventana: su tamaño inicial (para el doble clic) */
void nel_escala_primer_mapeo(struct view *view);
/*
 * Tamaño recordado (contenido) para esta app, ya encajado en su pantalla; false si no hay o no procede
 * (diálogos / tamaño fijo, «remember» desactivado)
 */
bool nel_escala_recordado(struct view *view, const char *app_id, int min_w, int min_h,
	int max_w, int max_h, int *w, int *h);

/*
 * Tamaño Nel al abrir (contenido) cuando la app no tiene uno recordado: <nel><open height ratio> (alto = % del
 * área útil con la barra de título, ancho = alto × ratio), nunca bajo su mínimo ni sobre su máximo; false si no
 * procede (desactivado, diálogo, tamaño fijo)
 */
bool nel_escala_tamano_abrir(struct view *view, int min_w, int min_h, int max_w, int max_h, int *w, int *h);
/* Al mapear por primera vez (ventanas sin padre): encoger a la forma Nel si la app pidió más; nunca agrandar */
void nel_escala_encoger_al_abrir(struct view *view, int max_w, int max_h);

/* Cancelar todo lo visible (arrastre, guías, pastilla flotante): p. ej. al bloquear la pantalla */
void nel_escala_cancelar(void);

void nel_escala_view_destroy(struct view *view);

#endif
