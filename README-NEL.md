# Nel WM

Gestor de ventanas (compositor Wayland) de **Nel OS**. Fork de [labwc](https://github.com/labwc/labwc) 0.8.3,
compilado con la wlroots 0.18 de Debian 13 (trixie). Licencia GPL-2.0, como labwc.

Por ahora se comporta igual que labwc: mismo `rc.xml` (`/etc/nel/labwc`, `~/.config/labwc`), mismas traducciones.
Cambios respecto a labwc 0.8.3: el ejecutable se llama `nel-wm` y `nel-wm --version` lo indica.

- Rama de trabajo: `nel-wm` (desde la etiqueta `0.8.3`).
- Compilar y empaquetar: `sudo apt install $(cat nel/dependencias-compilacion.txt)` y `nel/construir-deb.sh`.
- Se publica en el repositorio apt de Nel (https://nel99.github.io/nel-apt) como `nel-wm`.
