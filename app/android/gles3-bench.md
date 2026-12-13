# Android NDK OpenGL ES 3.0 Multi-Scene 3D Benchmark

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Android NDK API 30 `arm64-v8a` (`libEGL.so` + `libGLESv3.so`) |
| Source | `tools/android/apps/gles3_bench.c` |
| Install path | `$HOME/Applications/android-rootfs/system/bin/craft64-android-gles3-bench-bin` |
| Launcher | `craft64-android-gles3-bench` |

## Benchmark Scenes

1. **`phong-torus`**: 3,072-triangle parametric torus with per-fragment Blinn-Phong diffuse + specular lighting and 16-bit depth testing.
2. **`wave-terrain`**: 3,200-triangle animated harmonic heightfield with analytic vertex-shader normal lighting.
3. **`instanced-cubes`**: 216 rotating 3D lit cubes rendered in a single hardware-instanced draw call (`glDrawElementsInstanced`).
4. **`plasma-tunnel`**: Full-screen fragment shader ALU stress scene.

Reports per-scene FPS, average frame time (ms), hardware `GL_RENDERER`/`GL_VERSION`, and a composite GLES3 Benchmark Score (mean FPS).

## Setup

```sh
RV64_HOST=<user@rv64-host> ./tools/android/setup-apps.sh
```

## Launch & Verification

```sh
# Windowed on an active X11 / Xwayland display:
craft64-android-gles3-bench --frames 120

# Headless or MIT-SHM surfaceless EGL benchmark:
CRAFT64_EGL_SURFACELESS=1 craft64-android-gles3-bench --frames 120
```

## Desktop Integration

`setup-apps.sh` installs a `128x128` icon (`craft64-android-gles3-bench.png`), `${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-gles3-bench.desktop`, and `$HOME/Desktop/Android-GLES3-Bench.desktop` (alongside `$HOME/Desktop/Android-GLES3.desktop`).

## Cleanup

```sh
rm -f "$HOME/Applications/android-rootfs/system/bin/craft64-android-gles3-bench-bin" \
      "$HOME/Applications/android/"{run-android-gles3-bench,demo-android-gles3-bench,launch-android-gles3-bench-desktop}.sh \
      "$HOME/.local/bin/craft64-android-gles3-bench" \
      "$HOME/Applications/icons/craft64-android-gles3-bench.png" \
      "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-android-gles3-bench.png" \
      "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-gles3-bench.desktop" \
      "$HOME/Desktop/Android-GLES3-Bench.desktop"
```
