#ifndef C64_LOADER_GRAPHICS_H
#define C64_LOADER_GRAPHICS_H

/* Register host graphics thunk providers (EGL, GLES, Vulkan) with bridge/thunk.
	Called explicitly by OS assembly so static archives retain the graphics objects. */
void c64_graphics_register_thunks(void);

#endif
