#!/usr/bin/env bash
# Builds a StaticRecomp module (g<GAMEID>_recomp.dylib) for one GameCube game and one platform:
# DolRecomp turns the game's main.dol into C, then module-template compiles it with GXRuntime's
# CPU helpers into the native module the StaticRecomp CPU core loads.
#
# Usage: Tools/StaticRecomp/build-module.sh --dol main.dol --game-id GMSE01 \
#            --platform macos|xros|xrsimulator --out DIR [--dolrecomp PATH] [--jobs N]
#            [--cpu gekko|broadway] [--rel StaticR.rel --rel-base ADDR [--rel-bss ADDR]]
#            [--movable-rel FILE.rel ... [--rel-symbols DIR]]
#
#   --dol        the game's main.dol; extract it from your own disc image with
#                dolphin-tool extract -i <image> -o <dir>   (it is <dir>/sys/main.dol)
#   --game-id    the six-character disc ID (Dolphin's game list shows it)
#   --platform   macos: <UserDir>/StaticRecompModules on a Mac;
#                xros / xrsimulator: embed with Source/visionOS/Build-VisionOS.sh --module
#   --out        work directory: DolRecomp output and the module build go here
#   --dolrecomp  the DolRecomp executable (default: dolrecomp on PATH). Build it from the
#                DolRecomp commit RecompCore pins (fa0cf619e8d7eb8cba7eaf55267a12caaebb46aa),
#                with patches/dolrecomp-wii-rel.patch applied (every game: the flags used below).
#   --cpu        gekko (GameCube, default) or broadway (Wii)
#   --rel        a REL module to recompile into the module too (Wii games keep most of their
#                code there: Mario Kart Wii's files/rel/StaticR.rel)
#   --rel-base   the address the game loads that REL at (its header); --rel-bss the address of
#                its BSS, when the game allocates it apart. Dolphin's Agent Server list_modules
#                tool shows both for a running game. The recompiled REL runs natively only where
#                the game loads it there; elsewhere it falls back to the interpreter.
#   --movable-rel  a REL the game links wherever its allocator says (repeat for each; F-Zero GX's
#                fze.*.rel, and fze.main.rel, which the game assembles in memory: dump it with
#                STATICRECOMP_REL_DUMP_DIR/STATICRECOMP_REL_DUMP_PCS). rel_link.py links them all at
#                canonical addresses after main.dol, DolRecomp compiles them there, and their code
#                runs wherever the game links them. Not with --rel. Compressed RELs are given
#                unpacked: Sonic Adventure DX's _*.rel (SaCompGC) with sacomp_unpack.c.
#   --rel-symbols  per-module function symbols (dtk's <module>.txt and <module>.splits.txt), so
#                that functions only called through pointers get chunks of their own
#   --prune-entries  entries.py: drop the entry points no code resumes at, so that the compiler
#                optimizes across guest instructions (build-module.ps1 always does; on a PC the
#                module takes 15% fewer cycles). Needs an app with CPU ABI 5. Not tried on a Mac yet.
#
# The module contains recompiled game code: build it from your own disc, do not redistribute it.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
dol="" game_id="" platform="" out="" dolrecomp="dolrecomp" jobs="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"
cpu=gekko rel="" rel_base="" rel_bss="" rel_symbols="" prune=""
movable_rels=()
while [ "$#" -gt 0 ]; do
  case "$1" in
    --dol) dol="${2:?}"; shift ;;
    --game-id) game_id="${2:?}"; shift ;;
    --platform) platform="${2:?}"; shift ;;
    --out) out="${2:?}"; shift ;;
    --dolrecomp) dolrecomp="${2:?}"; shift ;;
    --jobs) jobs="${2:?}"; shift ;;
    --cpu) cpu="${2:?}"; shift ;;
    --rel) rel="${2:?}"; shift ;;
    --rel-base) rel_base="${2:?}"; shift ;;
    --rel-bss) rel_bss="${2:?}"; shift ;;
    --movable-rel) movable_rels+=("${2:?}"); shift ;;
    --rel-symbols) rel_symbols="${2:?}"; shift ;;
    --prune-entries) prune=1 ;;
    -h | --help) sed -n '2,39p' "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done
if [ -z "$dol" ] || [ -z "$game_id" ] || [ -z "$platform" ] || [ -z "$out" ]; then
  sed -n '2,39p' "$0" >&2
  exit 2
fi
if [ -n "$rel" ] && [ ${#movable_rels[@]} -gt 0 ]; then
  echo "--rel and --movable-rel do not mix" >&2
  exit 2
fi
if [ -n "$rel" ] && [ -z "$rel_base" ]; then
  echo "--rel needs --rel-base: the address the game loads the REL at" >&2
  exit 2
fi

if [ -z "${DEVELOPER_DIR:-}" ]; then
  DEVELOPER_DIR="$(xcode-select -p 2>/dev/null || true)"
  case "$DEVELOPER_DIR" in
    "" | *CommandLineTools*) DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer ;;
  esac
fi
export DEVELOPER_DIR

mkdir -p "$out"
out="$(cd "$out" && pwd)"
generated="$out/dolrecomp/generated"

image="$dol"
layout_args=()
if [ ${#movable_rels[@]} -gt 0 ]; then
  linked="$out/link/main_rels.dol"
  if [ ! -f "$linked.rels" ]; then
    echo "== rel_link.py: ${#movable_rels[@]} modules at canonical addresses"
    mkdir -p "$out/link"
    symbol_args=()
    if [ -n "$rel_symbols" ]; then symbol_args=(--symbols "$rel_symbols"); fi
    python3 "$here/rel_link.py" "$dol" "$linked" ${symbol_args[@]+"${symbol_args[@]}"} "${movable_rels[@]}"
  fi
  image="$linked"
  layout_args=(--rel-layout "$linked.rels" --rel-relocs "$linked.relocs")
fi

if [ ! -f "$generated/generated.h" ]; then
  echo "== DolRecomp: $image"
  rm -rf "$out/dolrecomp"
  mkdir -p "$out/dolrecomp"
  # The functions that are only reached through pointers are functions of their own (starts.py).
  if [ ${#movable_rels[@]} -gt 0 ]; then cp "$linked.funcs" "$out/dolrecomp/main.funcs"; fi
  python3 "$here/starts.py" "$image" "$out/dolrecomp/main.funcs" --add
  # --gamecube only skips DolRecomp's title database; --cpu picks GameCube or Wii code.
  # --direct-calls: calls between chunks run directly while the core has verified the target
  # chunk (patches/dolrecomp-wii-rel.patch), instead of a round trip through the core each time.
  "$dolrecomp" --gamecube --cpu "$cpu" "-j$jobs" --direct-calls --inline-cache-ops --function-chunks \
    --function-starts "$out/dolrecomp/main.funcs" ${layout_args[@]+"${layout_args[@]}"} "$image" "$out/dolrecomp"
fi
# module-template hashes the original text sections to verify each chunk at runtime.
cp "$image" "$generated/main.dol"
if [ ${#movable_rels[@]} -gt 0 ]; then
  cp "$linked.rels" "$generated/rel_canon.rels"
  cp "$linked.masks" "$generated/rel_canon.masks"
fi

rel_args=()
if [ -n "$rel" ]; then
  rel_generated="$out/dolrecomp-rel/generated"
  if [ ! -f "$rel_generated/rel_layout.txt" ]; then
    echo "== DolRecomp: $rel at $rel_base"
    rm -rf "$out/dolrecomp-rel"
    mkdir -p "$out/dolrecomp-rel"
    bss_args=()
    if [ -n "$rel_bss" ]; then bss_args=(--rel-bss "$rel_bss"); fi
    python3 "$here/starts.py" "$rel" "$out/dolrecomp-rel/rel.funcs" --base "$rel_base"
    # The REL's calls into main.dol run directly too (--extern-chunks: main.dol's chunks).
    "$dolrecomp" --gamecube --cpu "$cpu" "-j$jobs" --rel-base "$rel_base" ${bss_args[@]+"${bss_args[@]}"} \
      --direct-calls --inline-cache-ops --function-chunks --function-starts "$out/dolrecomp-rel/rel.funcs" \
      --extern-chunks "$generated/generated.h" "$rel" "$out/dolrecomp-rel"
  fi
  rel_args=(-DREL_GENERATED_DIR="$rel_generated")
fi

# Paired-single fast paths (psfast.py) for the functions psfast/<GAMEID>.txt lists: leaf functions
# whose paired-single arithmetic is worth running on NEON (a video decoder's transforms, say).
psfast_list="$here/psfast/$game_id.txt"
if [ -f "$psfast_list" ] && ! grep -q DOLRECOMP_CONTEXT "$generated/generated.h"; then
  # shellcheck disable=SC2046
  python3 "$here/psfast.py" --generated "$generated" $(grep -v '^#' "$psfast_list")
fi

if [ -n "$prune" ]; then
  python3 "$here/entries.py" --generated "$generated" --jobs "$jobs"
  if [ -n "$rel" ]; then python3 "$here/entries.py" --generated "$rel_generated" --jobs "$jobs"; fi
fi

platform_args=()
case "$platform" in
  macos) ;;
  xros | xrsimulator)
    platform_args=(-DCMAKE_SYSTEM_NAME=visionOS -DCMAKE_OSX_SYSROOT="$platform"
                   -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=2.0) ;;
  *) echo "unknown platform: $platform" >&2; exit 2 ;;
esac

# Games whose Dolphin settings maintain FPSCR[FPRF] (Data/Sys/GameSettings, by game ID or its first
# three characters) get GXRuntime's inline FPRF and scalar single fast paths; the others are faster
# without them.
# (No pipe: under pipefail, grep -q stopping at the first match fails the cat feeding it.)
fprf=OFF
settings="$here/../../Data/Sys/GameSettings"
for settings_file in "$settings/${game_id:0:3}.ini" "$settings/$game_id.ini"; do
  if [ -f "$settings_file" ] &&
      grep -qiE '^[[:space:]]*FPRF[[:space:]]*=[[:space:]]*True' "$settings_file"; then
    fprf=ON
  fi
done

build="$out/module-$platform"
echo "== Module g${game_id}_recomp for $platform (FPRF fast paths: $fprf)"
cmake -S "$here/module-template" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DGAME_ID="$game_id" -DGENERATED_DIR="$generated" -DMODULE_FAST_FPRF="$fprf" \
  ${platform_args[@]+"${platform_args[@]}"} ${rel_args[@]+"${rel_args[@]}"}
cmake --build "$build" -j "$jobs"
echo "== Built $build/g${game_id}_recomp.dylib"
