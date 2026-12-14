#ifndef C64_WARM_H
#define C64_WARM_H
#include "craft64/loader.h"

/* Exclusive final run transfers the pristine VM to the task and consumes the loader. */
c64_status c64_loader_finish(c64_loader **loader, c64_run_report **out);
#endif
