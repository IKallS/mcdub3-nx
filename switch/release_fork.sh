#!/usr/bin/env bash
# The fork's Switch release (IKallS/mcdub3-nx): Remix, USA, deko3d.
#
#   bash switch/release_fork.sh            -> work-remix/release-fork/<version>/
#
# Builds, in devkitPro's container:
#   mcdub3remix-nx-usa.nro   the game, deko3d, with the short in-game menu
#                            (MC3_PUBLIC=ON: six options, the rest held)
#   mcdub3remix-nx.nro       the launcher as the updater (PUBLIC=1): it looks
#                            for a newer release of UPDATE_REPO, then starts
#                            the game; no options of its own
#   dkshaders.bin            the shader pack (make dkpack)
# and packs them as the SD folder (switch/mcdub3remix-nx/, with version.txt
# and an empty game-usa/ for the user's disc) in a zip, with the NSP (a
# home-menu forwarder to the launcher, title FORK_TITLE_ID) beside it when
# keys/prod.keys is there (never committed; NSPs are built locally only).
#
# The updater reads the release's assets by name: attach the two NROs and
# dkshaders.bin as they are, besides the zip and the NSP, and tag the
# release v<APP_VERSION> (config/remix/app.env).
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export MC3_GAME=remix GAME=remix NO_GAME=1
source tools/env.sh
mc3_app_env

UPDATE_REPO="${UPDATE_REPO:-IKallS/mcdub3-nx}"
FORK_TITLE_ID="${FORK_TITLE_ID:-01ceb51e4169d000}"     # 2026-12-17, the fork's own
FORK_AUTHOR="${FORK_AUTHOR:-IKallS}"
DIR="$MC3_SD_DIR"                                       # mcdub3remix-nx
OUT="$MC3_WORK/release-fork/$APP_VERSION"
STAGE_SD="$MC3_WORK/switch_sd_release"
rm -rf "$OUT" "$STAGE_SD"
mkdir -p "$OUT"

echo "== the game (deko3d, short menu)"
cat > "$MC3_WORK/release_game.sh" <<EOF
#!/usr/bin/env bash
set -euo pipefail
source "\$(pwd)/tools/env.sh"
export DEVKITPRO="\${DEVKITPRO:-/opt/devkitpro}" DEKO3D=1 MC3_PUBLIC=ON EDITION=usa
export BUILD_DIR="\$MC3_WORK/build-switch-release" SD_ROOT="$STAGE_SD"
if [ -f "\$BUILD_DIR/CMakeCache.txt" ]; then
    cmake -DDK_FLIPY_DEFAULT=1 "\$BUILD_DIR" >/dev/null
fi
bash switch/build.sh
# A first configure made the tree with the default (0, the picture upside
# down): set 1 and build again, which also stages the NRO again (v1.2.0's
# first package shipped the staged copy from before, upside down).
cmake -DDK_FLIPY_DEFAULT=1 "\$BUILD_DIR" >/dev/null
bash switch/build.sh
EOF
bash switch/docker_build.sh "$MC3_WORK/release_game.sh"
SRC="$STAGE_SD/switch/$DIR"
grep -q '^DK_FLIPY_DEFAULT:STRING=1' "$MC3_WORK/build-switch-release/CMakeCache.txt" \
    || mc3_fail "the release build is not DK_FLIPY_DEFAULT=1"
cmp -s "$SRC/$DIR-usa-deko3d.nro" "$MC3_WORK/build-switch-release/$MC3_APP.nro" \
    || mc3_fail "the staged NRO is not the one just built"
cp "$SRC/$DIR-usa-deko3d.nro" "$OUT/$DIR-usa.nro"
cp "$SRC/dkshaders.bin" "$OUT/dkshaders.bin"

echo "== the launcher (updater: $UPDATE_REPO)"
cat > "$MC3_WORK/release_launcher.sh" <<EOF
#!/usr/bin/env bash
export UPDATE_REPO="$UPDATE_REPO" LAUNCHER_PUBLIC=1 SD_ROOT="$STAGE_SD"
exec bash switch/build_launcher.sh
EOF
bash switch/docker_build.sh "$MC3_WORK/release_launcher.sh"
cp "$SRC/$DIR.nro" "$OUT/$DIR.nro"

echo "== the SD folder (zip)"
PK="$MC3_WORK/release-fork/pack"
rm -rf "$PK"
mkdir -p "$PK/switch/$DIR/game-usa"
cp "$OUT/$DIR.nro" "$OUT/$DIR-usa.nro" "$OUT/dkshaders.bin" "$PK/switch/$DIR/"
printf 'v%s\n' "$APP_VERSION" > "$PK/switch/$DIR/version.txt"
cat > "$PK/switch/$DIR/game-usa/COLOQUE_O_JOGO_AQUI.txt" <<'EOF'
Coloque aqui os arquivos do seu disco de Midnight Club 3: DUB Edition Remix
(Xbox, NTSC-U): o default.xbe e todas as outras pastas e arquivos dele.
Nenhum arquivo do jogo vem com este pacote.
EOF
python3 - "$PK" "$OUT/$DIR-$APP_VERSION.zip" <<'PY'
import os, sys, zipfile
root, out = sys.argv[1:3]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for d, _, files in os.walk(os.path.join(root, "switch")):
        rel = os.path.relpath(d, root)
        z.write(d, rel + "/")                      # empty folders too (game-usa/)
        for f in sorted(files):
            z.write(os.path.join(d, f), os.path.join(rel, f))
PY
rm -rf "$PK"

KEYS="${KEYS:-$MC3_REPO/keys/prod.keys}"
if [ -f "$KEYS" ]; then
    echo "== the NSP (forwarder to the launcher, title $FORK_TITLE_ID)"
    bash switch/nsp.sh prepare
    cat > "$MC3_WORK/release_nsp.sh" <<EOF
#!/usr/bin/env bash
export NSP_TARGET=launcher NSP_TITLE_ID="$FORK_TITLE_ID" NSP_AUTHOR="$FORK_AUTHOR" EDITION=usa
exec bash switch/nsp.sh
EOF
    KEYS="$KEYS" bash switch/docker_build.sh "$MC3_WORK/release_nsp.sh"
    cp "$MC3_WORK/nsp/$DIR-usa-$APP_VERSION.nsp" "$OUT/"
else
    echo "== no NSP: no keys at $KEYS (your console's prod.keys)"
fi

echo
(cd "$OUT" && sha256sum * | tee SHA256SUMS.txt)
echo "release v$APP_VERSION in $OUT"
