#ifndef C64_UNIT_TEST_H
#define C64_UNIT_TEST_H

#include <stddef.h>
#include <stdint.h>

void c64_test_begin(const char *name);
bool c64_test_check(bool passed, const char *expression, const char *file, int line);
void c64_test_compiler(void);
void c64_test_ipc(void);
void c64_test_cache_directory(const char *directory);
void c64_test_worker(const char *path, const char *wrapper, const char *self);
void c64_test_rvv(void);
void c64_test_rvv_fp_forms(void);
void c64_test_rvv_fp_exec(void);
void c64_test_rvv_lowerings(void);
void c64_test_rvv_regressions(void);
void c64_test_rvv_wide(unsigned vlenb);
void c64_test_non_rvv(void);
void c64_test_base(void);
void c64_test_decode(void);
uint32_t c64_scalar_fixture(unsigned id);
void c64_test_ir(void);
void c64_test_vm(void);
void c64_test_thunk_sci(void);
void c64_test_thunk_compress(void);
void c64_test_thunk_media(void);
void c64_test_rv64(void);
void c64_test_chain(void);
struct c64_engine *c64_test_chain_program(uint64_t pc, const uint32_t *words, unsigned count);
void c64_test_artifact(void);
void c64_test_fault(void);
void c64_test_cpu(void);
void c64_test_elf(void);
void c64_test_graphics(void);
void c64_test_video(void);
void c64_test_linux(void);
void c64_test_interp_resolve(void);
void c64_test_interp_fast(void);
void c64_test_darwin(void);
void c64_test_binfmt(void);
void c64_test_elf_header(uint8_t *file, uint16_t type, uint64_t entry, uint16_t phnum);
void c64_test_phdr(uint8_t *ph, uint32_t type, uint32_t flags, uint64_t offset,
					uint64_t addr, uint64_t filesz, uint64_t memsz, uint64_t align);
int c64_dump_registry(void);
int c64_dump_evidence(void);
int c64_check_isa_words(void);
int c64_audit_isa_words(void);

#define C64_CHECK(expr) ((void)c64_test_check((expr), #expr, __FILE__, __LINE__))
#define C64_REQUIRE(expr) do { if (!c64_test_check((expr), #expr, __FILE__, __LINE__)) return; } while (0)
#define C64_COUNT(array) (sizeof(array) / sizeof((array)[0]))

#endif
