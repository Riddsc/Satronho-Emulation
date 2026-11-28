#!/usr/bin/env bash
# Archivos que el núcleo de GameCube y Wii (Dolphin) necesita en sistema/dolphin-emu/Sys: arreglos
# por juego (GameSettings), sombreadores, fuentes, la base de datos de juegos y lo de la Wii. Se bajan
# del repositorio del núcleo (libretro/dolphin, GPL-2.0 o posterior), en la misma versión que el núcleo.
# Uso: scripts/dolphin-sys.sh <carpeta_de_salida>   (normalmente assets/system/dolphin-emu/Sys)
set -euo pipefail
OUT="${1:?carpeta de salida}"
COMMIT="${DOLPHIN_SYS_COMMIT:-master}"
WORK="$(mktemp -d)"
git init -q "$WORK/d"
git -C "$WORK/d" remote add origin https://github.com/libretro/dolphin.git
git -C "$WORK/d" sparse-checkout set --no-cone /Data/Sys
git -C "$WORK/d" fetch -q --depth 1 --filter=blob:none origin "$COMMIT"
git -C "$WORK/d" checkout -q FETCH_HEAD
mkdir -p "$OUT"
# Sin los temas de la ventana de Dolphin (el hub tiene la suya) ni las listas de juegos en idiomas
# que la app no usa: así pesa la mitad.
tar -C "$WORK/d/Data/Sys" -cf - --exclude=./Themes --exclude='./wiitdb-de.txt' --exclude='./wiitdb-ja.txt' \
  --exclude='./wiitdb-ko.txt' --exclude='./wiitdb-nl.txt' --exclude='./wiitdb-ru.txt' --exclude='./wiitdb-zh_*' . | tar -C "$OUT" -xf -
du -sh "$OUT"
