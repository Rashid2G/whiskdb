cmake_minimum_required(VERSION 3.25)
project(whiskdb VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(WHISKDB_SANITIZE "Enable ASAN and UBSAN" OFF)
option(WHISKDB_NATIVE_ARCH "Enable -march=native in Release builds" ON)
option(WHISKDB_ENABLE_SQL "Build isolated zero-dependency SQL frontend" ON)

# ---------------------------------------------------------------------------
# Dependencies: Asio (header-only), toml++ (header-only), Wasmtime C API
# (SQLite3 has been completely removed!)
# ---------------------------------------------------------------------------
if(EXISTS "${PROJECT_SOURCE_DIR}/vcpkg_installed/x64-linux")
  list(APPEND CMAKE_PREFIX_PATH "${PROJECT_SOURCE_DIR}/vcpkg_installed/x64-linux")
endif()

include(FetchContent)
find_package(Threads REQUIRED)

# standalone Asio (header-only)
find_package(asio CONFIG QUIET)
if(asio_FOUND)
  add_library(asio_headers INTERFACE)
  target_link_libraries(asio_headers INTERFACE asio::asio)
else()
  find_path(ASIO_INCLUDE_DIR asio.hpp)
  if(NOT ASIO_INCLUDE_DIR)
    FetchContent_Declare(asio
      GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
      GIT_TAG asio-1-30-2 GIT_SHALLOW TRUE SOURCE_SUBDIR _header_only_)
    FetchContent_MakeAvailable(asio)
    set(ASIO_INCLUDE_DIR ${asio_SOURCE_DIR}/asio/include)
  endif()
  add_library(asio_headers INTERFACE)
  target_include_directories(asio_headers SYSTEM INTERFACE ${ASIO_INCLUDE_DIR})
  target_compile_definitions(asio_headers INTERFACE ASIO_STANDALONE ASIO_NO_DEPRECATED)
  target_link_libraries(asio_headers INTERFACE Threads::Threads)
endif()

# toml++ (header-only)
find_package(tomlplusplus QUIET)
if(tomlplusplus_FOUND)
  add_library(toml_headers INTERFACE)
  target_link_libraries(toml_headers INTERFACE tomlplusplus::tomlplusplus)
else()
  FetchContent_Declare(tomlplusplus
    GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
    GIT_TAG v3.4.0 GIT_SHALLOW TRUE SOURCE_SUBDIR _header_only_)
  FetchContent_MakeAvailable(tomlplusplus)
  add_library(toml_headers INTERFACE)
  target_include_directories(toml_headers SYSTEM INTERFACE ${tomlplusplus_SOURCE_DIR}/include)
endif()

# Wasmtime C API
set(WASMTIME_SEARCH_PATHS
  ${WASMTIME_ROOT}
  $ENV{WASMTIME_ROOT}
  ${CMAKE_PREFIX_PATH}
  /usr/local
  /usr
  $ENV{HOME}/.local
  $ENV{HOME}/.whisk-tools
)

find_path(WASMTIME_INCLUDE_DIR wasmtime.h
  PATHS ${WASMTIME_SEARCH_PATHS}
  PATH_SUFFIXES include
)

find_library(WASMTIME_LIBRARY
  NAMES libwasmtime.so wasmtime libwasmtime libwasmtime.a
  PATHS ${WASMTIME_SEARCH_PATHS}
  PATH_SUFFIXES lib lib64
)

if(NOT WASMTIME_INCLUDE_DIR OR NOT WASMTIME_LIBRARY)
  FetchContent_Declare(wasmtime_c_api
    URL https://github.com/bytecodealliance/wasmtime/releases/download/v50.0.1/wasmtime-v50.0.1-x86_64-linux-c-api.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(wasmtime_c_api)
  set(WASMTIME_INCLUDE_DIR "${wasmtime_c_api_SOURCE_DIR}/include")
  if(EXISTS "${wasmtime_c_api_SOURCE_DIR}/lib/libwasmtime.so")
    set(WASMTIME_LIBRARY "${wasmtime_c_api_SOURCE_DIR}/lib/libwasmtime.so")
  else()
    set(WASMTIME_LIBRARY "${wasmtime_c_api_SOURCE_DIR}/lib/libwasmtime.a")
  endif()
endif()

add_library(wasmtime_lib INTERFACE)
target_include_directories(wasmtime_lib SYSTEM INTERFACE ${WASMTIME_INCLUDE_DIR})
target_link_libraries(wasmtime_lib INTERFACE ${WASMTIME_LIBRARY})
if(WASMTIME_LIBRARY MATCHES "\\.a$")
  target_link_libraries(wasmtime_lib INTERFACE Threads::Threads ${CMAKE_DL_LIBS} m)
endif()

# ---------------------------------------------------------------------------
# Core embeddable library: libwhiskdb (whiskdb_core)
# ---------------------------------------------------------------------------
file(GLOB_RECURSE WHISKDB_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.cpp)
if(NOT WHISKDB_ENABLE_SQL)
  list(FILTER WHISKDB_SOURCES EXCLUDE REGEX ".*/src/sql/.*\\.cpp$")
endif()
add_library(whiskdb_core STATIC ${WHISKDB_SOURCES})
if(NOT WHISKDB_ENABLE_SQL)
  target_compile_definitions(whiskdb_core PUBLIC WHISKDB_DISABLE_SQL)
endif()
target_include_directories(whiskdb_core PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(whiskdb_core PUBLIC asio_headers toml_headers wasmtime_lib)
target_compile_options(whiskdb_core PUBLIC -Wall -Wextra -Wpedantic)
if(CMAKE_BUILD_TYPE STREQUAL "Release" AND WHISKDB_NATIVE_ARCH)
  target_compile_options(whiskdb_core PUBLIC -O3 -march=native)
endif()
target_compile_definitions(whiskdb_core PRIVATE WHISKDB_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_compile_definitions(whiskdb_core PUBLIC WHISKDB_VERSION="${PROJECT_VERSION}")

if(WHISKDB_SANITIZE)
  target_compile_options(whiskdb_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
  target_link_options(whiskdb_core PUBLIC -fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------------------
# Executables (app/*.cpp -> server `whiskdb`, CLI `whisk`, benchmark `whisk_bench`)
# ---------------------------------------------------------------------------
find_program(WHISKDB_WASM_CLANGXX NAMES clang++ PATHS "$ENV{HOME}/.whisk-tools/bin" /usr/bin /usr/local/bin)

file(GLOB WHISKDB_APPS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/app/*.cpp)
foreach(app_src ${WHISKDB_APPS})
  get_filename_component(app_name ${app_src} NAME_WE)
  add_executable(${app_name} ${app_src})
  target_link_libraries(${app_name} PRIVATE whiskdb_core)
  target_compile_definitions(${app_name} PRIVATE WHISKDB_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
  if(WHISKDB_WASM_CLANGXX)
    target_compile_definitions(${app_name} PRIVATE WHISKDB_WASM_CLANGXX="${WHISKDB_WASM_CLANGXX}")
  endif()
endforeach()

# ---------------------------------------------------------------------------
# Tests (tests/test_*.cpp)
# ---------------------------------------------------------------------------
enable_testing()

function(add_whisk_test test_name test_src)
  if(NOT TARGET ${test_name})
    add_executable(${test_name} ${test_src})
    target_link_libraries(${test_name} PRIVATE whiskdb_core)
    target_include_directories(${test_name} PRIVATE ${CMAKE_SOURCE_DIR}/tests)
    target_compile_options(${test_name} PRIVATE -UNDEBUG)
    target_compile_definitions(${test_name} PRIVATE WHISKDB_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    if(WHISKDB_WASM_CLANGXX)
      target_compile_definitions(${test_name} PRIVATE WHISKDB_WASM_CLANGXX="${WHISKDB_WASM_CLANGXX}")
    endif()
    add_test(NAME ${test_name} COMMAND ${test_name} WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
    if(WHISKDB_SANITIZE)
      set_tests_properties(${test_name} PROPERTIES
        ENVIRONMENT "ASAN_OPTIONS=handle_segv=0:allow_user_segv_handler=1:detect_leaks=1"
      )
    endif()
  endif()
endfunction()

file(GLOB WHISKDB_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/test_*.cpp)
foreach(test_src ${WHISKDB_TESTS})
  get_filename_component(test_name ${test_src} NAME_WE)
  add_whisk_test(${test_name} ${test_src})
endforeach()

if(TARGET whiskdb AND TARGET whisk)
  install(TARGETS whiskdb whisk RUNTIME DESTINATION bin)
endif()
install(FILES include/sdk/whisk_guest.hpp DESTINATION include/whiskdb)

add_custom_target(run-tests
  COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  COMMENT "Running WhiskDB v2 test suites via CTest..."
)
