#!/bin/bash
set -e
set -o pipefail

# shellcheck source=lib-portable.sh disable=SC1091
source "$(dirname "${BASH_SOURCE[0]}")/lib-portable.sh"

PROJECT_DIR="$(dirname "$(dirname "$(ndmspc_realpath "$0")")")"

MY_PROJECT_VER=${MY_PROJECT_VER-""}
MY_PROJECT_VER_RELEASE=${MY_PROJECT_VER_RELEASE-""}
MY_CMAKE_OPTS=""
MY_MAKE_OPTS=""
MY_MAKE_JOBS=${MY_MAKE_JOBS-$(ndmspc_nproc)}
MY_BUILDSYS="make"
MY_CMAKE_BUILD_TYPE=${MY_CMAKE_BUILD_TYPE-"Debug"}
USING_CLANG=false
BEING_STRICT=false
CLEAN_INSTALL=false
# True until an argument that asks for a build/package/test action is seen, so `clean` and
# `uninstall` stop after removing files when they are the only actions given, but compose with
# `install`/`test`/`rpm`/... when combined.
ONLY_CLEAN=true

BUILDING_DOC=false
WITH_TEST=${WITH_TEST-false}
TEST_ARGS=${TEST_ARGS-""}
TEST_REGEX=""
TEST_EXCLUDE=""
TEST_EXCLUDE_ARGS=""
VERBOSE=false
LIST_TESTS=false
WITH_HTTP=${WITH_HTTP-true}
WITH_TUI=${WITH_TUI-false}
NDMSPC_UI_VERSION=${NDMSPC_UI_VERSION-""}
WITH_HEP=${WITH_HEP-true}
WITH_TAXI=${WITH_TAXI-false}
WITH_NUMCAL=${WITH_NUMCAL-false}
WITH_AI=${WITH_AI-true}

PRINT_DEBUG=${PRINT_DEBUG-false}

CC=${CC:-"$(command -v gcc || true)"}
CXX=${CXX:-"$(command -v g++ || true)"}

for ARG in "$@"; do
  case $ARG in
    "clean")
      echo "Cleaning up build directory"
      rm -rf ${PROJECT_DIR}/build ${PROJECT_DIR}/include ${PROJECT_DIR}/lib* ${PROJECT_DIR}/bin
      ;;
    # Remove only what `install` wrote into the tree (CMAKE_INSTALL_PREFIX is ${PROJECT_DIR}),
    # leaving the build directory and all source directories untouched. The source lives at the
    # repository root (macros/, tools/, tutorials/, ...), so share/ is purely install output.
    "cleaninstall"|"clean-install"|"uninstall")
      CLEAN_INSTALL=true
      ;;
    "doc")
      BUILDING_DOC=true
      ;;

    "release")
      echo "Building release version"
      MY_CMAKE_BUILD_TYPE=RelWithDebInfo
      #MY_CMAKE_BUILD_TYPE=Release
      MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DENABLE_STRICT_WARNINGS:bool=ON"
      BUILDING_DOC=true
      # RUNNING_TEST=true;
      ;;

    "ninja")
      which ninja &>/dev/null
      if [[ $? != 0 ]]; then
        # Maybe we should fail the build?
        echo "Ninja build system specified, but not found! Falling back to make..."
      else
        echo "Using Ninja build system"
        MY_BUILDSYS=$(which ninja)
        MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -GNinja"
      fi
      ;;

    "strict")
      echo "Enabling strict mode (-Weverything)"
      BEING_STRICT=true
      MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DENABLE_STRICT_WARNINGS:bool=ON"
      MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DWARNINGS_AS_ERRORS:bool=ON"
      ;;

    "debug_")
      PRINT_DEBUG=true
      ;;

    "install")
      echo "Will install after compilation"
      MY_MAKE_OPTS="${MY_MAKE_OPTS} install"
      ;;
    jobs=*)
      echo "Building with ${ARG#jobs=} parallel jobs"
      MY_MAKE_JOBS="${ARG#jobs=}"
      ;;
    "http")
      echo "Forcing build with HTTP support"
      WITH_HTTP=true
      ;;
    "tui")
      echo "Forcing build with TUI support"
      WITH_TUI=true
      ;;
    "taxi")
      echo "Forcing build with Taxi support"
      WITH_TAXI=true
      ;;
    "numcal")
      echo "Forcing build with NUMCAL support"
      WITH_NUMCAL=true
      ;;
    "hep")
      echo "Forcing build with HEP support"
      WITH_HEP=true
      ;;
    "ai")
      echo "Forcing build with AI support"
      WITH_AI=true
      ;;
    "all")
      echo "Forcing build with all optional components"
      WITH_HTTP=true
      WITH_HEP=true
      WITH_TAXI=true
      WITH_NUMCAL=true
      ;;
    "rpm")
      echo "Building rpm"
      MY_MAKE_OPTS="${MY_MAKE_OPTS} rpm"
      WITH_TEST=false
      ;;
    "srpm")
      echo "Building srpm"
      MY_MAKE_OPTS="${MY_MAKE_OPTS} srpm"
      WITH_TEST=false
      ;;
    test)
      echo "Building with tests ..."
      WITH_TEST=true
      ;;
    testv)
      echo "Building with tests (verbose) ..."
      WITH_TEST=true
      VERBOSE=true
      ;;
    testv=*)
      echo "Building with tests (selection, verbose) ..."
      WITH_TEST=true
      VERBOSE=true
      TEST_REGEX="${ARG#testv=}"
      ;;
    testlist=*)
      echo "Building with tests (selection) ..."
      WITH_TEST=true
      TEST_REGEX="${ARG#testlist=}"
      ;;
    testexclude=*)
      echo "Excluding tests matching: ${ARG#testexclude=}"
      WITH_TEST=true
      TEST_EXCLUDE="${ARG#testexclude=}"
      ;;
    test=*)
      echo "Building with tests (selection) ..."
      WITH_TEST=true
      TEST_REGEX="${ARG#test=}"
      ;;
    list-tests)
      echo "Will list available tests after configuring/building"
      LIST_TESTS=true
      ;;
    list)
      echo "Will list available tests after configuring/building"
      LIST_TESTS=true
      ;;
    *)
      echo "Unknown argument! Exiting..."
      exit 1
      ;;
  esac

  case $ARG in
    clean|uninstall|cleaninstall|clean-install) ;;
    *) ONLY_CLEAN=false ;;
  esac
done

if [[ $CLEAN_INSTALL == true ]]; then
  echo "Removing installed directories (bin lib lib64 include share) from ${PROJECT_DIR}"
  rm -rf "${PROJECT_DIR}/bin" "${PROJECT_DIR}/lib" "${PROJECT_DIR}/lib64" "${PROJECT_DIR}/include" "${PROJECT_DIR}/share"
  echo "Installed directories removed."
fi

# `clean`/`uninstall` alone just remove files; with any build/package/test action they compose and
# the run continues.
if [[ $# -gt 0 && $ONLY_CLEAN == true ]]; then
  exit 0
fi

# Only a build needs a compiler.
if [[ -z "$CC" || -z "$CXX" ]]; then
  echo "Unable to find both gcc and g++ in PATH. Set CC and CXX explicitly."
  exit 1
fi

echo "MY_CMAKE_BUILD_TYPE=$MY_CMAKE_BUILD_TYPE"
MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DCMAKE_BUILD_TYPE=${MY_CMAKE_BUILD_TYPE}"

if [[ $BUILDING_DOC == true ]]; then
  echo "Building with documentation"
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DBUILD_DOCUMENTATION:bool=ON"
fi

# Optional version override. Without it cmake/version.cmake derives the version from git
# (or from the VERSION file in a source tarball), so no version argument is needed.
if [[ -n "$MY_PROJECT_VER" ]]; then
  if [[ ! "$MY_PROJECT_VER" =~ ^[0-9]+(\.[0-9]+)*(-[A-Za-z0-9._-]+)?$ ]]; then
    echo "Invalid project version '$MY_PROJECT_VER': expected a numeric version like 1.4.0, optionally with a -suffix (e.g. 1.4.0-rc6)."
    exit 1
  fi
  echo "Setting project version to $MY_PROJECT_VER"
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DNDMSPC_VERSION:STRING=${MY_PROJECT_VER}"
fi

if [[ -n "$MY_PROJECT_VER_RELEASE" ]]; then
  echo "Setting project release version to $MY_PROJECT_VER_RELEASE"
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DNDMSPC_VERSION_RELEASE:STRING=${MY_PROJECT_VER_RELEASE}"
fi

if [[ $WITH_TEST == true ]]; then
  echo "Building with testing support"
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DWITH_TEST:bool=ON"
fi
if [[ $WITH_TAXI == true ]]; then
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DWITH_TAXI:bool=ON"
fi
if [[ $WITH_HTTP == true ]]; then
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DWITH_HTTP:bool=ON"
fi
# Only an explicit choice: cmake/version.cmake otherwise prefers the release series page
# for a tagged build and `next` for everything else. The page itself is installed with
# WITH_HTTP.
if [[ -n "$NDMSPC_UI_VERSION" ]]; then
  echo "Using ndmspc-ui page version: $NDMSPC_UI_VERSION"
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DNDMSPC_UI_VERSION:STRING=${NDMSPC_UI_VERSION}"
fi
if [[ $WITH_NUMCAL == true ]]; then
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DWITH_NUMCAL:bool=ON"
fi
if [[ $WITH_TUI == true ]]; then
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DWITH_TUI:bool=ON"
fi
if [[ $WITH_HEP == true ]]; then
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DWITH_HEP:bool=ON"
fi
if [[ $WITH_AI == false ]]; then
  MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DWITH_AI:bool=OFF"
fi


# MY_CMAKE_OPTS="${MY_CMAKE_OPTS} -DCMAKE_EXPORT_COMPILE_COMMANDS=1"

if [[ ! -d $PROJECT_DIR/build ]]; then
  echo "Creating build directory"
  mkdir $PROJECT_DIR/build
fi
MY_PROG_NAME="ndmspc"
# if [ -n "$MY_PROJECT_VER" ]; then
#   MY_VER_MAJOR=$(echo "$MY_PROJECT_VER" | cut -d '.' -f1)
#   MY_VER_MINOR=$(echo "$MY_PROJECT_VER" | cut -d '.' -f2)
#   MY_VER_PATCH=$(echo "$MY_PROJECT_VER" | cut -d '.' -f3 | cut -d '-' -f1)
#   MY_VER_RELEASE=$(echo "$MY_PROJECT_VER" | cut -sd '-' -f2)
#   [ -n "$MY_VER_RELEASE" ] || MY_VER_RELEASE="1"
#   [[ $MY_VER_RELEASE =~ ^[[:digit:]] ]] || MY_TWEAK_RELEASE=".0"
#   [[ $MY_VER_RELEASE =~ ^[[:digit:]] ]] || MY_VER_RELEASE="0.1.$MY_VER_RELEASE"
#   sed -i 's/^project(.*/project('$MY_PROG_NAME' VERSION '$MY_VER_MAJOR'.'$MY_VER_MINOR'.'$MY_VER_PATCH''$MY_TWEAK_RELEASE' DESCRIPTION "NDMSPC")/' CMakeLists.txt
#   sed -i 's/^set(PROJECT_VERSION_RELEASE.*/set(PROJECT_VERSION_RELEASE '$MY_VER_RELEASE')/' CMakeLists.txt
#   echo "Custom version : $MY_VER_MAJOR.$MY_VER_MINOR.$MY_VER_PATCH-$MY_VER_RELEASE"
# fi

cd $PROJECT_DIR/build || {
  echo "Missing build directory!"
  exit 1
}

if [[ $PRINT_DEBUG == true ]]; then
  echo
  echo "Debug information:"
  echo "CC=\"${CC}\""
  echo "CXX=\"${CXX}\""
  echo "BEING_STRICT=\"${BEING_STRICT}\""
  echo "USING_CLANG=\"${USING_CLANG}\""
  echo "MY_CMAKE_OPTS=\"${MY_CMAKE_OPTS}\""
  echo "MY_BUILDSYS=\"${MY_BUILDSYS}\""
  echo "MY_MAKE_OPTS=\"${MY_MAKE_OPTS}\""
  echo "MY_MAKE_JOBS=\"${MY_MAKE_JOBS}\""
fi

echo "----------------------------------------------------------------------"

export CC CXX
cmake -DCMAKE_INSTALL_PREFIX=${PROJECT_DIR} ${MY_CMAKE_OPTS} ../

# rpmbuild parallelises the spec's inner make via %{_smp_mflags}
# (-j${RPM_BUILD_NCPUS}); propagate our job count so `jobs=N` reaches it too.
export RPM_BUILD_NCPUS=${MY_MAKE_JOBS}

${MY_BUILDSYS} -j${MY_MAKE_JOBS} ${MY_MAKE_OPTS}

if [[ $LIST_TESTS == true ]]; then
  echo "Listing tests (ctest -N) ..."
  ctest -N || true
  exit 0
fi

if [[ $WITH_TEST == true ]]; then
  # Assemble TEST_ARGS from TEST_REGEX and VERBOSE if provided
  if [[ -n "$TEST_REGEX" ]]; then
    # Build alternation from comma-separated names; match with or without .cxx suffix
    IFS=',' read -ra parts <<< "$TEST_REGEX"
    alts=()
    for p in "${parts[@]}"; do
      # trim whitespace
      term=$(echo "$p" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
      # escape regex metacharacters in term
      esc=$(echo "$term" | sed -E 's/[][\\.^$*+?(){}|]/\\&/g')
      # match as substring: contains term, or contains term.cxx
      alts+=(".*${esc}.*" ".*${esc}\\.cxx.*")
    done
    regex=$(IFS='|'; echo "${alts[*]}")
    # Quote the regex for ctest using double quotes to avoid single-quote issues
    TEST_ARGS="-R \"(${regex})\""
  fi
  if [[ -n "$TEST_EXCLUDE" ]]; then
    # Build alternation from comma-separated names for exclusion
    IFS=',' read -ra parts_ex <<< "$TEST_EXCLUDE"
    alts_ex=()
    for p in "${parts_ex[@]}"; do
      term=$(echo "$p" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
      esc=$(echo "$term" | sed -E 's/[][\\.^$*+?(){}|]/\\&/g')
      alts_ex+=(".*${esc}.*" ".*${esc}\.cxx.*")
    done
    regex_ex=$(IFS='|'; echo "${alts_ex[*]}")
    TEST_EXCLUDE_ARGS="-E \"(${regex_ex})\""
  fi
  if [[ "$VERBOSE" == true ]]; then
    if [[ -n "$TEST_ARGS" ]]; then
      TEST_ARGS="$TEST_ARGS -V"
    else
      TEST_ARGS="-V"
    fi
  else
    # Show output for failed tests even when not running in full verbose mode
    if [[ -n "$TEST_ARGS" ]]; then
      TEST_ARGS="$TEST_ARGS --output-on-failure"
    else
      TEST_ARGS="--output-on-failure"
    fi
  fi

  echo "Running tests ... ${TEST_ARGS} ${TEST_EXCLUDE_ARGS}"
  # Run ctest directly to avoid make's shell quoting of ARGS
  eval "ctest ${TEST_ARGS} ${TEST_EXCLUDE_ARGS}"
fi

# An install leaves the tool macros under share/ndmspc/tools, where the server looks for them. Give
# them the same treatment the image does: compile (or reuse) their ACLiC libraries and write the MCP
# tool catalog, so `tools/list` describes every tool without running one, and a selected tool loads
# from its library instead of being interpreted. ACLiC itself skips a macro whose source is not newer
# than its library, so a second run only rebuilds what changed.
#
# Skipped, with a note, when the toolchain is not on PATH: a build must still succeed where ROOT or
# the fresh binary is unavailable (a stripped CI shell, a container that only compiles).
if [[ -n "$MY_MAKE_OPTS" && "$MY_MAKE_OPTS" == *install* ]]; then
  TOOL_DIR="${PROJECT_DIR}/share/ndmspc/tools"
  if ! command -v root >/dev/null 2>&1; then
    echo "Skipping tool macro precompilation: 'root' is not in PATH."
  elif [[ ! -d "$TOOL_DIR" ]]; then
    echo "Skipping tool macro precompilation: '${TOOL_DIR}' does not exist."
  elif [[ ! -x "${PROJECT_DIR}/bin/ndmspc-server" ]]; then
    echo "Skipping tool macro precompilation: '${PROJECT_DIR}/bin/ndmspc-server' was not installed."
  else
    echo "Precompiling tool macros and writing the tool catalog ..."
    # The plain tool libraries are CMake targets (`ndmspc-tool-libraries`), so they are built first.
    # They are generated state and live in the per-user directory (`$NDMSPC_USER_DIR`, else
    # `~/.local/share/ndmspc`, per ROOT version) - not in the installed tree, which holds only what
    # the installation ships and may be read-only after a root install. The script resolves that
    # directory itself and copies the CMake output in, so nothing needs to be placed by hand.
    #
    # The installed binary is put on PATH for the catalog step, which it writes.
    PATH="${PROJECT_DIR}/bin:${PATH}" \
      NDMSPC_CMAKE_BUILD_DIR="${PROJECT_DIR}/build" \
      NDMSPC_ROOT="${PROJECT_DIR}/share/ndmspc" \
      ROOT_INCLUDE_PATH="${PROJECT_DIR}/include:${ROOT_INCLUDE_PATH:-}" \
      LD_LIBRARY_PATH="${PROJECT_DIR}/lib:${PROJECT_DIR}/lib64:${LD_LIBRARY_PATH:-}" \
      "${PROJECT_DIR}/share/ndmspc/scripts/precompile-macros.sh" --build-libs "${TOOL_DIR}" || \
      echo "Warning: tool macro precompilation failed; the server will interpret them instead."
  fi
fi
