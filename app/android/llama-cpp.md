# `llama.cpp` (Android `arm64-v8a`)

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Android NDK API 30 `arm64-v8a` (`c++_static`, Bionic `libc.so`/`libm.so`) |
| Upstream source | `ggml-org/llama.cpp` (`llama-simple`, `llama-bench`) |
| Default model | `SmolLM2-135M-Instruct-Q4_K_M.gguf` (~100 MiB) |
| Install path | `$HOME/Applications/android-rootfs/system/bin/llama-{simple,bench}` & `$HOME/Applications/android/models/` |
| Launchers | `craft64-android-llama`, `craft64-android-llama-bench` |

## Overview

- Runs Android `arm64-v8a` NEON quantized Transformer LLM inference (`llama.cpp`) on RV64 Linux hosts via the RVV 1.0 JIT and Android Bionic pthread runtime.
- Comparing prompt-processing (`pp`) and token-generation (`tg`) throughput across RV64 cores (`VLEN=256`).

## Setup

Cross-compile `llama-simple` and `llama-bench` with the Android NDK, fetch `SmolLM2-135M-Instruct-Q4_K_M.gguf`, and deploy:

```sh
# Local workstation:
./tools/android/setup-llama.sh

# Or deploy directly to an RV64 host:
RV64_HOST=<user@rv64-host> ./tools/android/setup-llama.sh
```

## Launch & Verification

```sh
# Text completion (default prompt, 32 tokens):
craft64-android-llama

# Custom prompt:
craft64-android-llama -m "$HOME/Applications/android/models/SmolLM2-135M-Instruct-Q4_K_M.gguf" \
  -n 32 "RISC-V is an open instruction set architecture that"

# Multi-threaded throughput benchmark (pp32 / tg16):
craft64-android-llama-bench -m "$HOME/Applications/android/models/SmolLM2-135M-Instruct-Q4_K_M.gguf" \
  -p 32 -n 16 -r 2 -t "$(nproc)"
```

## Desktop Integration

`setup-llama.sh` installs a `128x128` icon (`craft64-android-llama.png`), `${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-llama.desktop`, and `$HOME/Desktop/Android-Llama.desktop` to launch an interactive prompt / benchmark session from the desktop.

## Cleanup

```sh
rm -f "$HOME/Applications/android-rootfs/system/bin/llama-"{simple,bench} \
      "$HOME/Applications/android/"{run-android-llama,run-android-llama-bench,demo-android-llama,launch-android-llama-desktop}.sh \
      "$HOME/.local/bin/craft64-android-llama"{,-bench} \
      "$HOME/Applications/icons/craft64-android-llama.png" \
      "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-android-llama.png" \
      "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-llama.desktop" \
      "$HOME/Desktop/Android-Llama.desktop"
rm -rf "$HOME/Applications/android/models"
```
