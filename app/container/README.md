# ARM64 Containers on RV64 Linux (`binfmt_misc` + `craft64-static`)

This directory provides reproducible runbooks for running unmodified `linux/arm64` (`aarch64`) OCI containers and rootfs environments on RV64 Linux hosts (e.g., SpacemiT K1/K3, SiFive P550, XuanTie C920) using **`craft64-static`** registered as the Linux kernel `binfmt_misc` handler.

Once `craft64-static` is registered with the kernel `POCF` flags (especially `F` / `fix-binary`), **rootless Podman**, **Docker / Buildx**, **Distrobox**, **`systemd-nspawn`**, and **`chroot`** can pull, run, and build standard ARM64 images (`alpine`, `ubuntu`, `debian`, `fedora`, etc.) directly with **zero emulator binaries or RV64 libraries inside the container image**.

> [!IMPORTANT]
> **One-time host `sudo` requirement**: Unlike the rootless desktop and CLI runbooks in `app/`, registering a kernel `binfmt_misc` interpreter writes to `/proc/sys/fs/binfmt_misc/register` and `/etc/binfmt.d/zz-craft64-aarch64.conf`, which requires a one-time `root`/`sudo` step on the RV64 host. After registration, running **rootless Podman** or **Distrobox** containers requires **no `root` privileges** and never modifies host `/usr` with ARM64 payloads.

## Runbooks in This Directory

- [podman.md](podman.md) - Rootless (and rootful) Podman `podman run --arch arm64` and `podman build --arch arm64`.
- [docker.md](docker.md) - Docker Engine and `docker buildx` (`--platform linux/arm64`) plus handling `tonistiigi/binfmt` conflicts.
- [nspawn-chroot.md](nspawn-chroot.md) - Lightweight `systemd-nspawn`, `chroot`, and interactive ARM64 `distrobox` environments.

## How Zero-Emulator Container Dispatch Works

1. **Why `craft64-static` is mandatory**: The kernel `F` (`fix-binary`) flag opens the interpreter binary at registration time and keeps that file descriptor pinned across mount namespaces. However, the kernel does **not** pin dynamic shared libraries (`ld-linux-riscv64-lp64d.so.1`, `libc.so.6`). Because an ARM64 container has no RV64 dynamic loader or RV64 libc, registering dynamic `craft64` fails inside containers, whereas statically linked **`craft64-static`** (zero `PT_INTERP`) executes cleanly in any mount namespace.
2. **Kernel `POCF` flags** (see [docs/binfmt.md](../../docs/binfmt.md) for auxiliary-vector details):
   - **`P` (`preserve-argv0`)**: Preserves guest `argv[0]` so multicall binaries (`busybox` in Alpine, login shells `-sh`/`-bash`, `git`) behave identically to native ARM64.
   - **`O` (`open-binary`, `AT_EXECFD`)**: Passes an open executable descriptor directly into `craft64-static`, supporting execute-only (`0111`) binaries and chroots without `/proc`.
   - **`C` (`credentials`)**: Preserves binary credential semantics alongside `O`.
   - **`F` (`fix-binary`)**: Pins `craft64-static` in the kernel across container mount namespaces so container images remain 100% pure ARM64.
3. **Automatic container rootfs & compatibility defaults**: When invoked via `binfmt_misc`, `craft64-static` enables full Linux compatibility mode (`CRAFT64_DESKTOP=1`) by default and automatically detects `/` as the guest rootfs whenever `/lib/ld-linux-aarch64.so.1` (glibc: Debian/Ubuntu/Fedora) or `/lib/ld-musl-aarch64.so.1` (musl: Alpine, Node Alpine) is present inside the container - **no manual musl loader bind-mount and no extra `-e CRAFT64_DESKTOP=1` flag are needed**.
4. **Coexistence with host desktop apps**: Desktop runbooks (`app/*.md`) launch dynamic `$HOME/.local/bin/craft64` explicitly (not via `binfmt_misc`). Registering `/usr/local/bin/craft64-static` (or `/usr/bin/craft64-static`) in `binfmt_misc` does **not** interfere with host desktop GPU/library thunks.

## Standard Host Layout

| Purpose | Standard Path | Notes |
| --- | --- | --- |
| Static RV64 container interpreter | `/usr/local/bin/craft64-static` (or `/usr/bin/craft64-static` via `.deb`) | Zero `PT_INTERP` static ELF (`make static-cli`). Always stage and atomically `mv -f`, then re-register `binfmt_misc`. |
| `binfmt_misc` management CLI | `/usr/local/bin/craft64-binfmt` (or `/usr/bin/craft64-binfmt`) | Deployed from [tools/binfmt/craft64-binfmt](../../tools/binfmt/craft64-binfmt). |
| Persistent systemd registration | `/etc/binfmt.d/zz-craft64-aarch64.conf` | Uses `zz-` prefix so `systemd-binfmt` loads it after `/usr/lib/binfmt.d/qemu-aarch64.conf` (Linux `binfmt_misc` matches LIFO - last registered wins). |
| Active kernel registration | `/proc/sys/fs/binfmt_misc/craft64-aarch64` | Inspect via `craft64-binfmt status`. |

## One-Command Setup (Build, Deploy & Register)

From a development workstation with an RV64 cross-compiler (`RV64_HOST=<user@rv64-host>`) or directly on an RV64 host:

```sh
# Cross-build (auto-detecting rv64gc/rva22/rva23), atomically deploy, and register POCF:
RV64_HOST=<user@rv64-host> ./tools/container/setup-binfmt.sh

# Locally on an RV64 host:
./tools/container/setup-binfmt.sh

# If qemu-aarch64 is already active in binfmt_misc and should be disabled cleanly:
./tools/container/setup-binfmt.sh --disable-competing
```

Or if you installed the `.deb` release package (which ships `/usr/bin/craft64-static`), switch the system `binfmt_misc` handler to the static binary:

```sh
sudo craft64 binfmt register --static --interpreter /usr/bin/craft64-static --flags POCF --systemd
craft64 binfmt status --container
craft64 shell container --image alpine:latest                 # auto-selects podman, docker, nerdctl or distrobox
craft64 shell container --backend docker --image alpine:latest
```

To deploy both dynamic `craft64` and static `craft64-static` to `$HOME/.local/bin` via the general RV64 installer:

```sh
RV64_STATIC=1 RV64_HOST=<user@rv64-host> ./tools/rv64/install.sh
```

## Verification

Run the automated verification suite locally on an RV64 host or remotely via SSH:

```sh
# Auto-detect installed container engines (podman, docker, distrobox) and test alpine + ubuntu:24.04:
RV64_HOST=<user@rv64-host> ./tools/container/verify-containers.sh

# When using a registry mirror for Docker Hub library images:
RV64_HOST=<user@rv64-host> ./tools/container/verify-containers.sh --engine podman --mirror <mirror>/library --build
```

## Container Tuning & Operational Pitfalls

1. **Never leak host `CRAFT64_ROOTFS` into containers**: Do not pass `-e CRAFT64_ROOTFS="$HOME/Applications/desktop-rootfs"` into a container; leave `CRAFT64_ROOTFS` unset so `craft64-static` binds to the container's own `/`.
2. **Upgrading `craft64-static` requires re-registering `binfmt_misc` (`F` flag pins the inode)**: Because `F` (`fix-binary`) keeps an open kernel file descriptor to the inode registered at `register` time, simply replacing `/usr/local/bin/craft64-static` leaves new containers running the old unlinked inode (`craft64-static (deleted)` in `ps`). Always upgrade via `./tools/container/setup-binfmt.sh` (or `craft64-binfmt register --static ...`), restart long-lived containers, and confirm `ps -eo args | grep craft64-static` shows no `(deleted)`.
3. **Competing `qemu-aarch64` handler & `zz-` reboot priority**: If `qemu-user-static` or `qemu-user-binfmt` is installed, `/usr/lib/binfmt.d/qemu-aarch64.conf` is present. `craft64-binfmt register --systemd` writes `/etc/binfmt.d/zz-craft64-aarch64.conf` so `systemd-binfmt` registers CRaft64 *after* `qemu-aarch64` across reboots (Linux `binfmt_misc` is LIFO), and `./tools/container/setup-binfmt.sh --disable-competing` disables `qemu-aarch64` immediately without uninstalling it (reversible via `echo 1 | sudo tee /proc/sys/fs/binfmt_misc/qemu-aarch64`).
4. **Two verified `/dev/shm` JIT cache strategies (huge impact on RAM & startup)**:
   - Default container `/dev/shm` is an **ephemeral 64 MiB `tmpfs`**. When `craft64-static` runs as container PID 1 with an ephemeral `<= 64 MiB` `/dev/shm`, no pre-existing `memo-*.shm`, and no explicit `CRAFT64_SHARED_CACHE*` override, it automatically skips creating an ephemeral SHM file (saving **~64 MiB RSS / Private Dirty** on single-service containers such as Node.js 20 while keeping `0.0%` idle CPU).
   - **Strategy A - Single long-lived service / minimum memory**: default behavior for PID 1 in a standard 64 MiB `/dev/shm` container; for child processes under an entrypoint wrapper or larger `/dev/shm`, you can still opt out explicitly with `-e CRAFT64_SHARED_CACHE=off`.
   - **Strategy B - Fast restarts / multi-container / CI builds**: bind-mount a persistent host directory (`mkdir -p -m 700 /dev/shm/craft64-containers`) into containers via `-v /dev/shm/craft64-containers:/dev/shm/craft64-0:rw` (or pass `--shm-size=256m` / `512m` for multi-process builds). Because rootless Podman maps container UID 0 to your host UID and `binfmt_misc` (`F`) pins the identical `craft64-static` inode across containers, separate `podman run` invocations achieve **91-99% SHM cache hit rates** and **1.56x-2.30x faster warm startup**.
5. **Debugging inside a container**: Pass environment variables directly on `podman run` / `docker run` (not only inside a nested subshell, because in-process `execve` inherits the entrypoint's trace flags):
   - `-e CRAFT64_ENGINE=interp` (force interpreter for bisecting JIT issues)
   - `-e CRAFT64_SHARED_CACHE_STATS=1` (print SHM hit/miss/capacity summary on exit)
   - `-e CRAFT64_SYSCALL_TRACE=1` (trace guest Linux syscalls to stderr)
6. **Seccomp profiles on older container runtimes**: RV64 JIT execution relies on `riscv_flush_icache`, `mprotect(PROT_EXEC)`, and `memfd_create`. Modern `crun` / `runc` profiles on RV64 allow these by default; if an older seccomp policy blocks them with `EPERM`/`SIGSYS`, test with `--security-opt seccomp=unconfined` to confirm and update the host's seccomp JSON profile.

## Rollback & Cleanup

```sh
# Unregister craft64-aarch64 and remove /etc/binfmt.d/zz-craft64-aarch64.conf:
./tools/container/setup-binfmt.sh --uninstall

# Also remove /usr/local/bin/craft64-static and /usr/local/bin/craft64-binfmt:
./tools/container/setup-binfmt.sh --uninstall --purge
```
