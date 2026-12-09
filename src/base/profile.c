#include "craft64/profile.h"
#include "base/digest.h"
#include "base/endian.h"

c64_guest_profile c64_profile_default(void) {
    return (c64_guest_profile){
        .schema = 1, .arch = C64_ARCH_AARCH64, .byte_order = C64_LITTLE_ENDIAN,
        .features = C64_FEATURE_BASE, .page_size = C64_PAGE_SIZE, .va_bits = 48
    };
}

c64_status c64_profile_validate(const c64_guest_profile *profile) {
    if (profile == nullptr) return C64_ERR_ARGUMENT;
    const uint32_t known = C64_FEATURE_BASE | C64_FEATURE_FP | C64_FEATURE_NEON;
    if (profile->schema != 1 || profile->arch != C64_ARCH_AARCH64 ||
        profile->byte_order != C64_LITTLE_ENDIAN || profile->page_size != C64_PAGE_SIZE ||
        (profile->features & ~known) != 0) return C64_ERR_UNSUPPORTED;
    if (profile->va_bits < 39 || profile->va_bits > 52 ||
        !c64_profile_supports(profile, C64_FEATURE_BASE)) return C64_ERR_ARGUMENT;
    return C64_OK;
}

bool c64_profile_supports(const c64_guest_profile *profile, uint32_t features) {
    return profile != nullptr && (profile->features & features) == features;
}

c64_status c64_profile_identity(const c64_guest_profile *profile, c64_digest *out) {
    const c64_status status = c64_profile_validate(profile);
    if (status != C64_OK) return status;
    uint8_t record[11];
    record[0] = (uint8_t)profile->arch;
    record[1] = (uint8_t)profile->byte_order;
    c64_store_le32(record + 2, profile->features);
    c64_store_le32(record + 6, profile->page_size);
    record[10] = profile->va_bits;
    return c64_identity("guest-profile", profile->schema, (c64_byte_span){ record, sizeof(record) }, out);
}
