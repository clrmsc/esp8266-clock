#!/bin/bash
# Локальный выпуск релиза (когда GitHub Actions недоступен): ./release.sh v1.1.0
# Собирает прошивку с версией из тега, ставит тег и выкладывает firmware.bin + version.txt в релиз.
set -euo pipefail
TAG="${1:?usage: ./release.sh vX.Y.Z}"
cd "$(dirname "$0")"
CLI="${ARDUINO_CLI:-$(command -v arduino-cli || echo "/Applications/Arduino IDE.app/Contents/Resources/app/lib/backend/resources/arduino-cli")}"
OUT="$(mktemp -d)"
trap 'git checkout -q -- version.h; rm -rf "$OUT"' EXIT

[ -z "$(git status --porcelain --untracked-files=no)" ] || { echo "есть незакоммиченные изменения"; exit 1; }
printf '#pragma once\n#define FW_VERSION "%s"\n' "$TAG" > version.h
"$CLI" compile --fqbn esp8266:esp8266:nodemcuv2:eesz=4M2M --output-dir "$OUT/build" .
cp "$OUT/build/esp8266-clock.ino.bin" "$OUT/firmware.bin"
printf '%s' "$TAG" > "$OUT/version.txt"

git tag "$TAG"
git push -q origin "$TAG"
gh release create "$TAG" "$OUT/firmware.bin" "$OUT/version.txt" --title "$TAG" --generate-notes
