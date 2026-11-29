#!/bin/sh
# Nel WM — compilar con la wlroots 0.18 de Debian 13 y empaquetar como .deb
#   nel/construir-deb.sh [carpeta-salida]     (por defecto ../build-deb)
# Dependencias: sudo apt install $(cat nel/dependencias-compilacion.txt)
set -eu
RAIZ=$(cd "$(dirname "$0")/.." && pwd)
SALIDA=${1:-$RAIZ/build-deb}
VER=$(sed -n "s/.*-DNEL_WM_VERSION=\"\([^\"]*\)\".*/\1/p" "$RAIZ/meson.build")
REV=${NEL_WM_REV:-1}
B=$RAIZ/build-nel
cd "$RAIZ"
rm -rf "$B"
meson setup "$B" --prefix=/usr --buildtype=release \
  -Dxwayland=enabled -Dsvg=enabled -Dicon=enabled -Dnls=enabled -Dman-pages=disabled
meson compile -C "$B"

P=$(mktemp -d)
install -Dm755 "$B/nel-wm" "$P/usr/bin/nel-wm"
strip --strip-unneeded "$P/usr/bin/nel-wm"
install -Dm644 nel/nel-wm.desktop "$P/usr/share/wayland-sessions/nel-wm.desktop"
install -Dm644 LICENSE "$P/usr/share/doc/nel-wm/copyright"
mkdir -p "$P/DEBIAN"
# dependencias reales del binario (dpkg-shlibdeps necesita un debian/control)
T=$(mktemp -d); mkdir -p "$T/debian"; printf 'Source: nel-wm\n\nPackage: nel-wm\nArchitecture: amd64\n' > "$T/debian/control"
LIBS=$(cd "$T" && dpkg-shlibdeps -O "$P/usr/bin/nel-wm" 2>/dev/null | sed -n 's/^shlibs:Depends=//p'); rm -rf "$T"
[ -n "$LIBS" ] || { echo "dpkg-shlibdeps no devolvió dependencias" >&2; exit 1; }
TAM=$(du -sk "$P/usr" | cut -f1)
cat > "$P/DEBIAN/control" <<X
Package: nel-wm
Version: $VER-$REV
Section: x11
Priority: optional
Architecture: amd64
Maintainer: Manuel Gonzalez Pires <nel-os@localhost>
Installed-Size: $TAM
Depends: labwc, xwayland, $LIBS
Homepage: https://github.com/nel99/nel-wm
Description: Nel WM, gestor de ventanas de Nel OS (fork de labwc)
 Compositor Wayland de Nel OS basado en labwc $(sed -n "s/^  version: '\(.*\)',/\1/p" meson.build | head -1).
 Usa la misma configuración que labwc (/etc/nel/labwc, ~/.config/labwc)
 y sus traducciones; labwc queda instalado como plan B.
X
mkdir -p "$SALIDA"
dpkg-deb --root-owner-group --build "$P" "$SALIDA/nel-wm_${VER}-${REV}_amd64.deb"
rm -rf "$P"
echo "✓ $SALIDA/nel-wm_${VER}-${REV}_amd64.deb"
