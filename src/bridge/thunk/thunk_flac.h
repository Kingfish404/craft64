#ifndef C64_THUNK_FLAC_H
#define C64_THUNK_FLAC_H

#include "bridge/thunk/thunk_media.h"

typedef struct {
	uint32_t blocksize, rate, channels, assignment, bits, number_type;
	uint64_t number;
	uint8_t crc;
} flac_header;
static_assert(sizeof(flac_header) == 40 && offsetof(flac_header, number) == 24);

bool c64_flac_copy_frame(c64_vm *vm, media_buffer *b, bool legacy, const flac_header *header,
						const int32_t *const *pcm, uint64_t *planes);
bool c64_flac_copy_metadata(c64_vm *vm, media_buffer *b, const void *metadata);

#endif
