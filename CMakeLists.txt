cmake_minimum_required(VERSION 3.24 FATAL_ERROR)


# Resolves the version from git, the VERSION file (tarball/Docker) or -DNDMSPC_VERSION
# before project() needs the numeric part.
include(cmake/version.cmake)
project(ndmspc VERSION ${PROJECT_VERSION} DESCRIPTION "NDMSPC")

message(STATUS "Project version: ${NDMSPC_VERSION}-${NDMSPC_VERSION_RELEASE}")

# The server serves the prebuilt web page, so building it also installs the page.
option(WITH_HTTP "Compile with HTTP part (includes the prebuilt web UI page)" ON)
# Packaging and fetching of the prebuilt ndmspc-ui page (see http/ui/README.md).
option(NDMSPC_UI_EMBED "Embed the ndmspc-ui page in the source tarball (make dist)" ON)
option(NDMSPC_UI_FETCH "Download the ndmspc-ui page even when a source tarball embeds one" OFF)
option(NDMSPC_DIST_VENDOR_DEPS "Vendor the pinned dependency archives in the source tarball (make dist)" ON)
option(WITH_TUI "Compile the terminal UIs (http/tui)" OFF)
option(WITH_HEP "Compile with HEP part" ON)
# option(WITH_PARQUET "Compile with Parquet support" OFF)
option(WITH_TAXI "Compile with Taxi support" OFF)
option(WITH_NUMCAL "Compile with numcal support" OFF)
option(WITH_AI "Compile with AI support" ON)
option(WITH_TEST "Compile with tests" OFF)

option(WITH_JUPYROOT "Compile with JupyROOT support" OFF)
option(BUILD_DOCUMENTATION "Create and install the HTML based API documentation (requires Doxygen)" OFF)
option(DOCUMENTATION_WARN_AS_ERROR "Fail the documentation build on Doxygen warnings" OFF)

# option to use strict warning flags
option(ENABLE_STRICT_WARNINGS "Enable strict warning flags" OFF)

include(cmake/base.cmake)

# Tests live beside each module (core/test, http/test, modules/.../test). Find GTest and load the
# shared helpers before the modules add their test subdirectories (guarded by WITH_TEST/GTest_FOUND).
if(WITH_TEST)
  find_package(GTest)
  if(GTest_FOUND)
    enable_testing()
    include(${CMAKE_SOURCE_DIR}/cmake/ndmspc-tests.cmake)
  endif()
endif()

add_subdirectory(core)

if(WITH_HTTP)
  add_subdirectory(http)
endif()

if(WITH_HEP OR WITH_NUMCAL OR WITH_TAXI)
  add_subdirectory(modules)
endif()

if(WITH_AI)
  add_subdirectory(ai)
endif()

if(BUILD_DOCUMENTATION)
  add_subdirectory(doc)
endif()

# profile.d
configure_file(
  "${CMAKE_SOURCE_DIR}/cmake/${CMAKE_PROJECT_NAME}.sh.profile.d.in"
  "${CMAKE_BINARY_DIR}/etc/profile.d/${CMAKE_PROJECT_NAME}.sh"
)

# Tool macros, built as plain shared libraries at build time so `NUtils::ExecMacro` can load them
# without ROOT re-parsing their source (an ACLiC library costs seconds per load; a plain one,
# milliseconds - measured). Built through CMake rather than a script's compiler command line so the
# platform's shared-library flags, its `.so`/`.dylib` suffix and the RPATH that finds
# libNdmspcCore/libNdmspcHttp at run time are CMake's to get right, on Linux and macOS alike.
#
# They are written into the source tree's tools/.precompiled/<root>/ beside the ACLiC cache, which is
# where the server looks; `.precompiled` is gitignored runtime state and is not installed (the image
# builds it, see ci/Dockerfile.base).
if(WITH_HTTP AND TARGET NdmspcHttp)
  file(GLOB NDMSPC_TOOL_MACROS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tools/*.C")
  # The ROOT version is a number only ROOT knows; ask it once, here, rather than in a script.
  execute_process(
    COMMAND root-config --version
    OUTPUT_VARIABLE NDMSPC_ROOT_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  # root-config reports `6.40/04` for a patch release; the directory uses `gROOT->GetVersionInt()`'s
  # integer form (64004), which is what `NUtils` and the precompile script use.
  string(REGEX REPLACE "^([0-9]+)\\.([0-9]+)/([0-9]+)$" "\\1\\2\\3" NDMSPC_ROOT_VERSION_INT "${NDMSPC_ROOT_VERSION}")
  if(NOT NDMSPC_ROOT_VERSION_INT MATCHES "^[0-9]+$")
    string(REGEX REPLACE "^([0-9]+)\\.([0-9]+)\\.([0-9]+).*$" "\\1\\2\\3" NDMSPC_ROOT_VERSION_INT "${NDMSPC_ROOT_VERSION}")
  endif()
  set(NDMSPC_TOOL_LIB_DIR "${CMAKE_SOURCE_DIR}/tools/.precompiled/${NDMSPC_ROOT_VERSION_INT}")
  file(MAKE_DIRECTORY "${NDMSPC_TOOL_LIB_DIR}")
  foreach(_tool ${NDMSPC_TOOL_MACROS})
    get_filename_component(_stem "${_tool}" NAME_WE)
    NdmspcToolLibrary(ndmspc_tool_${_stem} "${_tool}" "${NDMSPC_TOOL_LIB_DIR}" "NdmspcCore;NdmspcHttp")
  endforeach()
  add_custom_target(ndmspc-tool-libraries ALL)
  foreach(_tool ${NDMSPC_TOOL_MACROS})
    get_filename_component(_stem "${_tool}" NAME_WE)
    add_dependencies(ndmspc-tool-libraries ndmspc_tool_${_stem})
  endforeach()
endif()

# Runs all tutorial macros in the current directory; shipped so a fresh installation
# can reproduce the set of files the tutorials produce (see ci/Dockerfile.base).
INSTALL(PROGRAMS scripts/ndmspc-tutorials.sh DESTINATION bin RENAME ndmspc-tutorials)

# Builds the ACLiC libraries the server loads for the installed tool macros; the container image
# runs it once, and a non-container installation can run it after an upgrade. `lib-portable.sh` is
# sourced by it (and by the other scripts here) for the cross-platform helpers — without it
# `ndmspc_stat_size_mtime` is undefined, which silently wrote `"size": ,` into the manifest and made
# every macro fall back to being interpreted.
INSTALL(PROGRAMS scripts/lib-portable.sh DESTINATION share/${PROJECT_NAME}/scripts)
INSTALL(PROGRAMS scripts/precompile-macros.sh DESTINATION share/${PROJECT_NAME}/scripts)

# `ndmspc-cli record`: the browser recorder it execs (node + agent-browser are the user's tools,
# not shipped here). Kept under scripts/js so the shell scripts and the JS recorder stay apart.
# See docs/cli/index.md.
INSTALL(DIRECTORY scripts/record DESTINATION share/${PROJECT_NAME}/scripts/js)

# Data files (macros, tutorials, tools) always live under <prefix>/share/<project>, so NDMSPC_ROOT
# (= <prefix>/share/<project>) resolves them for every install prefix (/usr, a source-tree install,
# aliBuild). The ACLiC cache (.precompiled) is runtime state and is not shipped.
set(NDMSPC_SHARE_DIR ${CMAKE_INSTALL_PREFIX}/share/${PROJECT_NAME})
INSTALL(DIRECTORY macros DESTINATION ${NDMSPC_SHARE_DIR} USE_SOURCE_PERMISSIONS
        PATTERN ".precompiled" EXCLUDE)
INSTALL(DIRECTORY tutorials DESTINATION ${NDMSPC_SHARE_DIR} USE_SOURCE_PERMISSIONS)
INSTALL(DIRECTORY tools DESTINATION ${NDMSPC_SHARE_DIR} USE_SOURCE_PERMISSIONS
        PATTERN ".precompiled" EXCLUDE)

if(CMAKE_INSTALL_PREFIX STREQUAL "/usr")
  INSTALL(FILES ${CMAKE_BINARY_DIR}/etc/profile.d/${CMAKE_PROJECT_NAME}.sh DESTINATION /etc/profile.d/)
  if(WITH_HTTP)
    INSTALL(FILES etc/systemd/ndmspc-http@.service DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/system/)
    INSTALL(FILES etc/systemd/ndmspc-http@.service DESTINATION /etc/systemd/user/)
    INSTALL(FILES etc/systemd/http DESTINATION /etc/${PROJECT_NAME}/)
    # Per-instance settings for ndmspc-http@<instance>.service: http.ngnt is the instance
    # enabled by default, http.example is the template for running another server on
    # another port.
    INSTALL(FILES etc/systemd/http.ngnt DESTINATION /etc/${PROJECT_NAME}/)
    INSTALL(FILES etc/systemd/http.example DESTINATION /etc/${PROJECT_NAME}/)
  endif(WITH_HTTP)
  if (WITH_JUPYROOT)
    INSTALL(FILES etc/systemd/ndmspc-notebook@.service DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/system/)
    INSTALL(FILES etc/systemd/ndmspc-notebook@.service DESTINATION /etc/systemd/user/)
    INSTALL(FILES etc/systemd/notebook DESTINATION /etc/${PROJECT_NAME}/)
    INSTALL(FILES etc/systemd/notebook.default DESTINATION /etc/${PROJECT_NAME}/)
  endif(WITH_JUPYROOT)
endif()
