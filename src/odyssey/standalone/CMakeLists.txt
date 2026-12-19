# YB: Standalone build of Connection Manager.
#
# Builds the odyssey binary against an installed Postgres, without the rest of
# the yugabyte-db build. This file does for that build what yb_setup_odyssey()
# in cmake_modules/YugabyteFunctions.cmake does for the yugabyte-db build; the
# CMake files of odyssey, kiwi and machinarium are shared by both.
#
#   cmake -S src/odyssey/standalone -B <build dir> -DPG_CONFIG=<pg_config>
#   cmake --build <build dir> --target odyssey
#
# scripts/build-odyssey-amp.sh wraps these two commands.

cmake_minimum_required(VERSION 3.10)

# CXX is for sources/odyssey_main.cc, which holds main().
project(odyssey_standalone C CXX)

# Read by the shared CMake files to leave out what only the yugabyte-db build
# provides: yb_util, and Postgres's be-secure-openssl.c.
set(YB_ODYSSEY_STANDALONE ON)

get_filename_component(OD_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(YB_REPO_ROOT "${OD_SOURCE_ROOT}/../.." ABSOLUTE)

if("${CMAKE_BUILD_TYPE}" STREQUAL "")
    set(CMAKE_BUILD_TYPE "RELEASE")
endif()

# Gates the one source difference of this build: machinarium's tls.c does not
# hand the server TLS context to Postgres's be_tls_init().
add_definitions(-DYB_CM_STANDALONE)

# ---- Compiler flags ---------------------------------------------------------
# The warning flags yb_setup_odyssey() passes, minus the ones that turn
# warnings into errors.
set(OD_EXTRA_COMPILER_FLAGS
    -Wno-missing-field-initializers
    -Wno-unused-but-set-variable
    -Wno-unused-function
    -Wno-unused-parameter
    -Wno-unused-variable
    -Wno-pedantic
    -D_GNU_SOURCE)
set(OD_EXTRA_C_FLAGS
    -Wno-strict-prototypes
    -Wno-incompatible-pointer-types)

# Invoked by each of the three shared CMake files.
macro(add_extra_yb_flags_in_odyssey)
    add_compile_options(${OD_EXTRA_COMPILER_FLAGS})
    foreach(od_extra_c_flag IN LISTS OD_EXTRA_C_FLAGS)
        string(APPEND CMAKE_C_FLAGS " ${od_extra_c_flag}")
    endforeach()
endmacro()

# ---- Postgres ---------------------------------------------------------------
set(PG_CONFIG "pg_config" CACHE STRING
    "pg_config of the Postgres install to build against")

function(od_pg_config option out_var)
    execute_process(COMMAND ${PG_CONFIG} ${option}
                    OUTPUT_VARIABLE value
                    RESULT_VARIABLE rc
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT "${rc}" STREQUAL "0")
        message(FATAL_ERROR "'${PG_CONFIG} ${option}' failed; pass -DPG_CONFIG=<path>")
    endif()
    set(${out_var} "${value}" PARENT_SCOPE)
endfunction()

od_pg_config(--version PG_VERSION_NUM)
od_pg_config(--includedir PG_INCLUDEDIR)
od_pg_config(--includedir-server POSTGRESQL_INCLUDE_DIR)
od_pg_config(--libdir PG_LIBDIR)

set(POSTGRESQL_LIBRARY "${PG_LIBDIR}/libpgcommon.a")
set(POSTGRESQL_LIBPGPORT "${PG_LIBDIR}/libpgport.a")
find_library(PQ_LIBRARY NAMES pq PATHS "${PG_LIBDIR}" NO_DEFAULT_PATH)
foreach(od_pg_lib POSTGRESQL_LIBRARY POSTGRESQL_LIBPGPORT PQ_LIBRARY)
    if(NOT EXISTS "${${od_pg_lib}}")
        message(FATAL_ERROR "${od_pg_lib} not found under ${PG_LIBDIR}")
    endif()
endforeach()

# libpq-fe.h is in the client include directory.
include_directories("${PG_INCLUDEDIR}")

# ---- Headers shared with YugabyteDB -----------------------------------------
# Two headers come from outside src/odyssey. They are copied, so that
# YugabyteDB's own Postgres headers stay off the include path and cannot shadow
# those of the Postgres install.
set(YB_STANDALONE_INCLUDE_DIR "${CMAKE_BINARY_DIR}/yb_include")
configure_file(
    "${YB_REPO_ROOT}/src/postgres/src/include/common/pg_yb_conn_mgr_protocol.h"
    "${YB_STANDALONE_INCLUDE_DIR}/common/pg_yb_conn_mgr_protocol.h"
    COPYONLY)
configure_file(
    "${YB_REPO_ROOT}/src/yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_stats.h"
    "${YB_STANDALONE_INCLUDE_DIR}/yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_stats.h"
    COPYONLY)
include_directories("${YB_STANDALONE_INCLUDE_DIR}")

# ---- Optional libraries -----------------------------------------------------
# Not used by this build; skipping the lookups keeps it from picking up
# whatever happens to be installed.
set(OD_SKIP_PAM ON)
set(CMAKE_DISABLE_FIND_PACKAGE_LDAP TRUE)
set(CMAKE_DISABLE_FIND_PACKAGE_Prom TRUE)

# ---- Targets ----------------------------------------------------------------
# kiwi and machinarium wait for the yugabyte-db build's postgres target. Here
# Postgres is already installed, so the target has nothing to do.
add_custom_target(postgres)

set(MACHINARIUM_INCLUDE_DIRS "${OD_SOURCE_ROOT}/third_party/machinarium/sources")
set(MACHINARIUM_LIBRARIES "machine_library_static")
set(KIWI_INCLUDE_DIRS "${OD_SOURCE_ROOT}/third_party/kiwi")
set(KIWI_LIBRARIES "kw_library_static")
set(od_binary "odyssey")

add_subdirectory("${OD_SOURCE_ROOT}/third_party/machinarium" machinarium)
add_subdirectory("${OD_SOURCE_ROOT}/third_party/kiwi" kiwi)
add_subdirectory("${OD_SOURCE_ROOT}" odyssey)
