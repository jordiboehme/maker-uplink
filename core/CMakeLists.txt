cmake_minimum_required(VERSION 3.24)
project(maker_uplink_core LANGUAGES C CXX)

option(UPLINK_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_EXTENSIONS ON) # gnu++20, as ESPHome
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(UPLINK_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(UPLINK_COMPONENT_DIR "${UPLINK_REPO_ROOT}/components/maker_uplink")

include(cmake/deps.cmake)

file(GLOB UPLINK_CORE_SOURCES CONFIGURE_DEPENDS "${UPLINK_COMPONENT_DIR}/uplink_*.cpp")

add_library(uplink_core STATIC ${UPLINK_CORE_SOURCES})
target_include_directories(uplink_core PUBLIC "${UPLINK_COMPONENT_DIR}")
target_link_libraries(uplink_core PUBLIC uplink_arduinojson noise_c sodium uplink_mlkem uplink_miniz)
target_compile_options(uplink_core PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Werror)

if(UPLINK_SANITIZE)
  # No vptr check: the core is built without RTTI, so the check would need
  # typeinfo that does not exist (GCC fails to link the tests).
  set(UPLINK_SAN_FLAGS -fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize-recover=all
    -fno-omit-frame-pointer)
  target_compile_options(uplink_core PUBLIC ${UPLINK_SAN_FLAGS})
  target_link_options(uplink_core PUBLIC ${UPLINK_SAN_FLAGS})
endif()

# The host box: the core behind a TCP server, for tests on a computer.
add_executable(uplink-box host/uplink_box.cpp)
target_link_libraries(uplink-box PRIVATE uplink_core)
target_compile_options(uplink-box PRIVATE -Wall -Wextra -Werror)

enable_testing()

add_executable(uplink_core_tests
  tests/main.cpp
  tests/vectors.cpp
  tests/wire_test.cpp
  tests/messages_test.cpp
  tests/design_rules.cpp
  tests/noise_initiator.cpp
  tests/noise_test.cpp
  tests/kem_test.cpp
  tests/chunk_test.cpp
  tests/test_driver_test.cpp
  tests/harness.cpp
  tests/session_test.cpp
  tests/hold_test.cpp
  tests/hostile_test.cpp
  tests/pairing_test.cpp
  tests/runs.cpp
  tests/run_test.cpp
  tests/persist_test.cpp)
target_link_libraries(uplink_core_tests PRIVATE uplink_core uplink_doctest uplink_miniz_deflate)
target_compile_options(uplink_core_tests PRIVATE -Wall -Wextra -Werror)
target_compile_definitions(uplink_core_tests PRIVATE
  UPLINK_REPO_ROOT="${UPLINK_REPO_ROOT}"
  UPLINK_COMPONENT_DIR="${UPLINK_COMPONENT_DIR}")
# The suites below have their own entries, so `ctest -R` can pick them.
set(UPLINK_SUITES session hold hostile pairing run persist)
list(JOIN UPLINK_SUITES "," UPLINK_SUITES_CSV)
add_test(NAME uplink_core_tests COMMAND uplink_core_tests --test-suite-exclude=${UPLINK_SUITES_CSV})
foreach(suite ${UPLINK_SUITES})
  add_test(NAME ${suite} COMMAND uplink_core_tests --test-suite=${suite})
endforeach()
