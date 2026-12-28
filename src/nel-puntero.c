// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nel WM: dónde está el puntero y si se está escribiendo.
 *
 * $XDG_RUNTIME_DIR/nel/puntero-$WAYLAND_DISPLAY (solo del usuario, 0600), 32 bytes para leer con mmap:
 *   u32 magia «NELP» · u32 versión · i32 x · i32 y (coordenadas del escritorio) · i64 movido · i64 escrito
 *   (los dos en ms de CLOCK_MONOTONIC; 0 = nunca)
 *
 * Wayland no cuenta esto a un programa cuando el puntero o el teclado están en otra ventana; el ñu de Nel IA lo
 * necesita para mirar al ratón, dejarse arrastrar sin temblar y volverse transparente mientras se escribe.
 * NUNCA se guarda qué tecla es ni en qué programa, y «escrito» cambia como mucho cada 250 ms: no sirve para medir el
 * ritmo entre teclas. Con la pantalla bloqueada no se apunta nada. Son escrituras en memoria: no despierta a nadie.
 */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/util/log.h>
#include "labwc.h"
#include "nel-bloqueo.h"
#include "nel-puntero.h"

#define MAGIA 0x504c454eu	/* «NELP» */
#define GRANO_MS 250

struct datos {
	uint32_t magia, version;
	int32_t x, y;
	int64_t movido, escrito;
};
_Static_assert(sizeof(struct datos) == 32, "lo lee nel-ia-nu tal cual");

static struct {
	char ruta[512];
	struct datos *d;
} P;

static int64_t
ahora_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void
nel_puntero_movido(struct server *server)
{
	if (!P.d || nel_bloqueada(server)) {
		return;
	}
	__atomic_store_n(&P.d->x, (int32_t)lround(server->seat.cursor->x), __ATOMIC_RELAXED);
	__atomic_store_n(&P.d->y, (int32_t)lround(server->seat.cursor->y), __ATOMIC_RELAXED);
	__atomic_store_n(&P.d->movido, ahora_ms(), __ATOMIC_RELEASE);
}

void
nel_puntero_tecla(struct server *server)
{
	if (!P.d || nel_bloqueada(server)) {
		return;
	}
	int64_t t = ahora_ms() / GRANO_MS * GRANO_MS;
	__atomic_store_n(&P.d->escrito, t, __ATOMIC_RELEASE);
}

void
nel_puntero_init(struct server *server)
{
	(void)server;
	const char *run = getenv("XDG_RUNTIME_DIR");
	const char *wd = getenv("WAYLAND_DISPLAY");
	if (!run || !wd) {
		return;
	}
	snprintf(P.ruta, sizeof(P.ruta), "%s/nel", run);
	mkdir(P.ruta, 0700);
	snprintf(P.ruta, sizeof(P.ruta), "%s/nel/puntero-%s", run, wd);
	/* uno nuevo cada vez: quien tenga abierto el de una sesión anterior no lee este por error */
	unlink(P.ruta);
	int fd = open(P.ruta, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		wlr_log_errno(WLR_ERROR, "nel-puntero: no se puede crear %s", P.ruta);
		return;
	}
	void *m = MAP_FAILED;
	if (ftruncate(fd, sizeof(struct datos)) == 0) {
		m = mmap(NULL, sizeof(struct datos), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	}
	close(fd);
	if (m == MAP_FAILED) {
		wlr_log_errno(WLR_ERROR, "nel-puntero: mmap");
		unlink(P.ruta);
		return;
	}
	P.d = m;
	P.d->version = 1;
	__atomic_store_n(&P.d->magia, MAGIA, __ATOMIC_RELEASE);
}

void
nel_puntero_fin(void)
{
	if (!P.d) {
		return;
	}
	munmap(P.d, sizeof(struct datos));
	P.d = NULL;
	unlink(P.ruta);
}
