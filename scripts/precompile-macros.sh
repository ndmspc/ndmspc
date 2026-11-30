#!/usr/bin/env bash
#
# Precompile the read-only tool macros into ACLiC shared libraries.
#
# A room starts by executing its tool macros through cling. The installed tools never change at
# runtime, so an image can carry the result of that compile once instead of paying for it on every
# cold start. The server (NUtils::ExecMacro) loads a library when its manifest matches the running
# ROOT and the macro's size and mtime, and interprets the macro otherwise.
#
# Usage:
#   precompile-macros.sh [--strict] [--manifest-only] [--build-libs] [macro-dir]
#
# macro-dir defaults to ${NDMSPC_ROOT:-/usr/share/ndmspc}/tools. The cache is written beside
# it as .precompiled/<gROOT->GetVersionInt()>/{precompiled.json,<tool>.so,<tool>_C.so,...}. Macros
# whose entry function is not the file stem with no arguments, or that cannot be compiled, are
# skipped; the runtime then interprets them. --strict makes a skip a failure (for a release gate).
#
# The plain `<tool>.so` libraries are what the server loads: a real shared library, which ROOT loads
# in tens of milliseconds instead of the seconds an ACLiC library costs (that one re-parses the macro
# source on every load). CMake builds them (`NdmspcToolLibrary`); this script records them in the
# manifest. `--build-libs` compiles them here instead, for a tree CMake did not build.
#
# --manifest-only compiles nothing: it rewrites precompiled.json from the libraries already in the
# cache and the size/mtime of the macros in macro-dir. An image build compiles in a builder stage
# (where a compiler is installed) and runs this mode after the RPMs install the macros, so the
# manifest matches the installed files without putting a compiler in the runtime image.

set -u

# shellcheck source=lib-portable.sh disable=SC1091
source "$(dirname "${BASH_SOURCE[0]}")/lib-portable.sh" || {
  echo "precompile-macros.sh: cannot read lib-portable.sh beside this script" >&2
  exit 1
}
# A missing helper is not something to carry on from: it is what made the manifest record empty
# `size`/`mtime` (an unquoted empty expansion), which is invalid JSON, so every macro silently fell
# back to being interpreted. Fail here, where the cause is visible, instead of at load time.
for helper in ndmspc_stat_size_mtime ndmspc_realpath; do
  command -v "$helper" >/dev/null 2>&1 || {
    echo "precompile-macros.sh: '$helper' is undefined: is lib-portable.sh installed?" >&2
    exit 1
  }
done

STRICT=0
MANIFEST_ONLY=0
# Build the plain tool libraries here rather than taking CMake's. Needed only where CMake does not
# build this tree (an installed RPM layout with a compiler present); the normal paths - a developer's
# build and the container image - get the libraries from the CMake target.
PLAIN_ONLY_REBUILD=0
# `--beside` keeps the cache in the macro tree instead of the per-user directory (see below).
BESIDE=0
MACRO_DIR=""

while [ $# -gt 0 ]; do
  case "$1" in
    --strict) STRICT=1 ;;
    --manifest-only) MANIFEST_ONLY=1 ;;
    --build-libs) PLAIN_ONLY_REBUILD=1 ;;
    --beside) BESIDE=1 ;;
    -h|--help)
      sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    -*)
      echo "precompile-macros.sh: unknown option '$1'" >&2
      exit 2
      ;;
    *)
      if [ -n "$MACRO_DIR" ]; then
        echo "precompile-macros.sh: more than one macro directory given" >&2
        exit 2
      fi
      MACRO_DIR="$1"
      ;;
  esac
  shift
done

if [ -z "$MACRO_DIR" ]; then
  MACRO_DIR="${NDMSPC_ROOT:-/usr/share/ndmspc}/tools"
fi

if [ ! -d "$MACRO_DIR" ]; then
  echo "precompile-macros.sh: macro directory '$MACRO_DIR' does not exist" >&2
  exit 1
fi

MACRO_DIR="$(ndmspc_realpath "$MACRO_DIR")"

if ! command -v root >/dev/null 2>&1; then
  echo "precompile-macros.sh: 'root' is not in PATH" >&2
  exit 1
fi

VERSION=$(root -b -q -l -e 'printf("%d\n", gROOT->GetVersionInt());' 2>/dev/null | tr -dc '0-9')
if [ -z "$VERSION" ]; then
  echo "precompile-macros.sh: cannot read gROOT->GetVersionInt()" >&2
  exit 1
fi

PREFIX="$(ndmspc_realpath "$MACRO_DIR/..")"
# ACLiC builds `<build dir>/<the macro's path>`, mirroring however the macro was named - an absolute
# path included - so its output never lands where this script wants it directly. It is pointed at a
# directory **inside the cache that persists between runs**: that is what lets it compare the library
# against the source and skip a rebuild (`CompileMacro` does, the way `.L macro.C+` does). The library
# is then copied out flat, preserving its timestamp, to the layout `NUtils::PrecompiledMacro` reads.
SOURCE_ROOT="$MACRO_DIR"
cd "$SOURCE_ROOT" || {
  echo "precompile-macros.sh: cannot enter '$SOURCE_ROOT'" >&2
  exit 1
}
: "${ROOT_INCLUDE_PATH:=}"
: "${LD_LIBRARY_PATH:=}"
for dir in "$PREFIX/build/include" "$PREFIX/include" /usr/include; do
  if [ -d "$dir/ndmspc" ]; then
    case ":$ROOT_INCLUDE_PATH:" in
      *":$dir:"*) ;;
      *) ROOT_INCLUDE_PATH="${ROOT_INCLUDE_PATH:+$ROOT_INCLUDE_PATH:}$dir" ;;
    esac
  fi
done
export ROOT_INCLUDE_PATH

for dir in "$PREFIX/lib" "$PREFIX/lib64" /usr/lib64; do
  if [ -e "$dir/libNdmspcCore.so" ]; then
    case ":$LD_LIBRARY_PATH:" in
      *":$dir:"*) ;;
      *) LD_LIBRARY_PATH="${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}$dir" ;;
    esac
  fi
done
export LD_LIBRARY_PATH

# Generated state goes to the per-user directory, not into the macro tree: an installation may not let
# a server write beside its data, and what it ships is not where its runtime state belongs. The server
# resolves the same path (`NUtils::ToolCacheDir`: $NDMSPC_USER_DIR, else $XDG_DATA_HOME/ndmspc, else
# $HOME/.local/share/ndmspc, per ROOT version). `--beside` keeps the old layout for a checkout that
# wants its libraries next to its sources, and an explicit `NDMSPC_MACRO_PRECOMPILED_DIR` wins.

# Resolve the cache the way the server does, so a script run and a server run agree on one directory.
if [ -n "${NDMSPC_MACRO_PRECOMPILED_DIR:-}" ]; then
  CACHE_DIR="$NDMSPC_MACRO_PRECOMPILED_DIR"
elif [ "$BESIDE" -eq 1 ]; then
  CACHE_DIR="$MACRO_DIR/.precompiled/$VERSION"
else
  if [ -n "${NDMSPC_USER_DIR:-}" ]; then
    user_dir="$NDMSPC_USER_DIR"
  elif [ -n "${XDG_DATA_HOME:-}" ]; then
    user_dir="$XDG_DATA_HOME/ndmspc"
  elif [ -n "${HOME:-}" ]; then
    user_dir="$HOME/.local/share/ndmspc"
  else
    user_dir="/tmp/ndmspc-$(id -u)"
  fi
  CACHE_DIR="$user_dir/tools/$VERSION"
fi
# Where ACLiC is told to build. Inside the cache, so it survives between runs and can recognise a
# library it already built (`CompileMacro` reuses it when the source is not newer); hidden, and never
# read by the server, which only looks at the flat `<stem>_C.so` beside the manifest.
BUILD_DIR="$CACHE_DIR/.aclic"
# The C++ compiler the plain-library stage falls back to when CMake has no build tree; the libraries
# themselves are CMake targets (`NdmspcToolLibrary`), so this is only ever a last resort.
CXX_PLAIN="${CXX:-g++}"

# Where CMake builds, and where its tool libraries land. `NDMSPC_CMAKE_BUILD_DIR` names the tree (a
# caller such as `make.sh` knows it); the libraries themselves are written by `NdmspcToolLibrary` into
# the *source* tree's tools/.precompiled/<root>, which is `$PREFIX/tools/.precompiled/<root>` for a
# source-tree install - so it is the same place this script records into, and only the copy for an
# installed layout differs.
BUILD_DIR_CMAKE="${NDMSPC_CMAKE_BUILD_DIR:-}"
# `NdmspcToolLibrary` writes into the **source** tree's `tools/.precompiled/<root>`, which is the
# sibling of the build directory - not the installed `share/ndmspc/tools` this script may be pointed
# at. For a source-tree install the two are different paths, so ask the build tree where its source
# is rather than assuming.
CMAKE_SOURCE_DIR=""
if [ -n "$BUILD_DIR_CMAKE" ] && [ -f "$BUILD_DIR_CMAKE/CMakeCache.txt" ]; then
  CMAKE_SOURCE_DIR=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$BUILD_DIR_CMAKE/CMakeCache.txt")
fi
CMAKE_TOOL_LIB_DIR="${CMAKE_SOURCE_DIR:-$PREFIX}/tools/.precompiled/$VERSION"

mkdir -p "$CACHE_DIR" "$BUILD_DIR"

ENTRIES=$(mktemp "${TMPDIR:-/tmp}/ndmspc-precompile-json.XXXXXX")
trap 'rm -rf "$ENTRIES"' EXIT
: > "$ENTRIES"

TOTAL=0
BUILT=0
FAILED=0

for macro in $(find "$MACRO_DIR" -maxdepth 1 -type f -name '*.C' | sort); do
  name=$(basename "$macro")
  stem=${name%.C}
  TOTAL=$((TOTAL + 1))

  if ! grep -Eq "^[[:space:]]*(void|int)[[:space:]]+$stem[[:space:]]*\([[:space:]]*\)" "$macro"; then
    echo "precompile-macros.sh: skipping '$name' (no no-argument '$stem()' entry)" >&2
    FAILED=$((FAILED + 1))
    continue
  fi

  # --- the plain library: what the server actually loads -------------------------------
  # An ACLiC library carries a dictionary whose payload is `#include "<macro>.C"`, so ROOT re-parses
  # the whole macro (all its includes, and every ndmspc header they pull in) on *every* load: 2.6-8.4
  # seconds for the bundled tools, measured. A plain shared library has no such payload - cling only
  # binds the exported symbol - and loads in tens of milliseconds. Same source, same contract: a tool
  # is still an ordinary macro.
  #
  # CMake builds these (see `NdmspcToolLibrary` and the root CMakeLists): the platform's
  # shared-library flags, its `.so`/`.dylib` suffix and the RPATH that finds libNdmspcCore at run time
  # are CMake's to get right, not a compiler command line written here. This script only *records*
  # them - and, on a tree CMake has not built into (an image that installs prebuilt RPMs), the
  # libraries come from the build stage and are simply not rewritten.
  PLAIN=""
  # `NdmspcToolBrowser.so` for `toolBrowser.C` - what `NdmspcToolLibrary` (and the server's own
  # runtime build) names the library: the prefix, then the macro's name with its first letter
  # capitalised so the two read as separate words.
  lib_stem="Ndmspc$(printf '%s' "${stem:0:1}" | tr '[:lower:]' '[:upper:]')${stem:1}"
  for candidate in "$CACHE_DIR/$lib_stem.so" "$CACHE_DIR/$lib_stem.dylib"; do
    [ -f "$candidate" ] && PLAIN="$candidate" && break
  done
  plain_built=0
  [ -n "$PLAIN" ] && plain_built=1
  if [ "$PLAIN_ONLY_REBUILD" -eq 1 ] && [ -f "$BUILD_DIR_CMAKE/CMakeCache.txt" ]; then
    # Build the target CMake already defines, so the compiler command line, the platform's
    # shared-library flags and the RPATH stay CMake's business. `--target` builds only that one tool,
    # and CMake itself decides whether it is up to date.
    ${CMAKE:-cmake} --build "$BUILD_DIR_CMAKE" --target "ndmspc_tool_$stem" >"$CACHE_DIR/$stem.log" 2>&1
    for candidate in "$CMAKE_TOOL_LIB_DIR/$lib_stem.so" "$CMAKE_TOOL_LIB_DIR/$lib_stem.dylib"; do
      [ -f "$candidate" ] && cp -p "$candidate" "$CACHE_DIR/" && PLAIN="$CACHE_DIR/$(basename "$candidate")" && break
    done
    if [ -n "$PLAIN" ]; then
      plain_built=1
      echo "precompile-macros.sh: built '$name' -> $(basename "$PLAIN") via CMake"
    else
      echo "precompile-macros.sh: skipping '$name' plain library (CMake target failed; the ACLiC one is used)" >&2
      tail -n 10 "$CACHE_DIR/$stem.log" >&2
    fi
    rm -f "$CACHE_DIR/$stem.log"
  fi

  if [ "$MANIFEST_ONLY" -eq 1 ]; then
    if [ "$plain_built" -eq 0 ] && [ ! -f "$CACHE_DIR/${stem}_C.so" ]; then
      echo "precompile-macros.sh: skipping '$name': no precompiled library in $CACHE_DIR" >&2
      FAILED=$((FAILED + 1))
      continue
    fi
  else
    # ACLiC is pointed at BUILD_DIR (inside the cache, so it persists) and named the macro by its
    # path. It mirrors that path underneath, and — because the built library is still there from the
    # last run — it compares the two and loads instead of rebuilding when the source is not newer.
    # That is the `.L macro.C+` check; only the copy below is this script's own.
    LOG="$CACHE_DIR/$stem.log"
    before=""
    if [ -f "$CACHE_DIR/${stem}_C.so" ]; then
      before=$(ndmspc_stat_size_mtime "$CACHE_DIR/${stem}_C.so")
    fi
    if ! root -b -q -l -e "gSystem->CompileMacro(\"$macro\",\"k\",\"\",\"$BUILD_DIR\")" >"$LOG" 2>&1; then
      # ACLiC's return value is 1 even on a successful build (it propagates the expression's value),
      # so the produced library, not the exit status, decides.
      :
    fi

    so=$(find "$BUILD_DIR" -type f -name "${stem}_C.so" -print -quit)
    if [ -z "$so" ]; then
      echo "precompile-macros.sh: skipping '$name': ACLiC did not produce ${stem}_C.so" >&2
      tail -n 20 "$LOG" >&2
      FAILED=$((FAILED + 1))
      continue
    fi

    # Copied with its timestamp, so a reader comparing the two sees the same "not newer" answer ACLiC
    # just gave.
    cp -p "$so" "$CACHE_DIR/${stem}_C.so"
    pcm=$(find "$BUILD_DIR" -type f -name "${stem}_C_ACLiC_dict_rdict.pcm" -print -quit)
    if [ -n "$pcm" ]; then
      cp -p "$pcm" "$CACHE_DIR/"
    fi

    after=$(ndmspc_stat_size_mtime "$CACHE_DIR/${stem}_C.so")
    if [ -n "$before" ] && [ "$before" = "$after" ]; then
      echo "precompile-macros.sh: '$name' is up to date"
    else
      echo "precompile-macros.sh: compiled '$name' -> ${stem}_C.so"
    fi
    rm -f "$LOG"
  fi

  read -r size mtime <<< "$(ndmspc_stat_size_mtime "$macro")"
  # Guarded rather than only checked above: an empty value here writes `"size": ,` — a manifest no
  # reader can parse, which turns every precompiled macro back into an interpreted one. Skipping the
  # record keeps the manifest valid, and the macro is then simply not in the cache.
  if ! [[ "${size:-}" =~ ^[0-9]+$ && "${mtime:-}" =~ ^[0-9]+$ ]]; then
    echo "precompile-macros.sh: skipping '$name': cannot read its size/mtime" >&2
    FAILED=$((FAILED + 1))
    continue
  fi
  if [ "$BUILT" -gt 0 ]; then
    printf ',\n' >> "$ENTRIES"
  fi
  # The plain library is what the server loads when it exists - it is the fast path. The ACLiC one is
  # recorded as the fallback for a macro the plain build could not handle. The library's real name is
  # written out (`.so` or `.dylib`), so a manifest says exactly what it means.
  if [ "$plain_built" -eq 1 ]; then
    printf '    "%s": {"library": "%s", "entry": "%s", "kind": "plain", "size": %s, "mtime": %s}' \
      "$name" "$(basename "$PLAIN")" "$stem" "$size" "$mtime" >> "$ENTRIES"
  else
    printf '    "%s": {"library": "%s_C.so", "entry": "%s", "kind": "aclic", "size": %s, "mtime": %s}' \
      "$name" "$stem" "$stem" "$size" "$mtime" >> "$ENTRIES"
  fi
  BUILT=$((BUILT + 1))
  if [ "$MANIFEST_ONLY" -eq 1 ]; then
    echo "precompile-macros.sh: recorded '$name' -> $([ "$plain_built" -eq 1 ] && basename "$PLAIN" || echo "${stem}_C.so")"
  fi
done

MANIFEST_TMP="$CACHE_DIR/precompiled.json.tmp"
{
  printf '{\n'
  printf '  "version": 2,\n'
  printf '  "root": %s,\n' "$VERSION"
  printf '  "sourceRoot": "%s",\n' "$SOURCE_ROOT"
  printf '  "createdAt": %s,\n' "$(date +%s)"
  printf '  "macros": {\n'
  cat "$ENTRIES"
  printf '\n  }\n}\n'
} > "$MANIFEST_TMP"

# A manifest with no macros is not a manifest: every load would fall back to interpretation, and the
# server would look healthy while paying the cost this script exists to avoid. That is how a corrupt
# path (a `CDPATH`-mangled `MACRO_DIR`) once produced an empty one, so refuse to write it.
if [ "$BUILT" -eq 0 ] && [ "$TOTAL" -gt 0 ]; then
  rm -f "$MANIFEST_TMP"
  echo "precompile-macros.sh: no macro could be precompiled ($FAILED of $TOTAL skipped);" \
       "not writing an empty manifest" >&2
  exit 1
fi

mv "$MANIFEST_TMP" "$CACHE_DIR/precompiled.json"

chmod 0755 "$CACHE_DIR"
find "$CACHE_DIR" -maxdepth 1 -type f -exec chmod 0644 {} +

if [ "$MANIFEST_ONLY" -eq 1 ]; then
  echo "precompile-macros.sh: manifest refreshed for $BUILT/$TOTAL macro(s) in $CACHE_DIR (ROOT $VERSION)"
else
  echo "precompile-macros.sh: $BUILT/$TOTAL macro(s) precompiled into $CACHE_DIR (ROOT $VERSION)"
fi

# The MCP tool catalog: what `tools/list` serves without loading a macro (see
# NMcpServer::BuildTools). Written here, where the installed macros and the server binary are both
# present - and written on a plain run too, so an install that compiled the macros also leaves the
# list complete. The runtime describes what it can and loads a selected tool otherwise.
if command -v ndmspc-server >/dev/null 2>&1; then
  CATALOG="$CACHE_DIR/tools.catalog.json"
  # `auto` is the path every reader looks for: beside the precompiled macros, under this ROOT's
  # version. The server resolves it the same way, so the two cannot drift.
  if ndmspc-server --write-tool-catalog auto >/dev/null 2>&1; then
    echo "precompile-macros.sh: tool catalog written to $CATALOG"
  else
    rm -f "$CATALOG"
    echo "precompile-macros.sh: warning: could not write the tool catalog; a selected tool loads on its own" >&2
    if [ "$STRICT" -eq 1 ]; then
      FAILED=$((FAILED + 1))
    fi
  fi
fi

if [ "$STRICT" -eq 1 ] && [ "$FAILED" -gt 0 ]; then
  echo "precompile-macros.sh: $FAILED macro(s) skipped (--strict)" >&2
  exit 1
fi

exit 0
