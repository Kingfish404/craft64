#ifndef C64_PROFILE_H
#define C64_PROFILE_H

#include "craft64/types.h"

typedef enum {
    C64_FEATURE_BASE = 1,
    C64_FEATURE_FP = 2,
    C64_FEATURE_NEON = 4
} c64_guest_feature;

typedef enum { C64_ARCH_AARCH64 = 1 } c64_guest_arch;
typedef enum { C64_LITTLE_ENDIAN = 1 } c64_byte_order;

typedef struct {
    uint32_t schema;
    c64_guest_arch arch;
    c64_byte_order byte_order;
    uint32_t features;
    uint32_t page_size;
    uint8_t va_bits;
} c64_guest_profile;

[[nodiscard]] c64_guest_profile c64_profile_default(void);
[[nodiscard]] c64_status c64_profile_validate(const c64_guest_profile *profile);
[[nodiscard]] bool c64_profile_supports(const c64_guest_profile *profile, uint32_t features);
[[nodiscard]] c64_status c64_profile_identity(const c64_guest_profile *profile, c64_digest *out);

#endif
