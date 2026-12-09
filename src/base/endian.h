#ifndef C64_ENDIAN_H
#define C64_ENDIAN_H

#include <stdint.h>

/* Byte accesses also permit unaligned guest memory on strict-alignment hosts. */
static inline uint16_t c64_load_le16(const uint8_t *p) {
    return (uint16_t)((uint32_t)p[0] | (uint32_t)p[1] << 8);
}

static inline uint32_t c64_load_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint64_t c64_load_le64(const uint8_t *p) {
    return c64_load_le32(p) | (uint64_t)c64_load_le32(p + 4) << 32;
}

static inline void c64_store_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void c64_store_le32(uint8_t *p, uint32_t v) {
    c64_store_le16(p, (uint16_t)v);
    c64_store_le16(p + 2, (uint16_t)(v >> 16));
}

static inline void c64_store_le64(uint8_t *p, uint64_t v) {
    c64_store_le32(p, (uint32_t)v);
    c64_store_le32(p + 4, (uint32_t)(v >> 32));
}

#endif
