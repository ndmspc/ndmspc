#!/bin/bash

# shellcheck source=lib-portable.sh disable=SC1091
source "$(dirname "${BASH_SOURCE[0]}")/lib-portable.sh"

PROJECT_DIR="$(dirname "$(dirname "$(ndmspc_realpath "${BASH_SOURCE[0]}")")")"

export NDMSPC_DIR=$PROJECT_DIR
export NDMSPC_ROOT=$PROJECT_DIR/share/ndmspc
export NDMSPC_MACRO_DIR=$PROJECT_DIR/macros
export NDMSPC_TOOL_DIR=$PROJECT_DIR/tools
export PATH="$PROJECT_DIR/bin:$PATH"
# macOS resolves installed libraries through DYLD_LIBRARY_PATH, not LD_LIBRARY_PATH.
if [ "$(uname -s)" = "Darwin" ]; then
  export DYLD_LIBRARY_PATH="$PROJECT_DIR/lib:$PROJECT_DIR/lib64:$DYLD_LIBRARY_PATH"
else
  export LD_LIBRARY_PATH="$PROJECT_DIR/lib:$PROJECT_DIR/lib64:$LD_LIBRARY_PATH"
fi
export CPLUS_INCLUDE_PATH="$PROJECT_DIR/include/ndmspc:$PROJECT_DIR/include:$CPLUS_INCLUDE_PATH"
# export ROOT_INCLUDE_PATH="$PROJECT_DIR/include/ndmspc:$PROJECT_DIR/include:$ROOT_INCLUDE_PATH"

# A tool macro is deferred: it loads when the tool is first selected in the interface or called, so
# a start pays nothing for tools nobody uses. Set this (as a comma-separated list of macro base
# names, or `all`) to load them before the server listens - `ndmspc-server --preload-tools all` does
# the same for one run. Leave it unset to keep the default.
# export NDMSPC_PRELOAD_TOOLS=all
