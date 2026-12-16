# Dependencies of the core. Each one is pinned by release URL and SHA-256.
# Other dependencies (noise-c, mlkem-native, miniz) come with the tasks that use them.
include(FetchContent)

# Header-only libraries: populate only, never add_subdirectory their own build.
set(FETCHCONTENT_QUIET ON)

FetchContent_Declare(arduinojson
  URL https://github.com/bblanchon/ArduinoJson/archive/refs/tags/v7.4.3.tar.gz
  URL_HASH SHA256=a2a8a277fc3cd0404499199bf1468682ea3688f354be0eaf6af8648366911257
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR uplink_no_cmake
)

FetchContent_Declare(doctest
  URL https://github.com/doctest/doctest/archive/refs/tags/v2.5.3.tar.gz
  URL_HASH SHA256=174ebc4e769928959614789c5b4e9c3d0a0f81a62bb608756b127bfebfb21331
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR uplink_no_cmake
)

FetchContent_MakeAvailable(arduinojson doctest)

add_library(uplink_arduinojson INTERFACE)
target_include_directories(uplink_arduinojson SYSTEM INTERFACE ${arduinojson_SOURCE_DIR}/src)
# Messages carry numbers up to 2^64 - 1 (sizes, byte counts).
target_compile_definitions(uplink_arduinojson INTERFACE ARDUINOJSON_USE_LONG_LONG=1)

add_library(uplink_doctest INTERFACE)
target_include_directories(uplink_doctest SYSTEM INTERFACE ${doctest_SOURCE_DIR})
