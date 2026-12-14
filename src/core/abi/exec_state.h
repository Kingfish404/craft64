#ifndef C64_CORE_ABI_EXEC_STATE_H
#define C64_CORE_ABI_EXEC_STATE_H

#include "craft64/engine.h"
#include <stddef.h>
#include <stdint.h>

struct c64_vm;
struct c64_page;

typedef struct {
	uint64_t *address; /* The owning context exposes this field in snapshots. */
	alignas(8) uint64_t epoch;
	unsigned size;
	uint64_t value;
	uint64_t value2;
} c64_reservation;
static_assert(offsetof(c64_reservation, size) == 16);
static_assert(sizeof(c64_reservation) == 40);

/* Shared architectural execution state passed into isa/aarch64/exec helpers.
	Embedded as the common initial sequence of struct c64_engine in runtime/state. */
#define C64_EXEC_STATE_FIELDS                                                                      \
	c64_guest_context context;                                                                     \
	struct c64_vm *vm;                                                                             \
	c64_guest_profile profile;                                                                     \
	c64_reservation reservation;                                                                   \
	unsigned zva_bytes;                                                                            \
	uint64_t virtual_counter;                                                                      \
	bool wall_clock_counter;                                                                       \
	bool dit;                                                                                      \
	uint16_t sve_p[16];                                                                            \
	uint16_t sve_ffr;                                                                              \
	void (*on_hi_tlb_fill)(void *opaque, struct c64_page *page, bool threaded);                     \
	int64_t (*host_entropy)(uint8_t *data, size_t size, unsigned flags);                           \
	bool (*host_time)(unsigned id, int64_t *seconds, uint32_t *nanoseconds);                       \
	void *hook_opaque;

typedef struct c64_exec_state {
	C64_EXEC_STATE_FIELDS
} c64_exec_state;

#endif
