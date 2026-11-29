/* SPDX-License-Identifier: GPL-2.0-only */
/* Nel WM: efectos visuales sobre SceneFX (esquinas, sombras) */
#ifndef NEL_EFFECTS_H
#define NEL_EFFECTS_H
#include <stdbool.h>

struct view;

/* 0 = sin sombras, 1 = suaves, 2 = fuertes (<nel><shadows>, o dropShadows si no está) */
int nel_shadow_level(void);

/* ¿Lleva esquinas redondeadas esta ventana en su estado actual? */
bool nel_view_rounded(struct view *view);

/* Redondea las esquinas del contenido (superficies del cliente) según el estado de la ventana */
void nel_view_update_corners(struct view *view);

#endif
