#include "bridge/thunk/cpu_stream.h"
#include <stdlib.h>

bool c64_stream_writable(c64_native_frame *f, uint64_t addr, size_t size) {
	return addr && size <= UINT64_MAX - addr &&
		c64_vm_probe(f->vm, addr, size, C64_ACCESS_WRITE, 1, nullptr) == C64_OK;
}

bool c64_stream_store(c64_native_frame *f, uint64_t addr, const void *data, size_t size) {
	if (c64_vm_write(f->vm, addr, data, size, nullptr) != C64_OK)
		return false;
	c64_reservation_clear(f->reservation);
	return true;
}

void c64_stream_close(c64_stream_io *io) {
	free(io->in.bounce);
	free(io->out.bounce);
}

static size_t chunk_size(size_t left) {
	return left < 65536 ? left : 65536;
}

static bool map_span(c64_native_frame *f, c64_stream_span *span, bool write, enum c64_stream_mode mode) {
	if (!span->left)
		return true;
	if (!span->addr || span->left > UINT64_MAX - span->addr)
		return false;
	span->size = span->left;
	span->data = c64_thunk_g2h(f, span->addr, span->size, write);
	if (span->data)
		return true;
	/* Check the whole range before advancing an irreversible host stream.
		One-shot calls need contiguous storage for their entire argument. */
	c64_access access = write ? C64_ACCESS_WRITE : C64_ACCESS_READ;
	if (c64_vm_probe(f->vm, span->addr, span->left, access, 1, nullptr) != C64_OK)
		return false;
	if (mode == C64_STREAM_CHUNKED)
		span->size = chunk_size(span->left);
	span->bounce = malloc(span->size);
	span->data = span->bounce;
	return span->data && (write ||
		c64_vm_read(f->vm, span->addr, span->data, span->size, nullptr) == C64_OK);
}

bool c64_stream_open(c64_native_frame *f, c64_stream_io *io, uint64_t src, size_t len,
					uint64_t dst, size_t cap, enum c64_stream_mode mode) {
	*io = (c64_stream_io){.in = {.addr = src, .left = len}, .out = {.addr = dst, .left = cap}};
	if (map_span(f, &io->in, false, mode) && map_span(f, &io->out, true, mode))
		return true;
	c64_stream_close(io);
	return false;
}

static void advance_span(c64_stream_span *span, size_t n) {
	if (n) {
		span->addr += n;
		span->left -= n;
		span->data += n;
		span->size -= n;
	}
}

bool c64_stream_advance(c64_native_frame *f, c64_stream_io *io, size_t used, size_t produced) {
	c64_stream_span *in = &io->in, *out = &io->out;
	if (used > in->size || produced > out->size)
		return false;
	if (produced) {
		if (out->bounce && c64_vm_write(f->vm, out->addr, out->data, produced, nullptr) != C64_OK)
			return false;
		c64_reservation_clear(f->reservation);
	}
	advance_span(in, used);
	advance_span(out, produced);
	/* Only repeat a host call when a hidden chunk boundary was reached.
		Keep any unconsumed part of the other buffer in place. */
	io->more = out->left && ((!in->size && in->left) || !out->size);
	if (io->more && !in->size && in->left) {
		in->data = in->bounce;
		in->size = chunk_size(in->left);
		if (c64_vm_read(f->vm, in->addr, in->data, in->size, nullptr) != C64_OK)
			return false;
	}
	if (io->more && !out->size) {
		out->data = out->bounce;
		out->size = chunk_size(out->left);
	}
	return true;
}
