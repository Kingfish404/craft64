#ifndef C64_OS_DARWIN_H
#define C64_OS_DARWIN_H

#include "craft64/darwin.h"

/* Register Darwin runtime page & symbol-binding hooks with the Mach-O loader.
	Called explicitly before c64_macho_load() so static archives retain Darwin. */
void c64_darwin_register_macho_hooks(void);

#endif
