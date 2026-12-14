#ifndef C64_ARTIFACT_H
#define C64_ARTIFACT_H
#include "craft64/engine.h"

enum {
	C64_ART_SCHEMA = 3,
	C64_NATIVE_ABI = 8,
	C64_BLOCK_INSNS = 192,
	C64_CODE_WORDS = 8192,
	C64_RELOCS = 512,
	C64_LINKS = 16,
	C64_FAULTS = 2 * C64_BLOCK_INSNS,
	C64_DEOPTS = 3 * C64_BLOCK_INSNS,
	C64_ART_WIRE_MAX = 65536
};

enum {
	C64_ZBA = 1,
	C64_ZBB = 2,
	C64_ZBS = 4,
	C64_ZICOND = 8,
	C64_SCALAR_ISA = 15,
	C64_CHAIN = 16,
	C64_DIRECT_VA = 32,
	C64_BIASED = 64,
	C64_GUARD = 128,
	C64_INDEX_GUARD = 256,
	C64_OPEN_BUDGET = 2048,
	C64_RVV = 4096,
	C64_FAST_STORES = 8192,
	C64_FAST_LUI_MEM = 16384,
	C64_ASYNC_IRQ = 32768,
	C64_HI_VA = 0x10000000u,
	C64_MODE_MASK = 511 | C64_OPEN_BUDGET | C64_RVV | C64_FAST_STORES | C64_FAST_LUI_MEM |
					C64_ASYNC_IRQ | C64_HI_VA,
	C64_DEAD_TAKEN = 512,
	C64_DEAD_NEXT = 1024,
	C64_DEAD_SIDE_SHIFT = 16,
	C64_DEAD_INT_SIDES = 0x04000000u,
	C64_DEAD_SIDE_MASK = 0x0fff0000u
};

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
	uintptr_t host_pc, recovery_pc, slow_pc;
	c64_guest_pc guest_pc;
	uint32_t instruction, element, encoding, access, size;
} c64_fault_state;
typedef struct {
	uint32_t count;
	uint8_t host[32];
	bool shared;
	c64_fault_state *points;
} c64_fault_map;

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

typedef struct {
	void *base;
	void *cold_base;
	struct c64_rx_slab *slab;
	struct c64_bound_link *links;
	uint32_t size;
	uint32_t cold_size;
	uint32_t link_count;
} c64_executable;
c64_status c64_publish(const c64_artifact *a, c64_executable *out);
void c64_unpublish(c64_executable *rx);
c64_fault_state *c64_slab_fault_states(struct c64_rx_slab *slab, unsigned count);
c64_status c64_block_fault_map(const c64_artifact *a, const c64_executable *rx, c64_fault_map *out);
#endif
