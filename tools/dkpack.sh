#!/usr/bin/env bash
# The deko3d shader pack, work-<game>/dkshaders.bin (docs/decisions/0011).
#
#   make dkpack [PROGCACHE="a.bin b.bin"]
#
# Every program the progcache files list (default: work-<game>/progcache*.bin
# and work-<game>/progcache/*.bin, e.g. ones pulled from the card) becomes
# uam-ready GLSL (tools/dkpack/dkgen.c), is compiled to DKSH by uam in
# devkitPro's pinned container, and goes into the pack as one record per
# stage: u32 magic "KHSK", u32 stage (0 vertex, 1 fragment), u64 key
# (nv2a_dk_key of the text), u32 size, u32 0, then the DKSH, padded to 8.
# Sources and binaries are kept in work-<game>/dkpack/: a rerun compiles only
# what is new. make switch DEKO3D=1 stages the pack beside the NRO.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

OUT="$MC3_WORK/dkpack"
mkdir -p "$OUT/src" "$OUT/bin"
SRC="$XBOXRECOMP_DIR/src"

if [ -n "${PROGCACHE:-}" ]; then
    read -r -a CACHES <<< "$PROGCACHE"
else
    shopt -s nullglob
    CACHES=("$MC3_WORK"/progcache*.bin "$MC3_WORK"/progcache/*.bin)
    shopt -u nullglob
fi
[ "${#CACHES[@]}" -gt 0 ] || mc3_fail "no progcache.bin in $MC3_WORK: run the game once (make run), or pass PROGCACHE="

cc -O1 -w -I"$SRC/nv2a_gl" -I"$SRC/nv2a_dk" -I"$SRC" \
    "$MC3_REPO/tools/dkpack/dkgen.c" "$SRC/nv2a_gl/gl_vsh.c" "$SRC/nv2a_gl/gl_psh.c" \
    -o "$OUT/dkgen" -lm
"$OUT/dkgen" "$OUT/src" "${CACHES[@]}"

# The present passes (tools/dkpack/post): fixed keys; one changed is compiled again.
for f in "$MC3_REPO"/tools/dkpack/post/*.vert "$MC3_REPO"/tools/dkpack/post/*.frag; do
    b=$(basename "$f")
    if ! cmp -s "$f" "$OUT/src/$b"; then
        cp "$f" "$OUT/src/$b"
        rm -f "$OUT/bin/$b.dksh"
    fi
done

# uam: only sources without a binary yet.
IMG=$(cat "$MC3_REPO/switch/devkitpro-image")
docker run --rm -u "$(id -u):$(id -g)" -v "$OUT:/w" -w /w "$IMG" bash -c '
ok=0; fail=0
for f in src/*.vert src/*.frag; do
  [ -e "$f" ] || continue
  b=$(basename "$f")
  [ -s "bin/$b.dksh" ] && continue
  if /opt/devkitpro/tools/bin/uam -s "${b##*.}" -o "bin/$b.dksh" "$f" > "bin/$b.log" 2>&1; then
    ok=$((ok+1)); rm -f "bin/$b.log"
  else
    fail=$((fail+1)); rm -f "bin/$b.dksh"
  fi
done
echo "uam: $ok compiled, $fail failed"
'
if ls "$OUT"/bin/*.log >/dev/null 2>&1; then
    echo "  failed (logs in ${OUT#$MC3_REPO/}/bin/*.log):"
    grep -h -m1 -iE 'error' "$OUT"/bin/*.log | sort | uniq -c | sort -rn | head -10
fi

python3 -I - "$OUT/bin" "$MC3_WORK/dkshaders.bin" <<'PY'
import os, struct, sys
src, dst = sys.argv[1], sys.argv[2]
n = 0
with open(dst + ".tmp", "wb") as o:
    for name in sorted(os.listdir(src)):
        if not name.endswith(".dksh"):
            continue
        key, stage = name[:-5].split(".")
        data = open(os.path.join(src, name), "rb").read()
        o.write(struct.pack("<IIQII", 0x4B53484B, 0 if stage == "vert" else 1,
                            int(key, 16), len(data), 0))
        o.write(data + b"\0" * (-len(data) % 8))
        n += 1
os.replace(dst + ".tmp", dst)
print(f"dkshaders.bin: {n} shaders, {os.path.getsize(dst)} bytes")
PY
