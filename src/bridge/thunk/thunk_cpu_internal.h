#ifndef C64_THUNK_CPU_INTERNAL_H
#define C64_THUNK_CPU_INTERNAL_H
#include "bridge/thunk/host_thunk.h"

uint64_t c64_thunk_deflate_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_init2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_end(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_reset(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_bound(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_set_dict(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_params(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_prime(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_pending(c64_native_frame *f, void *host_sym);

uint64_t c64_thunk_inflate_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_init2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_end(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_reset(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_reset2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_set_dict(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_sync(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_sync_point(c64_native_frame *f, void *host_sym);

void c64_zlib_stream_cleanup(c64_vm *vm);

uint64_t c64_thunk_openssl_hash(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_md5_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_md5_update(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_md5_final(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha1_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha1_update(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha1_final(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha1_transform(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha224_final(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha256_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha256_update(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha256_final(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha256_transform(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha384_final(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha512_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha512_update(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha512_final(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha512_transform(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_aes_set_key(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_aes_block(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_aes_ecb(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_aes_cbc(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_aes_cfb128(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_aes_ofb128(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_rand_bytes(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_evp_q_digest(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_pbkdf2_hmac_sha1(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_evp_encode_block(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_evp_decode_block(c64_native_frame *f, void *host_sym);
#endif
