// mlkem-native configuration for the box: ML-KEM-1024 as one compilation
// unit (mlkem_native.c). Selected with MLK_CONFIG_FILE="uplink_mlkem_config.h"
// for the library and for every file that includes mlkem_native.h.
#ifndef MLK_CONFIG_H
#define MLK_CONFIG_H

#define MLK_CONFIG_PARAMETER_SET 1024
#define MLK_CONFIG_NAMESPACE_PREFIX uplink_mlkem
#define MLK_CONFIG_INTERNAL_API_QUALIFIER static

// The box only calls the derandomized functions (enc_derand with 32 bytes
// from the injected Random), so the randomized ones must never run. If one
// does, stop rather than make a key from bad randomness.
#define MLK_CONFIG_CUSTOM_RANDOMBYTES
#if !defined(__ASSEMBLER__) && !defined(__cplusplus)
#include <stdint.h>
#include <stdlib.h>
#include "src/sys.h"
static MLK_INLINE int mlk_randombytes(uint8_t *ptr, size_t len) {
  (void) ptr;
  (void) len;
  abort();
}
#endif

#endif  // MLK_CONFIG_H
