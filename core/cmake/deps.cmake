# Dependencies of the core. Each one is pinned by release URL and SHA-256.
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

# libsodium: ESPHome's port (MIT/ISC), the release archive with its patches
# applied, at the version noise-c v0.1.31 pins in idf_component.yml. The
# archive has no CMakeLists.txt, so the target below lists the sources of the
# port's own CMakeLists.txt at that tag, without its four x86 salsa20 files
# (empty in this configuration; nothing here uses salsa20).
FetchContent_Declare(esphome_libsodium
  URL https://github.com/esphome-libs/libsodium/releases/download/1.10021.12/libsodium-1.10021.12.tar.gz
  URL_HASH SHA256=cd60d2b1c2e4333ffa7501e109354a6fa26926036a90b20add1c61efe109b6ee
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR uplink_no_cmake
)

# noise-c (MIT): ESPHome's fork. Its host build links the `sodium` target.
FetchContent_Declare(noise_c
  URL https://github.com/esphome/noise-c/archive/refs/tags/v0.1.31.tar.gz
  URL_HASH SHA256=c8e083e3f081fb39cd4451388f2bc128bddf4cfde633009b511d309d95217d5e
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR uplink_no_cmake
)

# mlkem-native (Apache-2.0 OR ISC OR MIT): ML-KEM-1024 as one compilation unit.
FetchContent_Declare(mlkem_native
  URL https://github.com/pq-code-package/mlkem-native/archive/refs/tags/v2.1.0.tar.gz
  URL_HASH SHA256=ae8d178cc14c15721644898cbe36234a434568306e8d5e3000e36b538f41d598
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR uplink_no_cmake
)

# miniz (MIT): tinfl gives the raw inflate of the chunk check. tdefl is built
# for the tests only, to make the packed chunks.
FetchContent_Declare(miniz
  URL https://github.com/richgel999/miniz/archive/refs/tags/3.1.2.tar.gz
  URL_HASH SHA256=98468f8924934b723276680f85238b6c78bf1f8b49b4459cc9b7214a20e2e9fb
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR uplink_no_cmake
)

FetchContent_MakeAvailable(esphome_libsodium noise_c mlkem_native miniz)

set(_sodium ${esphome_libsodium_SOURCE_DIR}/libsodium/src/libsodium)
add_library(sodium STATIC
  ${_sodium}/crypto_aead/chacha20poly1305/aead_chacha20poly1305.c
  ${_sodium}/crypto_core/ed25519/ref10/ed25519_ref10.c
  ${_sodium}/crypto_core/salsa/ref/core_salsa_ref.c
  ${_sodium}/crypto_hash/crypto_hash.c
  ${_sodium}/crypto_hash/sha256/cp/hash_sha256_cp.c
  ${_sodium}/crypto_hash/sha256/hash_sha256.c
  ${_sodium}/crypto_hash/sha512/cp/hash_sha512_cp.c
  ${_sodium}/crypto_onetimeauth/crypto_onetimeauth.c
  ${_sodium}/crypto_onetimeauth/poly1305/donna/poly1305_donna.c
  ${_sodium}/crypto_onetimeauth/poly1305/onetimeauth_poly1305.c
  ${_sodium}/crypto_scalarmult/crypto_scalarmult.c
  ${_sodium}/crypto_scalarmult/curve25519/ref10/x25519_ref10.c
  ${_sodium}/crypto_scalarmult/curve25519/scalarmult_curve25519.c
  ${_sodium}/crypto_sign/ed25519/ref10/open.c
  ${_sodium}/crypto_stream/chacha20/ref/chacha20_ref.c
  ${_sodium}/crypto_stream/chacha20/stream_chacha20.c
  ${_sodium}/crypto_stream/crypto_stream.c
  ${_sodium}/crypto_stream/salsa20/ref/salsa20_ref.c
  ${_sodium}/crypto_stream/salsa20/stream_salsa20.c
  ${_sodium}/crypto_verify/verify.c
  ${_sodium}/randombytes/internal/randombytes_internal_random.c
  ${_sodium}/randombytes/randombytes.c
  ${_sodium}/randombytes/sysrandom/randombytes_sysrandom.c
  ${_sodium}/sodium/codecs.c
  ${_sodium}/sodium/core.c
  ${_sodium}/sodium/runtime.c
  ${_sodium}/sodium/utils.c
  ${esphome_libsodium_SOURCE_DIR}/port/version.c
  ${esphome_libsodium_SOURCE_DIR}/port/ed25519_ref10_hinit.c
  ${esphome_libsodium_SOURCE_DIR}/port/x25519_m15.c
)
target_include_directories(sodium SYSTEM
  PUBLIC ${_sodium}/include ${esphome_libsodium_SOURCE_DIR}/port_include
  PRIVATE ${_sodium} ${_sodium}/include/sodium)
target_compile_definitions(sodium PRIVATE CONFIGURED=1)
target_compile_options(sodium PRIVATE -w)

# noise-c sees the `sodium` target above and links it.
add_subdirectory(${noise_c_SOURCE_DIR} ${noise_c_BINARY_DIR} EXCLUDE_FROM_ALL)
target_compile_definitions(noise_c PRIVATE
  # The one protocol the box speaks, as ESPHome builds it.
  NOISE_USE_PROTOCOL_NAME_TABLE=0 NOISE_USE_FALLBACK=0 NOISE_USE_HFS=0
  # On the box ESPHome's noise component gives noise_rand_bytes(). Here
  # libsodium's generator does.
  NOISE_USE_CUSTOM_RAND=0
  # The same ChaCha20-Poly1305 code as on the box, or the build fails.
  NOISE_REQUIRE_SODIUM_FAST_PATH)
target_compile_options(noise_c PRIVATE -w)
get_target_property(_noise_inc noise_c INTERFACE_INCLUDE_DIRECTORIES)
set_target_properties(noise_c PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_noise_inc}")

add_library(uplink_mlkem STATIC ${mlkem_native_SOURCE_DIR}/mlkem/mlkem_native.c)
target_include_directories(uplink_mlkem SYSTEM PUBLIC ${mlkem_native_SOURCE_DIR}/mlkem)
# The config file sits with the core sources.
target_include_directories(uplink_mlkem PUBLIC ${UPLINK_COMPONENT_DIR})
target_compile_definitions(uplink_mlkem PUBLIC MLK_CONFIG_FILE="uplink_mlkem_config.h")
target_compile_options(uplink_mlkem PRIVATE -w)

# miniz: its CMake build writes miniz_export.h; here it is an empty macro.
file(WRITE ${CMAKE_BINARY_DIR}/miniz_gen/miniz_export.h "#ifndef MINIZ_EXPORT\n#define MINIZ_EXPORT\n#endif\n")
set(_miniz_defs MINIZ_NO_STDIO MINIZ_NO_TIME MINIZ_NO_ARCHIVE_APIS MINIZ_NO_ZLIB_APIS)

# Core: raw inflate only, no malloc.
add_library(uplink_miniz STATIC ${miniz_SOURCE_DIR}/miniz_tinfl.c)
target_include_directories(uplink_miniz SYSTEM PUBLIC ${miniz_SOURCE_DIR} ${CMAKE_BINARY_DIR}/miniz_gen)
target_compile_definitions(uplink_miniz PUBLIC ${_miniz_defs}
  PRIVATE MINIZ_NO_DEFLATE_APIS MINIZ_NO_MALLOC)
target_compile_options(uplink_miniz PRIVATE -w)

# Tests: raw deflate to make test chunks.
add_library(uplink_miniz_deflate STATIC ${miniz_SOURCE_DIR}/miniz_tdef.c ${miniz_SOURCE_DIR}/miniz.c)
target_include_directories(uplink_miniz_deflate SYSTEM PUBLIC ${miniz_SOURCE_DIR} ${CMAKE_BINARY_DIR}/miniz_gen)
target_compile_definitions(uplink_miniz_deflate PUBLIC ${_miniz_defs}
  PRIVATE MINIZ_NO_INFLATE_APIS)
target_compile_options(uplink_miniz_deflate PRIVATE -w)
