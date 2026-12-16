#ifndef C64_CPU_STREAM_H
#define C64_CPU_STREAM_H
#include "bridge/thunk/host_thunk.h"

enum c64_stream_mode { C64_STREAM_CHUNKED, C64_STREAM_WHOLE };

/* addr/left cover the remaining guest range. data/size cover the part
	available to the next host call, possibly a single bounce buffer. */
typedef struct {
	uint64_t addr;
	size_t left;
	uint8_t *data;
	size_t size;
	uint8_t *bounce;
} c64_stream_span;

typedef struct {
	c64_stream_span in, out;
	bool more;
} c64_stream_io;

bool c64_stream_writable(c64_native_frame *f, uint64_t addr, size_t size);
bool c64_stream_store(c64_native_frame *f, uint64_t addr, const void *data, size_t size);
bool c64_stream_open(c64_native_frame *f, c64_stream_io *io, uint64_t src, size_t len,
					uint64_t dst, size_t cap, enum c64_stream_mode mode);
bool c64_stream_advance(c64_native_frame *f, c64_stream_io *io, size_t used, size_t produced);
void c64_stream_close(c64_stream_io *io);
#endif
