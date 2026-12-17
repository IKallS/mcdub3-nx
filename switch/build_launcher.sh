#!/usr/bin/env bash
# Build the Switch launcher (switch/launcher/) and stage it beside the game:
#
#   <SD>/switch/<MC3_SD_DIR>/<MC3_SD_DIR>.nro    open this one from hbmenu
#
# It picks a preset or the picture options, writes them to the game's
# <MC3_APP>_env.txt and starts <MC3_SD_DIR>-<edition>.nro (envSetNextLoad).
# Run through switch/docker_build.sh (make launcher), like switch/build.sh.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../tools/env.sh"
mc3_app_env

export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
SD="${SD_ROOT:-$MC3_WORK/switch_sd}"
SRC="$MC3_REPO/switch/launcher"              # builds in there (gitignored)
EDITION="${EDITION:-$(mc3_lift_edition)}"
ICON="$MC3_WORK/icons/switch-${EDITION:-usa}.jpg"
[ -f "$ICON" ] || ICON=""

# MC3_GAME_TITLE "Midnight Club 3: DUB Edition Remix" -> header and subtitle
TITLE="${MC3_GAME_TITLE%%:*}"
SUBTITLE="${MC3_GAME_TITLE#*: }"
[ "$SUBTITLE" != "$MC3_GAME_TITLE" ] || SUBTITLE=""

# The names are compiled in: rebuild from scratch each time (it is small).
make -C "$SRC" clean >/dev/null
make -C "$SRC" -j"$(nproc)" \
    APP_TITLE="$MC3_SHORT_NAME" APP_AUTHOR="mcdub3-nx" APP_VERSION="$APP_VERSION" \
    ICON="$ICON" \
    LAUNCHER_TITLE="$TITLE" LAUNCHER_SUBTITLE="$SUBTITLE" \
    LAUNCHER_APP="$MC3_APP" LAUNCHER_DIR="$MC3_SD_DIR" \
    UPDATE_REPO="${UPDATE_REPO:-}" PUBLIC="${LAUNCHER_PUBLIC:-0}" FIXED_DIR="${LAUNCHER_FIXED_DIR:-0}"

DEST="$SD/switch/$MC3_SD_DIR"
mkdir -p "$DEST"
cp "$SRC/launcher.nro" "$DEST/$MC3_SD_DIR.nro"
echo
echo "staged $DEST/$MC3_SD_DIR.nro ($(stat -c %s "$DEST/$MC3_SD_DIR.nro") bytes): open it from hbmenu"
