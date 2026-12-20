#ifndef C64_THUNK_CPU_INTERNAL_H
#define C64_THUNK_CPU_INTERNAL_H
#include "bridge/thunk/host_thunk.h"

extern const c64_host_lib_desc c64_blas_libs[8];
extern const c64_host_lib_desc c64_fftw_libs[2];
/* Borrow the cached library used for the registered entry points. */
void *c64_host_thunk_cpu_handle(const char *soname);
bool c64_openblas_lp64(void *handle);
void c64_fftw_plan_cleanup(c64_vm *vm);

uint64_t c64_thunk_deflate_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_init2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_end(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_reset(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_reset_keep(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_bound(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_set_dict(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_get_dict(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_copy(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_tune(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_params(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_prime(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_deflate_pending(c64_native_frame *f, void *host_sym);

uint64_t c64_thunk_inflate_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_init2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_end(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_reset(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_reset_keep(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_reset2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_set_dict(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_get_dict(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_copy(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_prime(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_mark(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_validate(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_codes_used(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_sync(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_inflate_sync_point(c64_native_frame *f, void *host_sym);

void c64_zlib_stream_cleanup(c64_vm *vm);

void *c64_thunk_host_symbol(const char *soname, const char *name);

uint64_t c64_thunk_zstd_create_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_free_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_create_d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_free_d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_init_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_init_d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_pledge(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_reset_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_reset_d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_set_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_get_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_set_d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_get_d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_dict_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_dict_d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_compress(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_compress2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_decompress(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_stream_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_stream2(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_drain(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_stream_d(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_sizeof_c(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_zstd_sizeof_d(c64_native_frame *f, void *host_sym);
void c64_zstd_stream_cleanup(c64_vm *vm);

uint64_t c64_thunk_lzma_easy_encoder(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_alone_encoder(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_decoder(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_alone_decoder(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_code(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_end(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_progress(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_mem_query(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_memlimit_set(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_lzma_get_check(c64_native_frame *f, void *host_sym);
void c64_lzma_stream_cleanup(c64_vm *vm);

uint64_t c64_thunk_bz2_compress_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_bz2_compress(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_bz2_compress_end(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_bz2_decompress_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_bz2_decompress(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_bz2_decompress_end(c64_native_frame *f, void *host_sym);
void c64_bz2_stream_cleanup(c64_vm *vm);

uint64_t c64_thunk_md5(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha1(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha224(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha256(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha384(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_sha512(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_md5_init(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_md5_update(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_md5_final(c64_native_frame *f, void *host_sym);
uint64_t c64_thunk_md5_transform(c64_native_frame *f, void *host_sym);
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
