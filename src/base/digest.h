#ifndef C64_DIGEST_H
#define C64_DIGEST_H

#include "craft64/types.h"

typedef struct {
    uint32_t state[8];
    uint64_t byte_count;
    uint8_t block[64];
} c64_sha256;

void c64_sha256_init(c64_sha256 *hash);
[[nodiscard]] c64_status c64_sha256_update(c64_sha256 *hash, c64_byte_span data);
void c64_sha256_final(const c64_sha256 *hash, c64_digest *out);
[[nodiscard]] c64_status c64_sha256_bytes(c64_byte_span data, c64_digest *out);

/* Framing: "craft64\0", LE32 domain length, domain, LE32 version, LE64
   payload length, payload. The domain string excludes its terminator. */
[[nodiscard]] c64_status c64_identity(const char *domain, uint32_t version,
                                       c64_byte_span payload, c64_digest *out);
void c64_digest_hex(const c64_digest *digest, char out[static 65]);

#endif
