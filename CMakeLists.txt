cmake_minimum_required(VERSION 3.20)
project(cadicont VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")

set(CADICONT_VERSION "dev" CACHE STRING "Version reported by -version and /health")
option(CADICONT_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(CADICONT_TESTS "Build the unit tests" ON)

if(CADICONT_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# Use the CPU's CRC-32C instructions where the target always has them.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$" AND NOT APPLE)
  add_compile_options(-march=armv8-a+crc)
endif()

find_package(Threads REQUIRED)
find_package(Boost 1.86 CONFIG REQUIRED COMPONENTS json)

# Storage engine.
add_library(lsm STATIC
  lsm/batch.cpp
  lsm/bloom.cpp
  lsm/compaction.cpp
  lsm/counters.cpp
  lsm/crc32c.cpp
  lsm/db.cpp
  lsm/file.cpp
  lsm/iterator.cpp
  lsm/manifest.cpp
  lsm/memtable.cpp
  lsm/purge.cpp
  lsm/read.cpp
  lsm/sstable.cpp
  lsm/status.cpp
  lsm/wal.cpp
  lsm/write.cpp
)
target_include_directories(lsm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lsm PUBLIC Threads::Threads PRIVATE Boost::json)

# Crash simulator: models which bytes survive a power cut. Used by the tests and the
# WebAssembly demo.
add_library(cadisim STATIC sim/sim_disk.cpp)
target_include_directories(cadisim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(cadisim PUBLIC lsm)

# HTTP server.
add_library(cadiserver STATIC
  server/handler.cpp
  server/http_server.cpp
  server/json.cpp
  server/util.cpp
)
target_include_directories(cadiserver PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(cadiserver PUBLIC lsm Boost::json Boost::headers)

# Command-line tools.
add_library(cadicont_app STATIC
  tools/cadicont/app.cpp
  tools/common/flags.cpp
  tools/common/http_client.cpp
)
target_include_directories(cadicont_app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(cadicont_app PRIVATE CADICONT_VERSION="${CADICONT_VERSION}")
target_link_libraries(cadicont_app PUBLIC cadiserver)

add_executable(cadicont tools/cadicont/main.cpp)
target_link_libraries(cadicont PRIVATE cadicont_app)

add_library(cadibench_lib STATIC
  tools/cadibench/bloom.cpp
  tools/cadibench/cli.cpp
  tools/cadibench/common.cpp
  tools/cadibench/engine.cpp
  tools/cadibench/http.cpp
  tools/cadibench/purge.cpp
  tools/cadibench/report.cpp
)
target_include_directories(cadibench_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(cadibench_lib PUBLIC cadicont_app)

add_executable(cadibench tools/cadibench/main.cpp)
target_link_libraries(cadibench PRIVATE cadibench_lib)

if(CADICONT_TESTS)
  find_package(Boost 1.86 CONFIG REQUIRED COMPONENTS unit_test_framework)
  enable_testing()

  add_executable(lsm_test
    tests/lsm_main_test.cpp
    tests/lsm_bloom_test.cpp
    tests/lsm_compaction_test.cpp
    tests/lsm_db_test.cpp
    tests/lsm_iterator_test.cpp
    tests/lsm_manifest_test.cpp
    tests/lsm_memtable_test.cpp
    tests/lsm_purge_test.cpp
    tests/lsm_scan_test.cpp
    tests/lsm_sstable_test.cpp
    tests/lsm_wal_test.cpp
  )
  target_link_libraries(lsm_test PRIVATE lsm Boost::unit_test_framework)
  add_test(NAME lsm_test COMMAND lsm_test)

  add_executable(sim_test
    tests/sim_main_test.cpp
    tests/sim_disk_test.cpp
    tests/sim_crash_test.cpp
  )
  target_link_libraries(sim_test PRIVATE cadisim Boost::unit_test_framework)
  add_test(NAME sim_test COMMAND sim_test)

  add_executable(server_test
    tests/server_main_test.cpp
    tests/server_body_test.cpp
    tests/server_http_test.cpp
    tests/server_json_test.cpp
    tests/server_kv_test.cpp
  )
  target_link_libraries(server_test PRIVATE cadiserver Boost::unit_test_framework)
  add_test(NAME server_test COMMAND server_test)

  add_executable(tools_test
    tests/tools_main_test.cpp
    tests/cadicont_test.cpp
    tests/cadibench_test.cpp
  )
  target_include_directories(tools_test PRIVATE tests)
  target_link_libraries(tools_test PRIVATE cadibench_lib Boost::unit_test_framework)
  add_test(NAME tools_test COMMAND tools_test)
endif()
