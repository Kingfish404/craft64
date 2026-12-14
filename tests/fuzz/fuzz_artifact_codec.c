#include "compile/artifact/artifact.h"
#include "runtime/jit/jit.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size == 0 || size > C64_ART_WIRE_MAX + 64u)
		return 0;
	c64_artifact art;
	if (c64_artifact_decode((c64_byte_span){data, size}, &art) != C64_OK)
		return 0;
	if (c64_artifact_validate(&art) == C64_OK) {
		(void)c64_baseline_matches(&art);
		static uint8_t reencoded[C64_ART_WIRE_MAX];
		size_t used = 0;
		if (c64_artifact_encode(&art, reencoded, sizeof(reencoded), &used) == C64_OK) {
			c64_artifact again;
			if (c64_artifact_decode((c64_byte_span){reencoded, used}, &again) != C64_OK)
				abort();
			if (c64_artifact_validate(&again) != C64_OK)
				abort();
		}
	}
	return 0;
}
