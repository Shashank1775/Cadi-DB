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
find_package(Boost 1.83 CONFIG REQUIRED COMPONENTS json)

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
  lsm/read.cpp
  lsm/sstable.cpp
  lsm/status.cpp
  lsm/wal.cpp
  lsm/write.cpp
)
target_include_directories(lsm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lsm PUBLIC Threads::Threads PRIVATE Boost::json)

# HTTP server.
add_library(cadiserver STATIC
  server/handler.cpp
  server/http_server.cpp
  server/json.cpp
  server/util.cpp
)
target_include_directories(cadiserver PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(cadiserver PUBLIC lsm Boost::json Boost::headers)

if(CADICONT_TESTS)
  find_package(Boost 1.83 CONFIG REQUIRED COMPONENTS unit_test_framework)
  enable_testing()

  add_executable(lsm_test
    tests/lsm_main_test.cpp
    tests/lsm_bloom_test.cpp
    tests/lsm_compaction_test.cpp
    tests/lsm_db_test.cpp
    tests/lsm_iterator_test.cpp
    tests/lsm_manifest_test.cpp
    tests/lsm_memtable_test.cpp
    tests/lsm_scan_test.cpp
    tests/lsm_sstable_test.cpp
    tests/lsm_wal_test.cpp
  )
  target_link_libraries(lsm_test PRIVATE lsm Boost::unit_test_framework)
  add_test(NAME lsm_test COMMAND lsm_test)

  add_executable(server_test
    tests/server_main_test.cpp
    tests/server_body_test.cpp
    tests/server_http_test.cpp
    tests/server_json_test.cpp
    tests/server_kv_test.cpp
  )
  target_link_libraries(server_test PRIVATE cadiserver Boost::unit_test_framework)
  add_test(NAME server_test COMMAND server_test)
endif()
