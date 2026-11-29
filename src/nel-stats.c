// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: medidor de rendimiento opcional.
 * Con NEL_WM_STATS=1, cada 5 s escribe en el registro:
 *   fotogramas por segundo realmente dibujados, tiempo medio y máximo de dibujado
 *   (construir la escena + enviar a la pantalla) y la carga de la GPU (amdgpu).
 * Sin la variable no hace nada (una comprobación por fotograma).
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/util/log.h>
#include "nel-stats.h"

#define INTERVALO_NS (5LL * 1000000000LL)

static int activo = -1;
static int64_t inicio, suma, maximo;
static int fotogramas;

int64_t
nel_stats_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int
carga_gpu(void)
{
	FILE *f = fopen("/sys/class/drm/card0/device/gpu_busy_percent", "r");
	int v = -1;
	if (f) {
		if (fscanf(f, "%d", &v) != 1) {
			v = -1;
		}
		fclose(f);
	}
	return v;
}

void
nel_stats_frame(const char *output_name, int64_t ns)
{
	if (activo < 0) {
		const char *e = getenv("NEL_WM_STATS");
		activo = e && strcmp(e, "0") != 0;
	}
	if (!activo) {
		return;
	}
	int64_t ahora = nel_stats_now_ns();
	if (!inicio) {
		inicio = ahora;
	}
	fotogramas++;
	suma += ns;
	if (ns > maximo) {
		maximo = ns;
	}
	if (ahora - inicio >= INTERVALO_NS) {
		double seg = (double)(ahora - inicio) / 1e9;
		wlr_log(WLR_INFO, "nel-stats %s: %.1f fps, dibujado medio %.2f ms, máx %.2f ms, GPU %d %%",
			output_name ? output_name : "?", fotogramas / seg,
			(double)suma / fotogramas / 1e6, (double)maximo / 1e6, carga_gpu());
		inicio = ahora;
		suma = maximo = 0;
		fotogramas = 0;
	}
}
