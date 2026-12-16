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
  set(UPLINK_SAN_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_compile_options(uplink_core PUBLIC ${UPLINK_SAN_FLAGS})
  target_link_options(uplink_core PUBLIC ${UPLINK_SAN_FLAGS})
endif()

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
  tests/test_driver_test.cpp)
target_link_libraries(uplink_core_tests PRIVATE uplink_core uplink_doctest uplink_miniz_deflate)
target_compile_options(uplink_core_tests PRIVATE -Wall -Wextra -Werror)
target_compile_definitions(uplink_core_tests PRIVATE
  UPLINK_REPO_ROOT="${UPLINK_REPO_ROOT}"
  UPLINK_COMPONENT_DIR="${UPLINK_COMPONENT_DIR}")
add_test(NAME uplink_core_tests COMMAND uplink_core_tests)
