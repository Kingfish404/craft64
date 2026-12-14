#ifndef C64_AOT_H
#define C64_AOT_H

#include "craft64/engine.h"

c64_status c64_aot_prepare(c64_engine *e, const c64_run_config *run, const uint64_t *roots,
							size_t count);

#endif
