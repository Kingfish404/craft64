#ifndef C64_ARTIFACT_H
#define C64_ARTIFACT_H
#include "core/abi/isa.h"
#include "core/abi/native_frame.h"
#include "core/abi/versions.h"

typedef enum { C64_RELOC_BRANCH = 1, C64_RELOC_JAL = 2 } c64_reloc_kind;
typedef struct {
	uint32_t offset, target, kind;
} c64_reloc;

/* At a checked scalar access all previously committed state is canonical.
	Element counts completed memory effects of this guest instruction. */
typedef enum { C64_DEOPT_MEMORY = 1, C64_DEOPT_BUDGET, C64_DEOPT_CONTROL } c64_deopt_reason;
typedef enum { C64_BEFORE_INSTRUCTION = 1, C64_AFTER_ELEMENT, C64_AFTER_INSTRUCTION } c64_frontier;
typedef enum { C64_RESUME_DISPATCH = 1, C64_RESUME_GUEST_FAULT } c64_resume;
typedef struct {
	uint32_t offset, recovery, instruction, element, access, size;
	uint32_t reason, frontier, resume, slow;
} c64_deopt;
typedef struct {
	uint32_t host_off, recovery_off, slow_off;
	uint32_t encoding;
	c64_guest_pc guest_pc;
	uint16_t instruction;
	uint8_t element, access, size;
} c64_fault_state;
static_assert(sizeof(c64_fault_state) == 32);
typedef struct {
	uintptr_t base;
	uint8_t host[32];
	c64_fault_state points[];
} c64_fault_table;
typedef struct {
	c64_fault_table *table;
	uint32_t count;
	bool shared;
} c64_fault_map;
static_assert(sizeof(c64_fault_map) == 16 || sizeof(void *) != 8);
static inline uintptr_t c64_fault_host_pc(const c64_fault_map *map, const c64_fault_state *s) {
	return map->table->base + s->host_off;
}
static inline uintptr_t c64_fault_recovery_pc(const c64_fault_map *map, const c64_fault_state *s) {
	return map->table->base + s->recovery_off;
}
static inline uintptr_t c64_fault_slow_pc(const c64_fault_map *map, const c64_fault_state *s) {
	return map->table->base + s->slow_off;
}

typedef struct {
	c64_guest_pc pc;
	uint64_t mapping_epoch, generation;
	c64_digest profile, image;
	uint32_t abi, exact, count, flags;
	uint32_t source[C64_BLOCK_INSNS];
} c64_block_key;

/* Bounds apply to compilation scratch and decoding alike. Installation retains
	only RX, the source descriptor and the live portion of the fault map. */
typedef struct {
	c64_guest_pc target;
	uint32_t address, check, jump;
} c64_direct_link;
typedef struct {
	c64_block_key key;
	c64_digest identity, digest;
	uint32_t word_count, reloc_count, deopt_count, link_count;
	/* Private compiler facts. Imported artifacts are always linked conservatively. */
	unsigned deferred_edges;
	uint32_t cold_offset;
	bool kills_entry_flags;
	bool is_baseline;
	c64_direct_link links[C64_LINKS];
	uint8_t host[32];
	uint32_t words[C64_CODE_WORDS];
	c64_reloc relocs[C64_RELOCS];
	c64_deopt deopts[C64_DEOPTS];
} c64_artifact;

c64_guest_pc c64_key_pc(const c64_block_key *key, uint32_t index);
c64_status c64_block_identity(const c64_block_key *key, c64_digest *out);
c64_status c64_artifact_digest(const c64_artifact *a, c64_digest *out);
c64_status c64_artifact_seal(c64_artifact *a);
bool c64_host_map_valid(const c64_artifact *a);
c64_status c64_artifact_validate(const c64_artifact *a);
/* Structural verification also applies before sealing fresh local output. */
c64_status c64_artifact_check_layout(const c64_artifact *a);
c64_status c64_artifact_encode_local(c64_artifact *a, uint8_t **out, size_t *used);
c64_status c64_artifact_encode(const c64_artifact *a, uint8_t *out, size_t capacity, size_t *used);
c64_status c64_artifact_decode(c64_byte_span wire, c64_artifact *out);
bool c64_relocate_word(uint32_t word, const c64_reloc *r, uint32_t *out);
bool c64_deopts_valid(const c64_artifact *a);
void c64_fault_map_destroy(c64_fault_map *map);
c64_status c64_fault_map_build(const c64_artifact *a, uintptr_t base, c64_fault_map *out);
const c64_fault_state *c64_fault_find(const c64_fault_map *map, uintptr_t pc);
void c64_fault_register(const c64_fault_map *map);
const c64_fault_state *c64_fault_lookup(uintptr_t pc);

c64_status c64_publish(const c64_artifact *a, c64_executable *out);
void c64_unpublish(c64_executable *rx);
c64_fault_table *c64_slab_fault_table(struct c64_rx_slab *slab, unsigned count);
unsigned c64_artifact_fault_count(const c64_artifact *a);
c64_status c64_fault_map_build_into(const c64_artifact *a, uintptr_t base, uintptr_t cold_base,
									uint32_t split_off, c64_fault_table *table, bool shared,
									c64_fault_map *out);
c64_status c64_fault_map_build_mapped(const c64_artifact *a, uintptr_t base, uintptr_t cold_base,
									uint32_t split_off, const uint16_t *off_map,
									c64_fault_table *table, bool shared, c64_fault_map *out);
c64_status c64_block_fault_map(const c64_artifact *a, const c64_executable *rx, c64_fault_map *out);
c64_status c64_block_fault_map_mapped(const c64_artifact *a, const c64_executable *rx,
									const uint16_t *off_map, c64_fault_map *out);
#endif
