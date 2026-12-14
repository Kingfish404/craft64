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
#endif
