cmake_minimum_required(VERSION 3.20)
project(SchemaProvider VERSION 0.4.9 LANGUAGES C CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(CheckCXXSourceCompiles)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

set(SP_TOP_LEVEL OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(SP_TOP_LEVEL ON)
endif()
# WebAssembly hosts (Emscripten, WASI) have no OS threads unless asked for, no sockets and no file custody: only the
# runtime and the layers below it are built there.
set(SP_WASM OFF)
if(EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "WASI")
  set(SP_WASM ON)
endif()
set(SP_THREADS_DEFAULT ON)
set(SP_BUILD_TRANSPORT_DEFAULT ON)
if(SP_WASM)
  set(SP_THREADS_DEFAULT OFF)
  set(SP_BUILD_TRANSPORT_DEFAULT OFF)
endif()
option(SP_THREADS "Build with OS threads: the default worker pool, and the libcurl transport's I/O threads. OFF builds a single-thread runtime that needs a host-supplied executor and defines ASIO_DISABLE_THREADS" ${SP_THREADS_DEFAULT})
set(SP_BUILD_TRANSPORT "${SP_BUILD_TRANSPORT_DEFAULT}" CACHE STRING "Build sp_transport, the libcurl transport and the public Client constructor: ON requires libcurl, AUTO builds it when libcurl is found, OFF never")
set_property(CACHE SP_BUILD_TRANSPORT PROPERTY STRINGS ON AUTO OFF)
string(TOUPPER "${SP_BUILD_TRANSPORT}" SP_BUILD_TRANSPORT_MODE)
if(NOT SP_BUILD_TRANSPORT_MODE MATCHES "^(ON|OFF|AUTO|TRUE|FALSE|YES|NO|1|0)$")
  message(FATAL_ERROR "SP_BUILD_TRANSPORT must be ON, AUTO or OFF")
endif()
set(SP_TRANSPORT OFF)
if(SP_BUILD_TRANSPORT_MODE STREQUAL "AUTO")
  if(SP_THREADS)
    find_package(CURL 7.88)
    if(CURL_FOUND)
      set(SP_TRANSPORT ON)
    else()
      message(STATUS "libcurl 7.88 or newer not found: sp_transport and the targets that need it are not built")
    endif()
  else()
    message(STATUS "SP_THREADS is OFF: sp_transport and the targets that need it are not built")
  endif()
elseif(SP_BUILD_TRANSPORT_MODE)
  if(NOT SP_THREADS)
    message(FATAL_ERROR "SP_BUILD_TRANSPORT=ON needs SP_THREADS=ON: the libcurl transport runs its own I/O threads")
  endif()
  find_package(CURL 7.88 REQUIRED)
  set(SP_TRANSPORT ON)
endif()

set(SP_TESTS_DEFAULT ${SP_TOP_LEVEL})
if(NOT SP_TRANSPORT OR NOT SP_THREADS)
  set(SP_TESTS_DEFAULT OFF)
endif()
option(SP_BUILD_TESTS "Build the property tests, fixture runner and loopback peers (needs the transport and threads)" ${SP_TESTS_DEFAULT})
# The canary/qualification diagnostics (and the tests that need them) keep files under POSIX custody
# (open(O_NOFOLLOW), fstat owner/mode checks, flock), so they are not built on Windows.
set(SP_CANARY_DEFAULT ${SP_TESTS_DEFAULT})
if(WIN32)
  set(SP_CANARY_DEFAULT OFF)
endif()
option(SP_BUILD_CANARY "Build hosted-API qualification diagnostics (POSIX; needs the transport)" ${SP_CANARY_DEFAULT})
option(SP_BUILD_JS_HOST "Build sp_js_host, the JavaScript reference host: an executor over setTimeout and an HTTP transport over fetch (Emscripten with SP_THREADS=OFF only)" OFF)
option(SP_BUILD_RUNTIME_TESTS "Build the portable consumer tests: the native archive on a platform with file custody, and the host-executor runtime test" OFF)
if(SP_BUILD_JS_HOST AND NOT EMSCRIPTEN)
  message(FATAL_ERROR "SP_BUILD_JS_HOST needs an Emscripten toolchain: the host is JavaScript, reached through EM_JS")
endif()
if(SP_BUILD_JS_HOST AND SP_THREADS)
  message(FATAL_ERROR "SP_BUILD_JS_HOST needs SP_THREADS=OFF: the host runs on the one JavaScript thread, which fetch and the timers belong to")
endif()
if(WIN32 AND SP_BUILD_CANARY)
  message(FATAL_ERROR "SP_BUILD_CANARY is POSIX-only: its file custody uses open(O_NOFOLLOW), fstat owner/mode checks and flock")
endif()
if((SP_BUILD_TESTS OR SP_BUILD_CANARY) AND (NOT SP_TRANSPORT OR NOT SP_THREADS))
  message(FATAL_ERROR "SP_BUILD_TESTS and SP_BUILD_CANARY need the libcurl transport and SP_THREADS=ON (SP_BUILD_TRANSPORT=ON); pass -DSP_BUILD_TESTS=OFF -DSP_BUILD_CANARY=OFF, and -DSP_BUILD_RUNTIME_TESTS=ON for the tests that do not need it")
endif()
if(SP_BUILD_TESTS AND NOT SP_BUILD_CANARY AND NOT WIN32)
  message(FATAL_ERROR "The complete SDK property suite requires SP_BUILD_CANARY=ON")
endif()
option(BUILD_SHARED_LIBS "Build shared SchemaProvider libraries" OFF)
option(SP_BUILD_BENCHMARKS "Build the controlled protocol and native-carry benchmark" OFF)
option(SP_BUILD_SDK_COMPARISON "Build the client program that benchmarks/sdk_comparison runs against other SDKs" OFF)
set(SP_SANITIZE "" CACHE STRING "Sanitizer set: address, thread (undefined is added to address)")
set(SP_HTTP3_PYTHON "" CACHE FILEPATH "Isolated Python with aioquic and h2 for optional real QUIC scenarios")

if(MSVC)
  set(SP_WARNING_OPTIONS /W4)
  # Every source is UTF-8; conforming macro lexing is also required by raw JSON fixture literals.
  add_compile_options(/utf-8 /Zc:preprocessor)
else()
  set(SP_WARNING_OPTIONS -Wall -Wextra -Wpedantic)
endif()

if(SP_SANITIZE STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
elseif(SP_SANITIZE STREQUAL "thread")
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
elseif(NOT SP_SANITIZE STREQUAL "")
  message(FATAL_ERROR "SP_SANITIZE must be empty, 'address' or 'thread'")
endif()

if(SP_THREADS)
  find_package(Threads REQUIRED)
  set(SP_BUILD_THREADS 1)
else()
  set(SP_BUILD_THREADS 0)
endif()

# The runtime reports errors by catching its own exceptions, so a build without exception support does not work.
# Emscripten catches nothing unless asked to: it gets -fexceptions (JavaScript-based exceptions) unless the
# configuration already chose -fexceptions or -fwasm-exceptions, and the flag is exported so a consumer matches.
set(SP_EXCEPTION_FLAGS "")
if(EMSCRIPTEN AND NOT CMAKE_CXX_FLAGS MATCHES "-f(wasm-)?exceptions")
  set(SP_EXCEPTION_FLAGS -fexceptions)
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" SP_BUILD_TYPE_UPPER)
if("${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${SP_BUILD_TYPE_UPPER}}" MATCHES "-fno-exceptions")
  message(FATAL_ERROR "SchemaProvider needs C++ exceptions: remove -fno-exceptions from the compiler flags")
endif()
set(CMAKE_REQUIRED_FLAGS_SAVED "${CMAKE_REQUIRED_FLAGS}")
set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} ${SP_EXCEPTION_FLAGS}")
check_cxx_source_compiles("int main() { try { throw 1; } catch (int) { return 0; } return 1; }" SP_EXCEPTIONS_AVAILABLE)
set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS_SAVED}")
if(NOT SP_EXCEPTIONS_AVAILABLE)
  message(FATAL_ERROR "SchemaProvider needs C++ exceptions, and this compiler configuration does not compile a try/catch")
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/config/dependencies.json" SP_DEPENDENCIES_JSON)
string(JSON SP_DEPENDENCIES_VERSION GET "${SP_DEPENDENCIES_JSON}" version)
string(JSON SP_SODIUM_PINNED_VERSION GET "${SP_DEPENDENCIES_JSON}" libsodium version)
string(JSON SP_SODIUM_MIN_VERSION GET "${SP_DEPENDENCIES_JSON}" libsodium minimum_version)
string(JSON SP_SODIUM_ARCHIVE GET "${SP_DEPENDENCIES_JSON}" libsodium archive)
string(JSON SP_SODIUM_URL GET "${SP_DEPENDENCIES_JSON}" libsodium url)
string(JSON SP_SODIUM_SHA256 GET "${SP_DEPENDENCIES_JSON}" libsodium sha256)
if(NOT SP_DEPENDENCIES_VERSION OR NOT SP_SODIUM_PINNED_VERSION OR NOT SP_SODIUM_MIN_VERSION OR NOT SP_SODIUM_ARCHIVE OR NOT SP_SODIUM_URL OR NOT SP_SODIUM_SHA256)
  message(FATAL_ERROR "config/dependencies.json libsodium pin fields must be non-empty")
endif()
if(SP_SODIUM_PINNED_VERSION VERSION_LESS SP_SODIUM_MIN_VERSION)
  message(FATAL_ERROR "config/dependencies.json libsodium version (${SP_SODIUM_PINNED_VERSION}) is older than minimum_version (${SP_SODIUM_MIN_VERSION})")
endif()
string(FIND "${SP_SODIUM_ARCHIVE}" "${SP_SODIUM_PINNED_VERSION}" SP_SODIUM_ARCHIVE_VER_POS)
if(SP_SODIUM_ARCHIVE_VER_POS LESS 0)
  message(FATAL_ERROR "config/dependencies.json libsodium archive (${SP_SODIUM_ARCHIVE}) does not match pinned version (${SP_SODIUM_PINNED_VERSION})")
endif()
string(FIND "${SP_SODIUM_URL}" "https://" SP_SODIUM_URL_SCHEME_POS)
string(FIND "${SP_SODIUM_URL}" "/${SP_SODIUM_ARCHIVE}" SP_SODIUM_URL_ARCHIVE_POS REVERSE)
string(LENGTH "${SP_SODIUM_URL}" SP_SODIUM_URL_LEN)
string(LENGTH "/${SP_SODIUM_ARCHIVE}" SP_SODIUM_ARCHIVE_SUFFIX_LEN)
math(EXPR SP_SODIUM_EXPECTED_ARCHIVE_POS "${SP_SODIUM_URL_LEN} - ${SP_SODIUM_ARCHIVE_SUFFIX_LEN}")
if(NOT SP_SODIUM_URL_SCHEME_POS EQUAL 0 OR SP_SODIUM_URL_ARCHIVE_POS LESS 0 OR NOT SP_SODIUM_URL_ARCHIVE_POS EQUAL SP_SODIUM_EXPECTED_ARCHIVE_POS)
  message(FATAL_ERROR "config/dependencies.json libsodium url (${SP_SODIUM_URL}) does not match archive (${SP_SODIUM_ARCHIVE})")
endif()
string(TOLOWER "${SP_SODIUM_SHA256}" SP_SODIUM_SHA256_LOWER)
set(SP_SODIUM_SHA256_REM "${SP_SODIUM_SHA256_LOWER}")
foreach(_sp_hex_digit 0 1 2 3 4 5 6 7 8 9 a b c d e f)
  string(REPLACE "${_sp_hex_digit}" "" SP_SODIUM_SHA256_REM "${SP_SODIUM_SHA256_REM}")
endforeach()
if(NOT SP_SODIUM_SHA256_REM STREQUAL "")
  message(FATAL_ERROR "config/dependencies.json libsodium sha256 must be a hex digest")
endif()
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/FindSodium.cmake.in"
               "${CMAKE_CURRENT_BINARY_DIR}/FindSodium.cmake" @ONLY)

set(SP_WITH_SODIUM "AUTO" CACHE STRING "Build host-native archive custody with libsodium: AUTO uses libsodium when found, ON requires it, OFF disables it")
set_property(CACHE SP_WITH_SODIUM PROPERTY STRINGS AUTO ON OFF)
set(SODIUM_ROOT "${SODIUM_ROOT}" CACHE PATH "libsodium installation prefix")
set(SODIUM_SOURCE_DIR "${SODIUM_SOURCE_DIR}" CACHE PATH "Unpacked pinned libsodium source directory")
set(SODIUM_CACHE_DIR "${SODIUM_CACHE_DIR}" CACHE PATH "Directory holding the pinned libsodium source archive")
set(SODIUM_ARCHIVE "${SODIUM_ARCHIVE}" CACHE FILEPATH "Path to the pinned libsodium source archive")
string(TOUPPER "${SP_WITH_SODIUM}" SP_WITH_SODIUM_MODE)
set(SP_WITH_SODIUM_VALID_MODES AUTO ON OFF TRUE FALSE YES NO 1 0)
if(NOT SP_WITH_SODIUM_MODE IN_LIST SP_WITH_SODIUM_VALID_MODES)
  message(FATAL_ERROR "SP_WITH_SODIUM must be AUTO, ON or OFF")
endif()
set(SP_SODIUM OFF)
if(SP_WITH_SODIUM_MODE STREQUAL "AUTO")
  list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_BINARY_DIR}")
  find_package(Sodium "${SP_SODIUM_MIN_VERSION}" MODULE QUIET)
  list(POP_FRONT CMAKE_MODULE_PATH)
  if(Sodium_FOUND)
    set(SP_SODIUM ON)
  else()
    message(STATUS "libsodium ${SP_SODIUM_MIN_VERSION} or newer not found: host-native archive custody is not built")
  endif()
elseif(SP_WITH_SODIUM_MODE)
  list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_BINARY_DIR}")
  find_package(Sodium "${SP_SODIUM_MIN_VERSION}" MODULE REQUIRED)
  list(POP_FRONT CMAKE_MODULE_PATH)
  set(SP_SODIUM ON)
endif()
if(SP_SODIUM)
  set(SP_BUILD_SODIUM 1)
else()
  set(SP_BUILD_SODIUM 0)
endif()

option(SP_BUILD_GRPC "Build sp_grpc, the optional schema-driven gRPC client and offline schema bundle loader" OFF)
set(SP_GRPC_ZLIB "OFF" CACHE STRING "Enable gzip compression in sp_grpc via zlib: OFF, AUTO, or ON")
set_property(CACHE SP_GRPC_ZLIB PROPERTY STRINGS OFF AUTO ON)
set(SP_GRPC_NGHTTP2 "OFF" CACHE STRING "Enable full-duplex HTTP/2 Client/Bidi-Stream via libnghttp2 in sp_transport: OFF, AUTO, or ON")
set_property(CACHE SP_GRPC_NGHTTP2 PROPERTY STRINGS OFF AUTO ON)

string(TOUPPER "${SP_GRPC_ZLIB}" SP_GRPC_ZLIB_MODE)
set(_sp_tri_valid_modes AUTO ON OFF TRUE FALSE YES NO 1 0)
if(NOT SP_GRPC_ZLIB_MODE IN_LIST _sp_tri_valid_modes)
  message(FATAL_ERROR "SP_GRPC_ZLIB must be OFF, AUTO, or ON")
endif()
string(TOUPPER "${SP_GRPC_NGHTTP2}" SP_GRPC_NGHTTP2_MODE)
if(NOT SP_GRPC_NGHTTP2_MODE IN_LIST _sp_tri_valid_modes)
  message(FATAL_ERROR "SP_GRPC_NGHTTP2 must be OFF, AUTO, or ON")
endif()

set(SP_BUILD_GRPC_VAL 0)
set(SP_BUILD_GRPC_ZLIB_VAL 0)
set(SP_BUILD_GRPC_NGHTTP2_VAL 0)
if(SP_BUILD_GRPC)
  set(SP_BUILD_GRPC_VAL 1)
  if(SP_GRPC_ZLIB_MODE STREQUAL "AUTO")
    find_package(ZLIB QUIET)
    if(ZLIB_FOUND)
      set(SP_BUILD_GRPC_ZLIB_VAL 1)
    endif()
  elseif(SP_GRPC_ZLIB_MODE)
    find_package(ZLIB REQUIRED)
    set(SP_BUILD_GRPC_ZLIB_VAL 1)
  endif()
elseif(NOT SP_GRPC_ZLIB_MODE STREQUAL "OFF" AND NOT SP_GRPC_ZLIB_MODE STREQUAL "FALSE" AND NOT SP_GRPC_ZLIB_MODE STREQUAL "NO" AND NOT SP_GRPC_ZLIB_MODE STREQUAL "0" AND NOT SP_GRPC_ZLIB_MODE STREQUAL "AUTO")
  message(FATAL_ERROR "SP_GRPC_ZLIB=ON requires SP_BUILD_GRPC=ON")
endif()
if(SP_GRPC_NGHTTP2_MODE STREQUAL "AUTO")
  if(SP_BUILD_GRPC AND SP_TRANSPORT)
    list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
    find_package(nghttp2 MODULE QUIET)
    list(POP_FRONT CMAKE_MODULE_PATH)
    find_package(OpenSSL QUIET COMPONENTS SSL Crypto)
    if(nghttp2_FOUND AND OpenSSL_FOUND)
      set(SP_BUILD_GRPC_NGHTTP2_VAL 1)
    else()
      message(STATUS "nghttp2 or OpenSSL development files not found: SP_GRPC_NGHTTP2 disabled in AUTO mode")
    endif()
  endif()
elseif(NOT SP_GRPC_NGHTTP2_MODE STREQUAL "OFF" AND NOT SP_GRPC_NGHTTP2_MODE STREQUAL "FALSE" AND NOT SP_GRPC_NGHTTP2_MODE STREQUAL "NO" AND NOT SP_GRPC_NGHTTP2_MODE STREQUAL "0")
  if(NOT SP_BUILD_GRPC OR NOT SP_TRANSPORT)
    message(FATAL_ERROR "SP_GRPC_NGHTTP2=ON requires SP_BUILD_GRPC=ON and SP_TRANSPORT=ON")
  endif()
  list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
  find_package(nghttp2 MODULE REQUIRED)
  list(POP_FRONT CMAKE_MODULE_PATH)
  find_package(OpenSSL REQUIRED COMPONENTS SSL Crypto)
  set(SP_BUILD_GRPC_NGHTTP2_VAL 1)
endif()

set(SP_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_config.h.in" "${SP_GENERATED_INCLUDE_DIR}/sp/build_config.h" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_configuration.py"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/FindSodium.cmake.in"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/dependencies.json"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/runtime-defaults.json"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/error-policy.json"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/descriptor-policy.json"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/codec-defaults.json"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/archive-custody.json"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/catalogue-refresh.json"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/model-catalog.json"
  "${CMAKE_CURRENT_SOURCE_DIR}/config/models.json")
execute_process(
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_configuration.py"
    --runtime "${CMAKE_CURRENT_SOURCE_DIR}/config/runtime-defaults.json"
    --errors "${CMAKE_CURRENT_SOURCE_DIR}/config/error-policy.json"
    --descriptor-policy "${CMAKE_CURRENT_SOURCE_DIR}/config/descriptor-policy.json"
    --codec-defaults "${CMAKE_CURRENT_SOURCE_DIR}/config/codec-defaults.json"
    --archive-custody "${CMAKE_CURRENT_SOURCE_DIR}/config/archive-custody.json"
    --catalogue-refresh "${CMAKE_CURRENT_SOURCE_DIR}/config/catalogue-refresh.json"
    --asset model_catalog_json "${CMAKE_CURRENT_SOURCE_DIR}/config/model-catalog.json"
    --asset model_catalogue_json "${CMAKE_CURRENT_SOURCE_DIR}/config/models.json"
    --output "${SP_GENERATED_INCLUDE_DIR}/sp/config_defaults.h"
  RESULT_VARIABLE SP_CONFIGURATION_RESULT)
if(NOT SP_CONFIGURATION_RESULT EQUAL 0)
  message(FATAL_ERROR "Closed configuration generation failed")
endif()
# Only the libcurl transport (and the tests and tools built on it) uses Asio. A directory named with ASIO_ROOT or
# YYJSON_ROOT is searched as given: a cross toolchain such as Emscripten otherwise looks only below its sysroot.
if(SP_TRANSPORT)
  if(ASIO_ROOT)
    find_path(SP_ASIO_INCLUDE_DIR asio.hpp HINTS "${ASIO_ROOT}/include" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH DOC "standalone Asio headers")
  endif()
  find_path(SP_ASIO_INCLUDE_DIR asio.hpp HINTS "${ASIO_ROOT}/include" DOC "standalone Asio headers")
  if(NOT SP_ASIO_INCLUDE_DIR)
    message(FATAL_ERROR "standalone Asio not found: install libasio-dev or pass -DASIO_ROOT=<dir containing include/asio.hpp>")
  endif()
endif()

# JSON backend selection: neojson (v0.2.1+ raw_view) or yyjson.
# Configuration never downloads dependencies or replaces a system package.
set(SP_JSON_BACKEND "AUTO" CACHE STRING "JSON parser backend: AUTO, NEOJSON, or YYJSON")
set_property(CACHE SP_JSON_BACKEND PROPERTY STRINGS AUTO NEOJSON YYJSON)
string(TOUPPER "${SP_JSON_BACKEND}" SP_JSON_BACKEND_MODE)
set(_sp_json_backend_valid_modes AUTO NEOJSON YYJSON)
if(NOT SP_JSON_BACKEND_MODE IN_LIST _sp_json_backend_valid_modes)
  message(FATAL_ERROR "SP_JSON_BACKEND must be AUTO, NEOJSON, or YYJSON")
endif()
set(NEOJSON_ROOT "${NEOJSON_ROOT}" CACHE PATH "neojson installation or source directory")
set(YYJSON_ROOT "${YYJSON_ROOT}" CACHE PATH "yyjson installation or source directory")
set(SP_USE_NEOJSON OFF)
set(SP_NEOJSON_SOURCE "")
set(SP_EXTERNAL_NEOJSON OFF)
set(SP_EXTERNAL_YYJSON OFF)
if(SP_JSON_BACKEND_MODE STREQUAL "NEOJSON")
  set(SP_USE_NEOJSON ON)
elseif(SP_JSON_BACKEND_MODE STREQUAL "AUTO")
  if(NEOJSON_ROOT OR (TARGET neojson::neojson AND NOT YYJSON_ROOT))
    set(SP_USE_NEOJSON ON)
  elseif(NOT YYJSON_ROOT)
    find_package(neojson 0.2.1 CONFIG QUIET)
    if(neojson_FOUND)
      set(SP_USE_NEOJSON ON)
    endif()
  endif()
endif()
if(SP_USE_NEOJSON)
  if(NEOJSON_ROOT AND EXISTS "${NEOJSON_ROOT}/src/json.cpp" AND EXISTS "${NEOJSON_ROOT}/vendor/yyjson/yyjson.c" AND EXISTS "${NEOJSON_ROOT}/include/neojson/raw_view.hpp")
    set(_sp_neojson_version "")
    if(EXISTS "${NEOJSON_ROOT}/include/neojson/json.hpp")
      file(STRINGS "${NEOJSON_ROOT}/include/neojson/json.hpp" _sp_neojson_ver_line REGEX "^#define NEOJSON_VERSION_STRING ")
      string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" _sp_neojson_version "${_sp_neojson_ver_line}")
    endif()
    if(NOT _sp_neojson_version OR _sp_neojson_version VERSION_LESS "0.2.1")
      message(FATAL_ERROR "NEOJSON_ROOT (${NEOJSON_ROOT}) must be neojson 0.2.1 or newer (found '${_sp_neojson_version}')")
    endif()
    set(SP_NEOJSON_SOURCE "${NEOJSON_ROOT}/src/json.cpp")
    add_library(sp_neojson_yyjson OBJECT "${NEOJSON_ROOT}/vendor/yyjson/yyjson.c")
    set_target_properties(sp_neojson_yyjson PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
    target_compile_definitions(sp_neojson_yyjson PRIVATE yyjson_api=)
    add_library(sp_neojson OBJECT "${SP_NEOJSON_SOURCE}")
    set_target_properties(sp_neojson PROPERTIES
      POSITION_INDEPENDENT_CODE ON
      CXX_STANDARD 17
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON)
    target_include_directories(sp_neojson SYSTEM PRIVATE "${NEOJSON_ROOT}/include" "${NEOJSON_ROOT}/vendor/yyjson")
  else()
    if(NOT TARGET neojson::neojson)
      if(NEOJSON_ROOT)
        find_package(neojson 0.2.1 CONFIG REQUIRED HINTS "${NEOJSON_ROOT}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
      else()
        find_package(neojson 0.2.1 CONFIG REQUIRED)
      endif()
    endif()
    set(SP_EXTERNAL_NEOJSON ON)
  endif()
else()
  if(YYJSON_ROOT)
    find_path(SP_YYJSON_INCLUDE_DIR yyjson.h HINTS "${YYJSON_ROOT}" "${YYJSON_ROOT}/src" "${YYJSON_ROOT}/include" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
  endif()
  find_path(SP_YYJSON_INCLUDE_DIR yyjson.h HINTS "${YYJSON_ROOT}" "${YYJSON_ROOT}/src" "${YYJSON_ROOT}/include")
  if(NOT SP_YYJSON_INCLUDE_DIR)
    message(FATAL_ERROR "yyjson not found: install yyjson or pass -DYYJSON_ROOT=<source or installation directory> (or -DNEOJSON_ROOT=<neojson directory>)")
  endif()
  find_file(SP_YYJSON_SOURCE yyjson.c PATHS "${SP_YYJSON_INCLUDE_DIR}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
  if(SP_YYJSON_SOURCE)
    # Embed the parser objects in sp_json, not an unexported static dependency.
    add_library(sp_yyjson OBJECT "${SP_YYJSON_SOURCE}")
    set_target_properties(sp_yyjson PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(sp_yyjson SYSTEM INTERFACE "${SP_YYJSON_INCLUDE_DIR}")
  else()
    find_library(SP_YYJSON_LIBRARY yyjson HINTS "${YYJSON_ROOT}/lib" REQUIRED)
    add_library(sp_yyjson UNKNOWN IMPORTED)
    set_target_properties(sp_yyjson PROPERTIES IMPORTED_LOCATION "${SP_YYJSON_LIBRARY}"
                          INTERFACE_INCLUDE_DIRECTORIES "${SP_YYJSON_INCLUDE_DIR}")
    if(NOT TARGET yyjson::yyjson)
      add_library(yyjson::yyjson UNKNOWN IMPORTED)
      set_target_properties(yyjson::yyjson PROPERTIES
        IMPORTED_LOCATION "${SP_YYJSON_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${SP_YYJSON_INCLUDE_DIR}")
    endif()
  endif()
endif()

add_library(sp_core src/core/media.cpp src/core/native.cpp src/core/native_archive.cpp src/core/pricing.cpp src/core/endpoint_pricing.cpp src/core/enum_names.cpp src/core/failure.cpp)
# The archive's file custody backend (core/native_archive_fs.h): POSIX and Windows have one, WebAssembly does not and
# refuses with a typed error.
if(SP_WASM)
  target_sources(sp_core PRIVATE src/core/native_archive_fs_unavailable.cpp)
else()
  target_sources(sp_core PRIVATE src/core/native_archive_fs.cpp)
endif()
if(SP_SODIUM)
  target_sources(sp_core PRIVATE src/core/native_archive_custody.cpp)
  target_link_libraries(sp_core PRIVATE sodium::sodium)
  set(SP_SODIUM_STAGED_LICENSE "${CMAKE_CURRENT_BINARY_DIR}/third_party/libsodium/LICENSE")
  set(SP_SODIUM_UNPACK_DIR "${CMAKE_CURRENT_BINARY_DIR}/_libsodium_src")
  if(SODIUM_ARCHIVE OR SODIUM_CACHE_DIR)
    set(_sp_unpack_license_args
      --dependencies "${CMAKE_CURRENT_SOURCE_DIR}/config/dependencies.json"
      --unpack-dir "${SP_SODIUM_UNPACK_DIR}"
      --offline)
    if(SODIUM_ARCHIVE)
      list(APPEND _sp_unpack_license_args --archive "${SODIUM_ARCHIVE}")
    endif()
    if(SODIUM_CACHE_DIR)
      list(APPEND _sp_unpack_license_args --cache-dir "${SODIUM_CACHE_DIR}")
    endif()
    add_custom_command(
      OUTPUT "${SP_SODIUM_STAGED_LICENSE}"
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/fetch_libsodium.py" ${_sp_unpack_license_args}
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/third_party/libsodium"
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different
              "${SP_SODIUM_UNPACK_DIR}/libsodium-${SP_SODIUM_PINNED_VERSION}/LICENSE"
              "${SP_SODIUM_STAGED_LICENSE}"
      DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/fetch_libsodium.py"
              "${CMAKE_CURRENT_SOURCE_DIR}/config/dependencies.json"
      VERBATIM)
    add_custom_target(sp_libsodium_license ALL DEPENDS "${SP_SODIUM_STAGED_LICENSE}")
  elseif(Sodium_LICENSE_FILE AND EXISTS "${Sodium_LICENSE_FILE}")
    add_custom_command(
      OUTPUT "${SP_SODIUM_STAGED_LICENSE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/third_party/libsodium"
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different
              "${Sodium_LICENSE_FILE}"
              "${SP_SODIUM_STAGED_LICENSE}"
      DEPENDS "${Sodium_LICENSE_FILE}"
      VERBATIM)
    add_custom_target(sp_libsodium_license ALL DEPENDS "${SP_SODIUM_STAGED_LICENSE}")
  endif()
else()
  target_sources(sp_core PRIVATE src/core/native_archive_custody_unavailable.cpp)
endif()
target_compile_options(sp_core PRIVATE ${SP_WARNING_OPTIONS})
target_link_libraries(sp_core PUBLIC sp_json sp_descriptor)
if(WIN32)
  target_link_libraries(sp_core PRIVATE advapi32)
endif()

# sp_json is the lowest layer, so it also hosts the in-tree SHA-256/HMAC/entropy primitives (sp::crypto,
# src/crypto) that sp_descriptor, sp_core and the runtime use; nothing links OpenSSL.
add_library(sp_json src/json/json.cpp src/crypto/crypto.cpp)
target_compile_options(sp_json PRIVATE ${SP_WARNING_OPTIONS})
if(WIN32)
  target_link_libraries(sp_json PRIVATE bcrypt)
endif()
if(SP_USE_NEOJSON)
  target_compile_definitions(sp_json PRIVATE SP_USE_NEOJSON=1)
  if(SP_NEOJSON_SOURCE)
    target_sources(sp_json PRIVATE $<TARGET_OBJECTS:sp_neojson> $<TARGET_OBJECTS:sp_neojson_yyjson>)
    target_include_directories(sp_json SYSTEM PRIVATE "${NEOJSON_ROOT}/include")
  else()
    target_link_libraries(sp_json PRIVATE neojson::neojson)
  endif()
elseif(SP_YYJSON_SOURCE)
  target_sources(sp_json PRIVATE $<TARGET_OBJECTS:sp_yyjson>)
  target_include_directories(sp_json SYSTEM PRIVATE "${SP_YYJSON_INCLUDE_DIR}")
  set(SP_EXTERNAL_YYJSON OFF)
else()
  target_link_libraries(sp_json PRIVATE yyjson::yyjson)
  set(SP_EXTERNAL_YYJSON ON)
endif()

add_library(sp_descriptor src/descriptor/descriptor.cpp src/descriptor/policy.cpp src/descriptor/catalogue.cpp
                          src/descriptor/value_schema.cpp)
target_compile_options(sp_descriptor PRIVATE ${SP_WARNING_OPTIONS})
target_link_libraries(sp_descriptor PUBLIC sp_json)

add_library(sp_codecs src/codecs/accumulator.cpp src/codecs/request_routing.cpp src/codecs/served_model.cpp src/codecs/media_input.cpp src/codecs/media_output.cpp
            src/codecs/chat.cpp src/codecs/chat_request.cpp
            src/codecs/messages.cpp src/codecs/messages_request.cpp
            src/codecs/responses.cpp src/codecs/responses_request.cpp
            src/codecs/gemini.cpp src/codecs/gemini_request.cpp
            src/codecs/interactions.cpp src/codecs/interactions_request.cpp
            src/codecs/images.cpp src/codecs/images_request.cpp
            src/codecs/decisions.cpp src/codecs/decisions_request.cpp
            src/codecs/embeddings.cpp src/codecs/embeddings_request.cpp src/codecs/rerank.cpp src/codecs/rerank_request.cpp
            src/codecs/moderation.cpp src/codecs/moderation_request.cpp src/codecs/speech.cpp src/codecs/speech_request.cpp
            src/codecs/transcription.cpp src/codecs/transcription_request.cpp src/codecs/jobs.cpp src/codecs/jobs_request.cpp
            src/codecs/videos.cpp src/codecs/videos_request.cpp src/codecs/realtime.cpp
            src/codecs/realtime_translations.cpp src/codecs/realtime_translations_request.cpp
            src/codecs/files.cpp src/codecs/files_request.cpp
            src/codecs/batches.cpp src/codecs/batches_request.cpp src/codecs/stores.cpp src/codecs/stores_request.cpp src/codecs/tokens.cpp src/codecs/tokens_request.cpp src/codecs/webhooks.cpp src/codecs/interaction_jobs.cpp src/codecs/response_jobs.cpp
            src/codecs/generations.cpp src/codecs/generations_request.cpp
            src/codecs/auth_tokens.cpp src/codecs/auth_tokens_request.cpp
            src/codecs/live_sessions.cpp src/codecs/live_sessions_request.cpp
            src/codecs/skills.cpp src/codecs/skills_request.cpp
            src/codecs/containers.cpp src/codecs/containers_request.cpp
            src/codecs/conversations.cpp src/codecs/conversations_request.cpp
            src/codecs/voices.cpp src/codecs/voices_request.cpp
            src/codecs/responses_ws.cpp
            src/codecs/endpoint.cpp)
target_compile_options(sp_codecs PRIVATE ${SP_WARNING_OPTIONS})
target_link_libraries(sp_codecs PUBLIC sp_core sp_json sp_descriptor)

# Wire types, SSE framing and the I/O-thread marker: everything the runtime client needs from the
# transport without libcurl.
add_library(sp_wire src/transport/sse_framer.cpp src/transport/ws_frame.cpp src/transport/grpc_frame.cpp src/transport/protobuf_tlv.cpp src/transport/io_thread.cpp)
target_compile_options(sp_wire PRIVATE ${SP_WARNING_OPTIONS})
# The libcurl backend and the public Client constructor that uses it.
if(SP_TRANSPORT)
add_library(sp_transport src/transport/http_transport.cpp src/transport/real_attempt_transport.cpp src/transport/catalogue_refresh.cpp
            src/transport/realtime_session.cpp src/transport/responses_ws_session.cpp)
target_include_directories(sp_transport SYSTEM PRIVATE "${SP_ASIO_INCLUDE_DIR}")
target_compile_definitions(sp_transport PRIVATE ASIO_STANDALONE ASIO_NO_DEPRECATED)
target_compile_options(sp_transport PRIVATE ${SP_WARNING_OPTIONS})
target_link_libraries(sp_transport PUBLIC sp_runtime sp_wire sp_core Threads::Threads PRIVATE CURL::libcurl)
if(SP_BUILD_GRPC)
  target_sources(sp_transport PRIVATE src/transport/grpc_client_transport.cpp)
  target_link_libraries(sp_transport PUBLIC sp_grpc)
  if(SP_BUILD_GRPC_NGHTTP2_VAL)
    target_sources(sp_transport PRIVATE src/transport/h2_session.cpp)
    target_link_libraries(sp_transport PRIVATE nghttp2::nghttp2 OpenSSL::SSL OpenSSL::Crypto)
  endif()
endif()
if(WIN32)
  target_link_libraries(sp_transport PRIVATE ws2_32)
  target_compile_definitions(sp_transport PRIVATE _WIN32_WINNT=0x0601)
endif()
endif()

add_library(sp_runtime src/runtime/client.cpp src/runtime/policy.cpp src/runtime/request_facts.cpp src/runtime/cost.cpp src/configuration/runtime_policy.cpp)
target_compile_options(sp_runtime PRIVATE ${SP_WARNING_OPTIONS})
target_link_libraries(sp_runtime PUBLIC sp_core sp_codecs sp_wire sp_descriptor sp_json)

if(SP_BUILD_GRPC)
  add_library(sp_grpc
    src/grpc/descriptor.cpp
    src/grpc/status.cpp
    src/grpc/compression.cpp
    src/grpc/value.cpp
    src/grpc/client.cpp)
  target_compile_options(sp_grpc PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_grpc PUBLIC sp_wire sp_descriptor sp_json sp_core sp_runtime)
  if(SP_BUILD_GRPC_ZLIB_VAL)
    target_link_libraries(sp_grpc PRIVATE ZLIB::ZLIB)
  endif()
endif()

if(APPLE)
  set(SP_LIBRARY_INSTALL_RPATH "@loader_path")
elseif(UNIX)
  set(SP_LIBRARY_INSTALL_RPATH "$ORIGIN")
endif()

# The JavaScript reference host: an executor and a fetch transport for the host seam (runtime/host.h).
if(SP_BUILD_JS_HOST)
  add_library(sp_js_host src/runtime/js_host.cpp)
  target_compile_options(sp_js_host PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_js_host PUBLIC sp_runtime)
endif()

set(SP_COMPONENTS core json descriptor codecs wire runtime)
if(SP_BUILD_GRPC)
  list(APPEND SP_COMPONENTS grpc)
endif()
if(SP_TRANSPORT)
  list(APPEND SP_COMPONENTS transport)
endif()
if(SP_BUILD_JS_HOST)
  list(APPEND SP_COMPONENTS js_host)
endif()
foreach(component ${SP_COMPONENTS})
  add_library(SchemaProvider::${component} ALIAS sp_${component})
  target_include_directories(sp_${component} PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>"
    "$<BUILD_INTERFACE:${SP_GENERATED_INCLUDE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/SchemaProvider>")
  target_compile_features(sp_${component} PUBLIC cxx_std_20)
  set_target_properties(sp_${component} PROPERTIES
    EXPORT_NAME ${component}
    POSITION_INDEPENDENT_CODE ON
    SOVERSION 7
    INSTALL_RPATH "${SP_LIBRARY_INSTALL_RPATH}"
    WINDOWS_EXPORT_ALL_SYMBOLS ON)
  if(NOT SP_THREADS)
    # Exported with the target: Asio is header-only, so a consumer that includes it must agree (see sp/build_config.h).
    target_compile_definitions(sp_${component} PUBLIC ASIO_DISABLE_THREADS)
  endif()
  if(SP_EXCEPTION_FLAGS)
    target_compile_options(sp_${component} PUBLIC ${SP_EXCEPTION_FLAGS})
    target_link_options(sp_${component} PUBLIC ${SP_EXCEPTION_FLAGS})
  endif()
endforeach()

include(cmake/SchemaProviderInstall.cmake)

if(SP_BUILD_CANARY)
add_library(sp_qualification STATIC src/qualification/catalog.cpp src/qualification/meter.cpp)
target_include_directories(sp_qualification PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src "${SP_GENERATED_INCLUDE_DIR}")
target_compile_options(sp_qualification PRIVATE ${SP_WARNING_OPTIONS})
target_link_libraries(sp_qualification PRIVATE sp_json)

add_library(sp_canary_core STATIC src/canary/profile.cpp src/canary/ledger.cpp
            src/canary/runner.cpp src/canary/vision.cpp src/canary/report.cpp)
target_include_directories(sp_canary_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(sp_canary_core PRIVATE ${SP_WARNING_OPTIONS})
target_link_libraries(sp_canary_core PUBLIC sp_core PRIVATE sp_runtime sp_codecs sp_descriptor sp_json sp_transport sp_qualification)
add_executable(sp_canary tools/canary_main.cpp)
target_compile_options(sp_canary PRIVATE ${SP_WARNING_OPTIONS})
target_link_libraries(sp_canary PRIVATE sp_canary_core)
endif()

if(SP_BUILD_TESTS)
  enable_testing()
  # Model-free peers are required for the TLS and HTTP/2 gates, never silently skipped.
  find_program(SP_NODE node REQUIRED)
  find_program(SP_OPENSSL openssl REQUIRED)
  # ThreadSanitizer's shadow memory needs a fixed address-space layout; kernels with high mmap
  # entropy (this WSL2 kernel) abort with "unexpected memory mapping" unless ASLR is off.
  set(sp_test_runner "")
  if(SP_SANITIZE STREQUAL "thread")
    find_program(SP_SETARCH setarch)
    if(SP_SETARCH)
      set(sp_test_runner ${SP_SETARCH} ${CMAKE_SYSTEM_PROCESSOR} -R)
    endif()
  endif()
  if(MSVC)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
  endif()
  if(WIN32)
    add_compile_definitions(_WIN32_WINNT=0x0601)
  endif()
  # MSVC refuses a string literal over 16380 bytes (C2026); the generator writes a large asset as a character array.
  add_test(NAME embedded_configuration_literals COMMAND "${Python3_EXECUTABLE}" -c
    "import sys; sys.exit(any(len(line) > 16384 for line in open(sys.argv[1], encoding='utf-8')))"
    "${SP_GENERATED_INCLUDE_DIR}/sp/config_defaults.h")
  if(SP_BUILD_CANARY)
    add_executable(sp_qualification_meter_test tests/qualification_meter_test.cpp)
    target_compile_options(sp_qualification_meter_test PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_qualification_meter_test PRIVATE sp_qualification sp_json Threads::Threads)
    add_test(NAME qualification_meter COMMAND ${sp_test_runner} $<TARGET_FILE:sp_qualification_meter_test> "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(qualification_meter PROPERTIES TIMEOUT 120)
  endif()
  # In-tree SHA-256/HMAC/entropy primitives: published vectors, hashlib-generated tables, both the
  # accelerated and the portable path, streaming, misuse, constant-time and randomness behavior.
  add_executable(sp_crypto_tests tests/crypto_test.cpp)
  target_compile_options(sp_crypto_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_crypto_tests PRIVATE sp_json Threads::Threads)
  foreach(group sha256_vectors sha256_streaming sha256_large hmac_sha256 constant_time random backends_agree concurrent)
    add_test(NAME crypto_${group} COMMAND ${sp_test_runner} $<TARGET_FILE:sp_crypto_tests> ${group})
    set_tests_properties(crypto_${group} PROPERTIES TIMEOUT 300)
  endforeach()
  # Fixed-input persisted canary fingerprints must keep their OpenSSL-era framing.
  add_executable(sp_crypto_golden_tests tests/crypto_golden_test.cpp)
  target_compile_options(sp_crypto_golden_tests PRIVATE ${SP_WARNING_OPTIONS})
  if(SP_BUILD_CANARY)
    target_link_libraries(sp_crypto_golden_tests PRIVATE sp_canary_core sp_descriptor sp_json)
  else()
    # The fingerprint implementation is POSIX-only; the gate reports its capability skip.
    target_link_libraries(sp_crypto_golden_tests PRIVATE sp_descriptor sp_json)
    target_compile_definitions(sp_crypto_golden_tests PRIVATE SP_GOLDEN_WITHOUT_CANARY)
  endif()
  add_test(NAME crypto_golden COMMAND ${sp_test_runner} $<TARGET_FILE:sp_crypto_golden_tests>)
  set_tests_properties(crypto_golden PROPERTIES SKIP_RETURN_CODE 77)
  # Differential check against OpenSSL's libcrypto. OpenSSL is linked into this one test only.
  find_package(OpenSSL COMPONENTS Crypto)
  if(OpenSSL_FOUND)
    add_executable(sp_crypto_openssl_differential_tests tests/crypto_openssl_differential_test.cpp)
    target_compile_options(sp_crypto_openssl_differential_tests PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_crypto_openssl_differential_tests PRIVATE sp_json OpenSSL::Crypto)
    add_test(NAME crypto_openssl_differential COMMAND ${sp_test_runner} $<TARGET_FILE:sp_crypto_openssl_differential_tests>)
    set_tests_properties(crypto_openssl_differential PROPERTIES TIMEOUT 300)
  else()
    message(STATUS "crypto_openssl_differential skipped: OpenSSL development files not found (test-only dependency)")
  endif()
  if(NOT WIN32)
    # Permission, symlink, rename and restart custody of the archive directory is POSIX semantics.
    add_executable(sp_native_archive_tests tests/native_archive_test.cpp)
    target_compile_options(sp_native_archive_tests PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_native_archive_tests PRIVATE sp_core sp_codecs Threads::Threads)
    add_test(NAME native_archive COMMAND ${sp_test_runner} $<TARGET_FILE:sp_native_archive_tests>)
    set_tests_properties(native_archive PROPERTIES TIMEOUT 180)
    if(NOT BUILD_SHARED_LIBS)
      # The refusal of a target without file custody (WebAssembly), exercised on this host: the test compiles
      # native_archive.cpp with the unavailable backend itself, ahead of the library's file backend.
      add_executable(sp_native_archive_unavailable_tests tests/native_archive_unavailable_test.cpp
                     src/core/native_archive.cpp src/core/native_archive_fs_unavailable.cpp)
      target_compile_options(sp_native_archive_unavailable_tests PRIVATE ${SP_WARNING_OPTIONS})
      target_link_libraries(sp_native_archive_unavailable_tests PRIVATE sp_core sp_codecs Threads::Threads)
      add_test(NAME native_archive_unavailable COMMAND ${sp_test_runner} $<TARGET_FILE:sp_native_archive_unavailable_tests>)
      set_tests_properties(native_archive_unavailable PROPERTIES TIMEOUT 120)
    endif()
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(sp_native_archive_key_residue_tests tests/native_archive_key_residue_test.cpp)
    target_compile_options(sp_native_archive_key_residue_tests PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_native_archive_key_residue_tests PRIVATE sp_core sp_codecs Threads::Threads)
    add_test(NAME native_archive_key_residue COMMAND ${sp_test_runner} $<TARGET_FILE:sp_native_archive_key_residue_tests>)
    # Unsupported forensic heaps return 77; sanitizer failure exits remain failures.
    set_tests_properties(native_archive_key_residue PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
  endif()


  # A positive control separates const-view failures from broken include/toolchain setup.
  function(sp_check_runtime_result)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    foreach(mutation_case RANGE 0 4)
      try_compile(result_compiles
                  "${CMAKE_CURRENT_BINARY_DIR}/runtime-result-${mutation_case}"
                  "${CMAKE_CURRENT_SOURCE_DIR}/tests/runtime_result_compile.cpp"
                  CMAKE_FLAGS -DCMAKE_CXX_STANDARD=20 -DCMAKE_CXX_STANDARD_REQUIRED=ON
                  COMPILE_DEFINITIONS "-I${CMAKE_CURRENT_SOURCE_DIR}/src"
                                      "-I${SP_GENERATED_INCLUDE_DIR}"
                                      "-DSP_MUTATION_CASE=${mutation_case}"
                  OUTPUT_VARIABLE compile_output)
      if(mutation_case EQUAL 0 AND NOT result_compiles)
        message(FATAL_ERROR "Runtime result read-only control did not compile: ${compile_output}")
      elseif(mutation_case GREATER 0 AND result_compiles)
        message(FATAL_ERROR "Runtime result mutation ${mutation_case} unexpectedly compiled")
      endif()
    endforeach()
    message(STATUS "Runtime Result: read-only control compiled; four mutations rejected")
  endfunction()
  sp_check_runtime_result()
  add_executable(sp_loopback_server tests/support/loopback_server.cpp)
  target_include_directories(sp_loopback_server PRIVATE ${SP_ASIO_INCLUDE_DIR})
  target_compile_definitions(sp_loopback_server PRIVATE ASIO_STANDALONE ASIO_NO_DEPRECATED)
  target_compile_options(sp_loopback_server PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_loopback_server PRIVATE Threads::Threads)
  if(WIN32)
    target_link_libraries(sp_loopback_server PRIVATE ws2_32)
    target_compile_definitions(sp_loopback_server PRIVATE _WIN32_WINNT=0x0601)
  endif()

  add_executable(sp_transport_tests tests/transport_properties_test.cpp)
  target_compile_options(sp_transport_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_transport_tests PRIVATE sp_transport)
  if(WIN32)
    target_link_libraries(sp_transport_tests PRIVATE psapi ws2_32)
  endif()
  if(NOT WIN32)
    # The optional real-QUIC scenarios drive a Python peer through fork/exec.
    add_executable(sp_http3_scenarios tests/http3_transport_scenarios.cpp)
    target_compile_options(sp_http3_scenarios PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_http3_scenarios PRIVATE sp_transport)
    if(SP_HTTP3_PYTHON)
      add_test(NAME http3_scenarios COMMAND ${sp_test_runner} $<TARGET_FILE:sp_http3_scenarios>
        "${SP_HTTP3_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/support/http3_peer.py" all)
      set_tests_properties(http3_scenarios PROPERTIES TIMEOUT 180)
    endif()
  endif()

  add_executable(sp_sse_tests tests/sse_framer_test.cpp)
  target_link_libraries(sp_sse_tests PRIVATE sp_transport)
  add_executable(sp_ws_frame_tests tests/ws_frame_test.cpp)
  target_link_libraries(sp_ws_frame_tests PRIVATE sp_wire)
  target_compile_options(sp_ws_frame_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_grpc_wire_tests tests/grpc_wire_test.cpp)
  target_link_libraries(sp_grpc_wire_tests PRIVATE sp_wire)
  target_compile_options(sp_grpc_wire_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_realtime_session_tests tests/realtime_session_test.cpp)
  target_link_libraries(sp_realtime_session_tests PRIVATE sp_transport sp_codecs sp_descriptor sp_json)
  add_executable(sp_realtime_tunables_tests tests/realtime_tunables_test.cpp)
  target_link_libraries(sp_realtime_tunables_tests PRIVATE sp_transport sp_codecs sp_descriptor sp_json)
  target_compile_options(sp_realtime_tunables_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_ws_transport_tests tests/ws_transport_test.cpp)
  target_link_libraries(sp_ws_transport_tests PRIVATE sp_transport sp_json)
  target_compile_options(sp_ws_transport_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_http_trailer_tests tests/http_trailer_test.cpp)
  target_link_libraries(sp_http_trailer_tests PRIVATE sp_transport sp_json)
  target_compile_options(sp_http_trailer_tests PRIVATE ${SP_WARNING_OPTIONS})
  # Conformance and live driver of the WebSocket transport; see tests/autobahn/README.md.
  add_executable(sp_catalogue_refresh tools/catalogue_refresh_main.cpp)
  target_link_libraries(sp_catalogue_refresh PRIVATE sp_transport)
  target_compile_options(sp_catalogue_refresh PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_ws_client_tool tests/support/ws_client_tool.cpp)
  target_link_libraries(sp_ws_client_tool PRIVATE sp_transport)
  target_compile_options(sp_ws_client_tool PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_descriptor_tests tests/descriptor_properties_test.cpp)
  target_link_libraries(sp_descriptor_tests PRIVATE sp_descriptor sp_json)
  add_executable(sp_policy_identity_tests tests/policy_identity_test.cpp)
  target_link_libraries(sp_policy_identity_tests PRIVATE sp_core sp_codecs sp_descriptor sp_json)
  add_executable(sp_catalogue_tests tests/catalogue_test.cpp)
  target_link_libraries(sp_catalogue_tests PRIVATE sp_descriptor sp_json)
  add_executable(sp_extension_tests tests/extension_test.cpp)
  target_link_libraries(sp_extension_tests PRIVATE sp_codecs sp_core sp_descriptor sp_json)
  add_executable(sp_pricing_tests tests/pricing_test.cpp)
  target_link_libraries(sp_pricing_tests PRIVATE sp_core sp_descriptor sp_json)
  add_executable(sp_pricing_pins_tests tests/pricing_pins_test.cpp)
  target_link_libraries(sp_pricing_pins_tests PRIVATE sp_core sp_descriptor sp_json)
  add_executable(sp_endpoint_pricing_tests tests/endpoint_pricing_test.cpp)
  target_link_libraries(sp_endpoint_pricing_tests PRIVATE sp_core sp_descriptor sp_json)
  add_executable(sp_pricing_sources_tests tests/pricing_sources_test.cpp)
  target_link_libraries(sp_pricing_sources_tests PRIVATE sp_descriptor sp_json)
  add_executable(sp_host_queries_tests tests/host_queries_test.cpp)
  target_link_libraries(sp_host_queries_tests PRIVATE sp_runtime sp_transport sp_codecs sp_core sp_descriptor sp_json)
  add_executable(sp_endpoint_cost_tests tests/endpoint_cost_test.cpp)
  target_link_libraries(sp_endpoint_cost_tests PRIVATE sp_runtime sp_transport sp_codecs sp_core sp_descriptor sp_json)
  add_executable(sp_images_tests tests/images_test.cpp)
  target_link_libraries(sp_images_tests PRIVATE sp_runtime sp_codecs sp_descriptor sp_json)
  add_executable(sp_decisions_tests tests/decisions_test.cpp)
  target_link_libraries(sp_decisions_tests PRIVATE sp_runtime sp_codecs sp_descriptor sp_json)
  add_executable(sp_endpoints_tests tests/endpoints_test.cpp)
  target_link_libraries(sp_endpoints_tests PRIVATE sp_runtime sp_codecs sp_descriptor sp_json)
  add_executable(sp_credentials_tests tests/credentials_test.cpp)
  target_compile_options(sp_credentials_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_credentials_tests PRIVATE sp_runtime sp_core sp_codecs sp_descriptor sp_json)
  add_executable(sp_realtime_tests tests/realtime_test.cpp)
  target_link_libraries(sp_realtime_tests PRIVATE sp_codecs sp_core sp_descriptor sp_json)
  add_executable(sp_jobs_tests tests/jobs_test.cpp)
  target_link_libraries(sp_jobs_tests PRIVATE sp_runtime sp_codecs sp_descriptor sp_json)
  add_executable(sp_files_tests tests/files_test.cpp)
  target_link_libraries(sp_files_tests PRIVATE sp_runtime sp_codecs sp_descriptor sp_json)
  add_executable(sp_provider_limits_tests tests/provider_limits_test.cpp)
  target_link_libraries(sp_provider_limits_tests PRIVATE sp_codecs sp_descriptor sp_json)
  target_compile_options(sp_provider_limits_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_stores_tests tests/stores_test.cpp)
  target_link_libraries(sp_stores_tests PRIVATE sp_runtime sp_transport sp_codecs sp_core sp_descriptor sp_json)
  add_executable(sp_skills_tests tests/skills_test.cpp)
  target_link_libraries(sp_skills_tests PRIVATE sp_runtime sp_transport sp_codecs sp_core sp_descriptor sp_json)
  target_compile_options(sp_skills_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_containers_tests tests/containers_test.cpp)
  target_link_libraries(sp_containers_tests PRIVATE sp_runtime sp_transport sp_codecs sp_core sp_descriptor sp_json)
  target_compile_options(sp_containers_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_conversations_tests tests/conversations_test.cpp)
  target_link_libraries(sp_conversations_tests PRIVATE sp_runtime sp_transport sp_codecs sp_core sp_descriptor sp_json)
  target_compile_options(sp_conversations_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_voices_tests tests/voices_test.cpp)
  target_link_libraries(sp_voices_tests PRIVATE sp_runtime sp_transport sp_codecs sp_core sp_descriptor sp_json)
  target_compile_options(sp_voices_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_responses_ws_tests tests/responses_ws_test.cpp)
  target_link_libraries(sp_responses_ws_tests PRIVATE sp_transport sp_runtime sp_codecs sp_core sp_descriptor sp_json Threads::Threads)
  target_compile_options(sp_responses_ws_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_batches_tests tests/batches_test.cpp)
  target_link_libraries(sp_batches_tests PRIVATE sp_codecs sp_descriptor sp_json)
  add_executable(sp_tokens_tests tests/tokens_test.cpp)
  target_link_libraries(sp_tokens_tests PRIVATE sp_codecs sp_descriptor sp_json)
  add_executable(sp_webhooks_tests tests/webhooks_test.cpp)
  target_link_libraries(sp_webhooks_tests PRIVATE sp_codecs sp_core sp_json)
  add_executable(sp_routing_check_tests tests/routing_check_test.cpp)
  target_compile_options(sp_routing_check_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_routing_check_tests PRIVATE sp_codecs sp_core sp_descriptor sp_json)
  add_executable(sp_chat_tests tests/chat_semantic_test.cpp)
  target_link_libraries(sp_chat_tests PRIVATE sp_codecs sp_descriptor sp_json sp_transport)
  add_executable(sp_error_reason_tests tests/error_reason_test.cpp)
  target_link_libraries(sp_error_reason_tests PRIVATE sp_runtime sp_transport sp_codecs sp_descriptor sp_json)
  add_executable(sp_stop_reasoning_preservation_tests tests/stop_reasoning_preservation_test.cpp)
  target_link_libraries(sp_stop_reasoning_preservation_tests PRIVATE sp_codecs sp_descriptor sp_json sp_transport)
  target_compile_options(sp_stop_reasoning_preservation_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_messages_tests tests/messages_semantic_test.cpp)
  target_link_libraries(sp_messages_tests PRIVATE sp_codecs sp_descriptor sp_json)
  add_executable(sp_messages_replay_tests tests/messages_replay_test.cpp)
  target_link_libraries(sp_messages_replay_tests PRIVATE sp_codecs sp_descriptor sp_json)
  add_executable(sp_cache_marks_tests tests/cache_marks_test.cpp)
  target_link_libraries(sp_cache_marks_tests PRIVATE sp_runtime sp_transport sp_codecs sp_descriptor sp_json)
  add_executable(sp_native_continuation_tests tests/native_continuation_bounds_test.cpp)
  target_link_libraries(sp_native_continuation_tests PRIVATE sp_codecs sp_descriptor sp_json)
  add_executable(sp_responses_tests tests/responses_semantic_test.cpp)
  target_link_libraries(sp_responses_tests PRIVATE sp_codecs sp_descriptor sp_json sp_transport)
  target_compile_options(sp_responses_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_responses_runtime_tests tests/responses_runtime_test.cpp)
  target_link_libraries(sp_responses_runtime_tests PRIVATE sp_runtime sp_codecs sp_descriptor sp_json sp_transport)
  target_compile_options(sp_responses_runtime_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_vision_inputs_tests tests/vision_inputs_test.cpp)
  target_link_libraries(sp_vision_inputs_tests PRIVATE sp_codecs sp_descriptor sp_json)
  target_compile_options(sp_vision_inputs_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_media_inputs_tests tests/media_inputs_test.cpp)
  target_link_libraries(sp_media_inputs_tests PRIVATE sp_codecs sp_descriptor sp_json)
  target_compile_options(sp_media_inputs_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_media_outputs_tests tests/media_outputs_test.cpp)
  target_link_libraries(sp_media_outputs_tests PRIVATE sp_codecs sp_descriptor sp_json)
  target_compile_options(sp_media_outputs_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_media_controls_tests tests/media_controls_test.cpp)
  target_link_libraries(sp_media_controls_tests PRIVATE sp_codecs sp_descriptor sp_json)
  target_compile_options(sp_media_controls_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_media_runtime_tests tests/media_runtime_test.cpp)
  target_link_libraries(sp_media_runtime_tests PRIVATE sp_runtime sp_transport sp_codecs sp_descriptor sp_json)
  target_compile_options(sp_media_runtime_tests PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_gemini_tests tests/gemini_semantic_test.cpp)
  target_link_libraries(sp_gemini_tests PRIVATE sp_codecs sp_descriptor sp_json)
  add_executable(sp_catalogue_refresh_tests tests/catalogue_refresh_test.cpp)
  target_compile_options(sp_catalogue_refresh_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_catalogue_refresh_tests PRIVATE sp_transport sp_runtime sp_descriptor sp_json)
  add_executable(sp_gemini_runtime_tests tests/gemini_runtime_test.cpp)
  target_link_libraries(sp_gemini_runtime_tests PRIVATE sp_runtime sp_transport sp_codecs sp_descriptor sp_json)
  add_executable(sp_interactions_tests tests/interactions_semantic_test.cpp)
  target_link_libraries(sp_interactions_tests PRIVATE sp_codecs sp_descriptor sp_json)
  add_executable(sp_interactions_runtime_tests tests/interactions_runtime_test.cpp)
  target_link_libraries(sp_interactions_runtime_tests PRIVATE sp_runtime sp_transport sp_codecs sp_descriptor sp_json)
  add_executable(sp_vision_campaign_tests tests/vision_campaign_test.cpp)
  target_link_libraries(sp_vision_campaign_tests PRIVATE sp_runtime sp_transport sp_codecs sp_descriptor sp_json)
  foreach(target sp_gemini_tests sp_gemini_runtime_tests sp_interactions_tests sp_interactions_runtime_tests sp_vision_campaign_tests)
    target_compile_options(${target} PRIVATE ${SP_WARNING_OPTIONS})
  endforeach()
    add_executable(sp_fixture_runner tests/fixture_runner.cpp)
    target_link_libraries(sp_fixture_runner PRIVATE sp_codecs sp_descriptor sp_json sp_transport)
    target_compile_options(sp_fixture_runner PRIVATE ${SP_WARNING_OPTIONS})
  add_executable(sp_runtime_policy_tests tests/runtime_policy_test.cpp)
  target_link_libraries(sp_runtime_policy_tests PRIVATE sp_runtime sp_json)
  add_executable(sp_runtime_scheduler_tests tests/runtime_scheduler_test.cpp)
  target_link_libraries(sp_runtime_scheduler_tests PRIVATE sp_runtime sp_transport sp_json)
    add_executable(sp_runtime_tests tests/runtime_properties_test.cpp)
    target_link_libraries(sp_runtime_tests PRIVATE sp_runtime sp_transport sp_json)
    target_compile_options(sp_runtime_tests PRIVATE ${SP_WARNING_OPTIONS})
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(sp_runtime_footprint_probe tests/runtime_footprint_probe.cpp)
    target_link_libraries(sp_runtime_footprint_probe PRIVATE sp_runtime)
    add_test(NAME runtime_links_no_libcurl COMMAND ${sp_test_runner} $<TARGET_FILE:sp_runtime_footprint_probe>)
    add_test(NAME crypto_runtime_links_no_libcrypto COMMAND ${sp_test_runner} $<TARGET_FILE:sp_runtime_footprint_probe> libcrypto)
  endif()
  # Family x lifecycle matrix: one cell table, one ctest entry per family so the five run in parallel.
  add_executable(sp_matrix_tests tests/matrix_lifecycle_test.cpp)
  target_compile_options(sp_matrix_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_matrix_tests PRIVATE sp_runtime sp_transport sp_codecs sp_descriptor sp_json)
  foreach(matrix_family chat responses messages gemini interactions)
    add_test(NAME matrix_${matrix_family} COMMAND ${sp_test_runner} $<TARGET_FILE:sp_matrix_tests>
             ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/lifecycle_server.mjs ${SP_OPENSSL} ${matrix_family})
    set_tests_properties(matrix_${matrix_family} PROPERTIES TIMEOUT 300)
  endforeach()
  if(SP_BUILD_CANARY)
    add_executable(sp_canary_tests tests/canary_test.cpp)
    target_compile_options(sp_canary_tests PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_canary_tests PRIVATE sp_canary_core sp_json Threads::Threads)
    add_executable(sp_vision_canary_tests tests/vision_canary_test.cpp)
    target_compile_options(sp_vision_canary_tests PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_vision_canary_tests PRIVATE sp_canary_core sp_json Threads::Threads)
    add_executable(sp_vision_control_runtime_tests tests/vision_control_runtime_test.cpp)
    target_compile_options(sp_vision_control_runtime_tests PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_vision_control_runtime_tests PRIVATE sp_canary_core sp_json)
  endif()
  foreach(target sp_runtime_policy_tests sp_runtime_scheduler_tests)
    target_compile_options(${target} PRIVATE ${SP_WARNING_OPTIONS})
  endforeach()
  foreach(target sp_sse_tests sp_descriptor_tests sp_policy_identity_tests sp_catalogue_tests sp_pricing_tests sp_pricing_pins_tests sp_endpoint_pricing_tests sp_pricing_sources_tests sp_extension_tests sp_chat_tests sp_error_reason_tests sp_messages_tests sp_messages_replay_tests sp_native_continuation_tests sp_cache_marks_tests)
    target_compile_options(${target} PRIVATE ${SP_WARNING_OPTIONS})
  endforeach()


    add_test(NAME transport_properties
             COMMAND ${sp_test_runner} $<TARGET_FILE:sp_transport_tests> $<TARGET_FILE:sp_loopback_server>
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)
    set_tests_properties(transport_properties PROPERTIES TIMEOUT 300 ENVIRONMENT "SP_NODE=${SP_NODE};SP_OPENSSL=${SP_OPENSSL}")
  add_test(NAME sse_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_sse_tests>)
  add_test(NAME ws_frame_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_ws_frame_tests>)
  add_test(NAME grpc_wire_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_grpc_wire_tests>)
  add_test(NAME realtime_tunables COMMAND ${sp_test_runner} $<TARGET_FILE:sp_realtime_tunables_tests>)
  add_test(NAME realtime_session_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_realtime_session_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/ws_server.mjs)
  add_test(NAME ws_transport_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_ws_transport_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/ws_server.mjs)
  set_tests_properties(ws_transport_properties PROPERTIES TIMEOUT 180 ENVIRONMENT "SP_OPENSSL=${SP_OPENSSL}")
  add_test(NAME http_trailers COMMAND ${sp_test_runner} $<TARGET_FILE:sp_http_trailer_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/http_trailer_server.mjs)
  set_tests_properties(http_trailers PROPERTIES TIMEOUT 180 ENVIRONMENT "SP_OPENSSL=${SP_OPENSSL}")
  add_test(NAME descriptor_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_descriptor_tests>)
  add_test(NAME policy_identity COMMAND ${sp_test_runner} $<TARGET_FILE:sp_policy_identity_tests>)
  add_test(NAME catalogue_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_catalogue_tests>)
  add_test(NAME pricing_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_pricing_tests>)
  add_test(NAME pricing_pins COMMAND ${sp_test_runner} $<TARGET_FILE:sp_pricing_pins_tests>)
  add_test(NAME endpoint_pricing COMMAND ${sp_test_runner} $<TARGET_FILE:sp_endpoint_pricing_tests>)
  add_test(NAME pricing_sources COMMAND ${sp_test_runner} $<TARGET_FILE:sp_pricing_sources_tests> ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME host_queries_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_host_queries_tests>)
  add_test(NAME endpoint_cost COMMAND ${sp_test_runner} $<TARGET_FILE:sp_endpoint_cost_tests>)
  add_test(NAME images_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_images_tests>)
  add_test(NAME decisions_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_decisions_tests>)
  add_test(NAME endpoints_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_endpoints_tests>)
  add_test(NAME credential_headers COMMAND ${sp_test_runner} $<TARGET_FILE:sp_credentials_tests>)
  add_test(NAME realtime_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_realtime_tests> ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/realtime)
  add_test(NAME jobs_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_jobs_tests>)
  add_test(NAME files_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_files_tests>)
  add_test(NAME stores_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_stores_tests>)
  add_test(NAME skills_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_skills_tests>)
  add_test(NAME containers_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_containers_tests>)
  add_test(NAME conversations_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_conversations_tests>)
  add_test(NAME voices_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_voices_tests>)
  add_test(NAME responses_ws_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_responses_ws_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/ws_server.mjs)
  set_tests_properties(responses_ws_properties PROPERTIES TIMEOUT 180)
  add_test(NAME tokens_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_tokens_tests>)
  add_test(NAME webhooks_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_webhooks_tests>)
  add_test(NAME provider_limits COMMAND ${sp_test_runner} $<TARGET_FILE:sp_provider_limits_tests>)
  add_test(NAME batches_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_batches_tests> ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/batches)
  add_test(NAME extension_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_extension_tests>)
  add_test(NAME chat_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_chat_tests>)
  add_test(NAME routing_check COMMAND ${sp_test_runner} $<TARGET_FILE:sp_routing_check_tests>)
  add_test(NAME error_reason COMMAND ${sp_test_runner} $<TARGET_FILE:sp_error_reason_tests>
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/reason_codes.json)
  add_test(NAME stop_reasoning_preservation COMMAND ${sp_test_runner} $<TARGET_FILE:sp_stop_reasoning_preservation_tests>)
  add_test(NAME messages_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_messages_tests>)
  add_test(NAME messages_replay COMMAND ${sp_test_runner} $<TARGET_FILE:sp_messages_replay_tests>)
  add_test(NAME cache_marks COMMAND ${sp_test_runner} $<TARGET_FILE:sp_cache_marks_tests>)
  add_test(NAME native_continuation_bounds COMMAND ${sp_test_runner} $<TARGET_FILE:sp_native_continuation_tests>)
  add_test(NAME responses_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_responses_tests>)
  add_test(NAME responses_runtime COMMAND ${sp_test_runner} $<TARGET_FILE:sp_responses_runtime_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/responses_server.mjs)
  set_tests_properties(responses_properties responses_runtime PROPERTIES TIMEOUT 300)
  add_test(NAME vision_inputs COMMAND ${sp_test_runner} $<TARGET_FILE:sp_vision_inputs_tests>)
  add_test(NAME media_inputs COMMAND ${sp_test_runner} $<TARGET_FILE:sp_media_inputs_tests>)
  add_test(NAME media_outputs COMMAND ${sp_test_runner} $<TARGET_FILE:sp_media_outputs_tests>)
  add_test(NAME media_controls COMMAND ${sp_test_runner} $<TARGET_FILE:sp_media_controls_tests>)
  add_test(NAME gemini_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_gemini_tests>)
  # The tool is run by the test on POSIX hosts only.
  set(sp_refresh_tool "")
  if(NOT WIN32)
    set(sp_refresh_tool $<TARGET_FILE:sp_catalogue_refresh>)
  endif()
  add_test(NAME catalogue_refresh COMMAND ${sp_test_runner} $<TARGET_FILE:sp_catalogue_refresh_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/listing_server.mjs ${sp_refresh_tool})
  set_tests_properties(catalogue_refresh PROPERTIES TIMEOUT 300)
  add_test(NAME gemini_runtime COMMAND ${sp_test_runner} $<TARGET_FILE:sp_gemini_runtime_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/gemini_server.mjs)
  add_test(NAME interactions_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_interactions_tests>)
  add_test(NAME interactions_runtime COMMAND ${sp_test_runner} $<TARGET_FILE:sp_interactions_runtime_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/interactions_server.mjs)
  add_test(NAME vision_campaign COMMAND ${sp_test_runner} $<TARGET_FILE:sp_vision_campaign_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/vision_server.mjs)
  add_test(NAME media_runtime COMMAND ${sp_test_runner} $<TARGET_FILE:sp_media_runtime_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/media_server.mjs)
  set_tests_properties(vision_inputs gemini_properties gemini_runtime interactions_properties interactions_runtime vision_campaign media_runtime PROPERTIES TIMEOUT 300)
    add_test(NAME chat_fixtures COMMAND ${sp_test_runner} $<TARGET_FILE:sp_fixture_runner> ${SP_NODE}
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/fixture_server.mjs
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/chat
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/openai-chat-descriptor.json)
    add_test(NAME messages_fixtures COMMAND ${sp_test_runner} $<TARGET_FILE:sp_fixture_runner> ${SP_NODE}
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/fixture_server.mjs
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/messages
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/anthropic-messages-descriptor.json)
    set_tests_properties(chat_fixtures messages_fixtures PROPERTIES TIMEOUT 300)
  add_test(NAME runtime_policy COMMAND ${sp_test_runner} $<TARGET_FILE:sp_runtime_policy_tests>)
  add_test(NAME runtime_scheduler COMMAND ${sp_test_runner} $<TARGET_FILE:sp_runtime_scheduler_tests>
           ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/runtime_server.mjs)
    add_test(NAME runtime_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_runtime_tests>
             ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/runtime_server.mjs)
    set_tests_properties(runtime_properties PROPERTIES TIMEOUT 300)
  if(SP_BUILD_CANARY)
    add_test(NAME canary_properties COMMAND ${sp_test_runner} $<TARGET_FILE:sp_canary_tests>
             ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/canary_server.mjs $<TARGET_FILE:sp_canary>)
    set_tests_properties(canary_properties PROPERTIES TIMEOUT 300)
    add_test(NAME vision_canary COMMAND ${sp_test_runner} $<TARGET_FILE:sp_vision_canary_tests>
             ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/vision_server.mjs $<TARGET_FILE:sp_canary>)
    set_tests_properties(vision_canary PROPERTIES TIMEOUT 300)
    add_test(NAME vision_control_runtime COMMAND ${sp_test_runner} $<TARGET_FILE:sp_vision_control_runtime_tests>
             ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/vision_server.mjs $<TARGET_FILE:sp_canary>)
    set_tests_properties(vision_control_runtime PROPERTIES TIMEOUT 300)
  endif()
  set_tests_properties(runtime_policy runtime_scheduler PROPERTIES TIMEOUT 300)
  set_tests_properties(sse_properties descriptor_properties catalogue_properties chat_properties
                       messages_properties messages_replay native_continuation_bounds PROPERTIES TIMEOUT 300)

  # Transport stall bounds (connect / first byte / idle): one binary, one CTest entry per suite. A suite
  # that cannot build its black hole prints STALL_SKIPPED and is reported as skipped, never as passed.
  add_executable(sp_stall_tests tests/stall_timeouts_test.cpp)
  target_compile_options(sp_stall_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_stall_tests PRIVATE sp_runtime sp_transport sp_codecs sp_descriptor sp_json Threads::Threads)
  foreach(stall_suite transport tls_h2 connect runtime)
    add_test(NAME stall_${stall_suite} COMMAND ${sp_test_runner} $<TARGET_FILE:sp_stall_tests>
             ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/stall_server.mjs ${stall_suite})
    set_tests_properties(stall_${stall_suite} PROPERTIES TIMEOUT 300 SKIP_REGULAR_EXPRESSION "STALL_SKIPPED"
                         ENVIRONMENT "SP_OPENSSL=${SP_OPENSSL}")
  endforeach()

  if(SP_BUILD_GRPC)
    find_program(SP_PROTOC protoc)
    if(SP_PROTOC)
      set(SP_GRPC_TEST_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_grpc_tests")
      file(MAKE_DIRECTORY "${SP_GRPC_TEST_GEN_DIR}")
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/flatten_proto_descriptor.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/support/interop.proto"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/support/diff_test.proto"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/support/diff_legacy.proto")

      execute_process(
        COMMAND "${SP_PROTOC}" "-I${CMAKE_CURRENT_SOURCE_DIR}/tests/support"
                "--descriptor_set_out=${SP_GRPC_TEST_GEN_DIR}/interop.pb" --include_imports interop.proto
        RESULT_VARIABLE _sp_interop_pb_res)
      if(NOT _sp_interop_pb_res EQUAL 0)
        message(FATAL_ERROR "protoc failed on tests/support/interop.proto")
      endif()
      execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/flatten_proto_descriptor.py"
                --input "${SP_GRPC_TEST_GEN_DIR}/interop.pb"
                --output "${SP_GRPC_TEST_GEN_DIR}/interop_bundle.json"
                --allow-metadata x-trace,x-compress-reply,x-case,x-count,x-delay-ms,x-burst
                --print-sha256
        OUTPUT_VARIABLE SP_INTEROP_BUNDLE_SHA256
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _sp_interop_flat_res)
      if(NOT _sp_interop_flat_res EQUAL 0)
        message(FATAL_ERROR "flatten_proto_descriptor failed on interop.pb")
      endif()

      execute_process(
        COMMAND "${SP_PROTOC}" "-I${CMAKE_CURRENT_SOURCE_DIR}/tests/support"
                "--descriptor_set_out=${SP_GRPC_TEST_GEN_DIR}/diff.pb" --include_imports diff_test.proto
        RESULT_VARIABLE _sp_diff_pb_res)
      if(NOT _sp_diff_pb_res EQUAL 0)
        message(FATAL_ERROR "protoc failed on tests/support/diff_test.proto")
      endif()
      execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/flatten_proto_descriptor.py"
                --input "${SP_GRPC_TEST_GEN_DIR}/diff.pb"
                --output "${SP_GRPC_TEST_GEN_DIR}/diff_bundle.json"
        RESULT_VARIABLE _sp_diff_flat_res)
      if(NOT _sp_diff_flat_res EQUAL 0)
        message(FATAL_ERROR "flatten_proto_descriptor failed on diff.pb")
      endif()

      add_test(NAME grpc_flattener
               COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/grpc_flattener_test.py"
                       "${SP_PROTOC}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/flatten_proto_descriptor.py")
      set_tests_properties(grpc_flattener PROPERTIES TIMEOUT 120)

      add_executable(sp_grpc_client_tests tests/grpc_client_test.cpp)
      target_compile_options(sp_grpc_client_tests PRIVATE ${SP_WARNING_OPTIONS})
      target_link_libraries(sp_grpc_client_tests PRIVATE sp_grpc sp_transport sp_json Threads::Threads)
      add_test(NAME grpc_client
               COMMAND ${sp_test_runner} $<TARGET_FILE:sp_grpc_client_tests>
                       ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/grpc_peer.mjs
                       "${SP_GRPC_TEST_GEN_DIR}/interop_bundle.json" "${SP_INTEROP_BUNDLE_SHA256}")
      set_tests_properties(grpc_client PROPERTIES TIMEOUT 180 ENVIRONMENT "SP_OPENSSL=${SP_OPENSSL}")

      if(SP_BUILD_GRPC_NGHTTP2_VAL)
        add_executable(sp_grpc_bidi_tests tests/grpc_bidi_test.cpp)
        target_compile_options(sp_grpc_bidi_tests PRIVATE ${SP_WARNING_OPTIONS})
        target_link_libraries(sp_grpc_bidi_tests PRIVATE sp_grpc sp_transport sp_json Threads::Threads)
        add_test(NAME grpc_bidi
                 COMMAND ${sp_test_runner} $<TARGET_FILE:sp_grpc_bidi_tests>
                         ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/support/grpc_peer.mjs
                         "${SP_GRPC_TEST_GEN_DIR}/interop_bundle.json" "${SP_INTEROP_BUNDLE_SHA256}")
        set_tests_properties(grpc_bidi PROPERTIES TIMEOUT 180 ENVIRONMENT "SP_OPENSSL=${SP_OPENSSL}")
      endif()

      find_package(PkgConfig QUIET)
      if(PkgConfig_FOUND)
        pkg_check_modules(SP_PROTOBUF_PKG QUIET IMPORTED_TARGET protobuf)
        pkg_check_modules(SP_GRPCXX_PKG QUIET IMPORTED_TARGET grpc++ protobuf)
      endif()
      if(TARGET PkgConfig::SP_PROTOBUF_PKG)
        add_custom_command(
          OUTPUT "${SP_GRPC_TEST_GEN_DIR}/diff_test.pb.cc" "${SP_GRPC_TEST_GEN_DIR}/diff_test.pb.h"
                 "${SP_GRPC_TEST_GEN_DIR}/diff_legacy.pb.cc" "${SP_GRPC_TEST_GEN_DIR}/diff_legacy.pb.h"
          COMMAND "${SP_PROTOC}" "-I${CMAKE_CURRENT_SOURCE_DIR}/tests/support"
                  "--cpp_out=${SP_GRPC_TEST_GEN_DIR}" diff_test.proto diff_legacy.proto
          DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/support/diff_test.proto"
                  "${CMAKE_CURRENT_SOURCE_DIR}/tests/support/diff_legacy.proto"
          VERBATIM)
        add_library(sp_grpc_diff_proto_gen STATIC
          "${SP_GRPC_TEST_GEN_DIR}/diff_test.pb.cc"
          "${SP_GRPC_TEST_GEN_DIR}/diff_legacy.pb.cc")
        target_include_directories(sp_grpc_diff_proto_gen PUBLIC "${SP_GRPC_TEST_GEN_DIR}")
        target_link_libraries(sp_grpc_diff_proto_gen PUBLIC PkgConfig::SP_PROTOBUF_PKG)

        add_executable(sp_grpc_protobuf_differential_tests tests/grpc_protobuf_differential_test.cpp)
        target_compile_options(sp_grpc_protobuf_differential_tests PRIVATE ${SP_WARNING_OPTIONS})
        target_link_libraries(sp_grpc_protobuf_differential_tests PRIVATE sp_grpc sp_grpc_diff_proto_gen)
        add_test(NAME grpc_protobuf_differential
                 COMMAND ${sp_test_runner} $<TARGET_FILE:sp_grpc_protobuf_differential_tests>
                         "${SP_GRPC_TEST_GEN_DIR}/diff_bundle.json")
        set_tests_properties(grpc_protobuf_differential PROPERTIES TIMEOUT 120)
      endif()

      find_program(SP_GRPC_CPP_PLUGIN grpc_cpp_plugin)
      if(SP_GRPC_CPP_PLUGIN AND TARGET PkgConfig::SP_GRPCXX_PKG)
        add_custom_command(
          OUTPUT "${SP_GRPC_TEST_GEN_DIR}/interop.pb.cc" "${SP_GRPC_TEST_GEN_DIR}/interop.pb.h"
                 "${SP_GRPC_TEST_GEN_DIR}/interop.grpc.pb.cc" "${SP_GRPC_TEST_GEN_DIR}/interop.grpc.pb.h"
          COMMAND "${SP_PROTOC}" "-I${CMAKE_CURRENT_SOURCE_DIR}/tests/support"
                  "--cpp_out=${SP_GRPC_TEST_GEN_DIR}"
                  "--grpc_out=${SP_GRPC_TEST_GEN_DIR}"
                  "--plugin=protoc-gen-grpc=${SP_GRPC_CPP_PLUGIN}"
                  interop.proto
          DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/support/interop.proto"
          VERBATIM)
        add_library(sp_grpc_interop_proto_gen STATIC
          "${SP_GRPC_TEST_GEN_DIR}/interop.pb.cc"
          "${SP_GRPC_TEST_GEN_DIR}/interop.grpc.pb.cc")
        target_include_directories(sp_grpc_interop_proto_gen PUBLIC "${SP_GRPC_TEST_GEN_DIR}")
        target_link_libraries(sp_grpc_interop_proto_gen PUBLIC PkgConfig::SP_GRPCXX_PKG)

        add_executable(sp_grpc_cpp_interop_tests tests/grpc_cpp_interop_test.cpp)
        target_compile_options(sp_grpc_cpp_interop_tests PRIVATE ${SP_WARNING_OPTIONS})
        target_link_libraries(sp_grpc_cpp_interop_tests PRIVATE sp_grpc sp_transport sp_grpc_interop_proto_gen Threads::Threads)
        add_test(NAME grpc_cpp_interop
                 COMMAND ${sp_test_runner} $<TARGET_FILE:sp_grpc_cpp_interop_tests>
                         "${SP_GRPC_TEST_GEN_DIR}/interop_bundle.json" "${SP_INTEROP_BUNDLE_SHA256}")
        set_tests_properties(grpc_cpp_interop PROPERTIES TIMEOUT 180 ENVIRONMENT "SP_OPENSSL=${SP_OPENSSL}")
      endif()
    endif()
  endif()
endif()

# Tests of the runtime without libcurl, and without threads where the build has none.
if(SP_BUILD_TESTS OR SP_BUILD_RUNTIME_TESTS)
  enable_testing()
  add_executable(sp_host_runtime_tests tests/host_runtime_test.cpp)
  target_compile_options(sp_host_runtime_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_host_runtime_tests PRIVATE sp_runtime sp_codecs sp_core sp_descriptor sp_json)
  if(SP_BUILD_GRPC AND NOT EMSCRIPTEN)
    add_executable(sp_grpc_footprint_probe tests/grpc_footprint_probe.cpp)
    target_compile_options(sp_grpc_footprint_probe PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_grpc_footprint_probe PRIVATE sp_grpc)
    if(SP_THREADS)
      target_link_libraries(sp_grpc_footprint_probe PRIVATE Threads::Threads)
    endif()
    add_test(NAME grpc_footprint_probe COMMAND ${sp_test_runner} $<TARGET_FILE:sp_grpc_footprint_probe>)
    set_tests_properties(grpc_footprint_probe PROPERTIES TIMEOUT 60)
  endif()
  if(SP_BUILD_JS_HOST)
    # The JavaScript host against an HTTP server that tests/js_host_test.mjs starts in the Node process: the module
    # (tests/js_host_test.cpp) runs the scenarios, and the example (examples/js-host) is the seam wired up, built and
    # run there to keep it working. Both are Node modules (MODULARIZE).
    add_executable(sp_js_host_tests tests/js_host_test.cpp)
    set_target_properties(sp_js_host_tests PROPERTIES SUFFIX ".js")
    target_link_options(sp_js_host_tests PRIVATE -sEXPORT_NAME=createSpJsHostTests)
    add_executable(sp_js_host_example examples/js-host/chat.cpp)
    set_target_properties(sp_js_host_example PROPERTIES SUFFIX ".js")
    target_link_options(sp_js_host_example PRIVATE -sEXPORT_NAME=createSpJsHostExample)
    foreach(js_target sp_js_host_tests sp_js_host_example)
      target_compile_options(${js_target} PRIVATE ${SP_WARNING_OPTIONS})
      target_link_libraries(${js_target} PRIVATE sp_js_host sp_runtime sp_codecs sp_core sp_descriptor sp_json)
      target_link_options(${js_target} PRIVATE -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1048576 -sMODULARIZE=1
                          -sEXPORTED_RUNTIME_METHODS=ccall,HEAPU8 -sENVIRONMENT=web,worker,node)
    endforeach()
    find_program(SP_NODE node)
    if(SP_NODE)
      add_test(NAME js_host COMMAND ${SP_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/js_host_test.mjs $<TARGET_FILE:sp_js_host_tests> $<TARGET_FILE:sp_js_host_example>)
      set_tests_properties(js_host PROPERTIES TIMEOUT 180)
    endif()
  endif()
  if(SP_SODIUM)
    add_executable(sp_native_archive_custody_tests tests/native_archive_custody_test.cpp
                   src/core/native_archive.cpp src/core/native_archive_custody.cpp)
    target_compile_definitions(sp_native_archive_custody_tests PRIVATE SP_CUSTODY_TEST_SEAMS)
    target_compile_options(sp_native_archive_custody_tests PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_native_archive_custody_tests PRIVATE sp_core sp_codecs sodium::sodium)
    if(SP_THREADS)
      target_link_libraries(sp_native_archive_custody_tests PRIVATE Threads::Threads)
    endif()
    if(EMSCRIPTEN)
      set_target_properties(sp_native_archive_custody_tests PROPERTIES SUFFIX ".js")
      target_link_options(sp_native_archive_custody_tests PRIVATE -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1048576 -sEXIT_RUNTIME=1)
      find_program(SP_NODE node REQUIRED)
      add_test(NAME native_archive_custody COMMAND ${SP_NODE} $<TARGET_FILE:sp_native_archive_custody_tests>)
    else()
      add_test(NAME native_archive_custody COMMAND ${sp_test_runner} $<TARGET_FILE:sp_native_archive_custody_tests>)
    endif()
    if(TEST native_archive_custody)
      set_tests_properties(native_archive_custody PROPERTIES TIMEOUT 120)
    endif()
  endif()
  if(NOT BUILD_SHARED_LIBS)
    add_executable(sp_native_archive_custody_unavailable_tests tests/native_archive_custody_unavailable_test.cpp)
    if(SP_SODIUM)
      target_sources(sp_native_archive_custody_unavailable_tests PRIVATE
                     src/core/native_archive.cpp src/core/native_archive_custody_unavailable.cpp)
    endif()
    target_compile_options(sp_native_archive_custody_unavailable_tests PRIVATE ${SP_WARNING_OPTIONS})
    target_link_libraries(sp_native_archive_custody_unavailable_tests PRIVATE sp_core sp_codecs)
    if(SP_THREADS)
      target_link_libraries(sp_native_archive_custody_unavailable_tests PRIVATE Threads::Threads)
    endif()
    if(EMSCRIPTEN)
      set_target_properties(sp_native_archive_custody_unavailable_tests PROPERTIES SUFFIX ".js")
      target_link_options(sp_native_archive_custody_unavailable_tests PRIVATE -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1048576 -sEXIT_RUNTIME=1)
      find_program(SP_NODE node REQUIRED)
      add_test(NAME native_archive_custody_unavailable COMMAND ${SP_NODE} $<TARGET_FILE:sp_native_archive_custody_unavailable_tests>)
    else()
      add_test(NAME native_archive_custody_unavailable COMMAND ${sp_test_runner} $<TARGET_FILE:sp_native_archive_custody_unavailable_tests>)
    endif()
    if(TEST native_archive_custody_unavailable)
      set_tests_properties(native_archive_custody_unavailable PROPERTIES TIMEOUT 120)
    endif()
  endif()
  if(EMSCRIPTEN)
    # Emscripten writes sp_host_runtime_tests.js beside the .wasm; Node runs the .js.
    set_target_properties(sp_host_runtime_tests PROPERTIES SUFFIX ".js")
    target_link_options(sp_host_runtime_tests PRIVATE -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1048576 -sEXIT_RUNTIME=1)
    find_program(SP_NODE node)
    if(SP_NODE)
      add_test(NAME host_runtime COMMAND ${SP_NODE} $<TARGET_FILE:sp_host_runtime_tests>)
    endif()
  else()
    add_test(NAME host_runtime COMMAND ${sp_test_runner} $<TARGET_FILE:sp_host_runtime_tests>)
  endif()
  if(TEST host_runtime)
    set_tests_properties(host_runtime PROPERTIES TIMEOUT 120)
  endif()
endif()

if(SP_BUILD_RUNTIME_TESTS AND NOT SP_WASM AND SP_THREADS)
  add_executable(sp_native_archive_portability_tests tests/native_archive_portability_test.cpp)
  target_compile_options(sp_native_archive_portability_tests PRIVATE ${SP_WARNING_OPTIONS})
  target_link_libraries(sp_native_archive_portability_tests PRIVATE sp_codecs Threads::Threads)
  if(WIN32)
    target_link_libraries(sp_native_archive_portability_tests PRIVATE advapi32)
  endif()
  add_test(NAME native_archive_portability COMMAND ${sp_test_runner} $<TARGET_FILE:sp_native_archive_portability_tests>)
  set_tests_properties(native_archive_portability PROPERTIES TIMEOUT 120)
endif()


if(SP_BUILD_BENCHMARKS)
  if(NOT SP_TRANSPORT)
    message(FATAL_ERROR "SP_BUILD_BENCHMARKS needs the libcurl transport (SP_BUILD_TRANSPORT=ON)")
  endif()
  add_subdirectory(benchmarks)
endif()
if(SP_BUILD_SDK_COMPARISON)
  if(NOT SP_TRANSPORT)
    message(FATAL_ERROR "SP_BUILD_SDK_COMPARISON needs the libcurl transport (SP_BUILD_TRANSPORT=ON)")
  endif()
  add_subdirectory(benchmarks/sdk_comparison/clients/sp)
endif()
