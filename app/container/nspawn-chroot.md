# Distrobox, `systemd-nspawn`, and `chroot` (ARM64 Environments)

## Environment Summary

| Field | Value |
| --- | --- |
| Environments | Distrobox (rootless Podman), `systemd-nspawn`, and classic `chroot` |
| `binfmt_misc` interpreter | `/usr/local/bin/craft64-static` or `/usr/bin/craft64-static` (`flags=POCF`) |
| Emulator inside rootfs | **None** (never copy `craft64-static` or `qemu-aarch64-static` into the rootfs) |
| Typical use cases | Interactive ARM64 dev shells sharing `$HOME`/X11/Wayland, minimal ARM64 rootfs builds, CI sysroot preparation |

## Prerequisites

Register `craft64-static` with `POCF` once on the RV64 host (see [README.md](README.md)):

```sh
./tools/container/setup-binfmt.sh --disable-competing
craft64-binfmt status
```

---

## 1. Distrobox (Rootless Interactive ARM64 Dev Container)

Distrobox wraps rootless Podman (or Docker) to create an ARM64 Linux environment that shares `$HOME`, SSH agent, Wayland/X11 sockets, and audio while keeping ARM64 packages completely out of the RV64 host `/usr`:

```sh
# Create an ARM64 Ubuntu 24.04 Distrobox backed by rootless Podman:
distrobox create --yes \
	--name arm64-dev \
	--image ubuntu:24.04 \
	--additional-flags "--arch arm64 --shm-size=512m"

# Enter the interactive ARM64 shell (no root required):
distrobox enter arm64-dev

# Inside the container:
uname -m
dpkg --print-architecture
```

> [!NOTE]
> Distrobox copies the host environment into the container. Make sure `CRAFT64_ROOTFS` is **unset** in your host shell (or pass `--additional-flags "--arch arm64 -e CRAFT64_ROOTFS="` if needed) so `craft64-static` binds to the container's own `/`.

Cleanup:

```sh
distrobox rm --force arm64-dev
```

---

## 2. `systemd-nspawn` (Lightweight ARM64 Rootfs Container)

`systemd-nspawn` boots or executes commands inside a plain ARM64 directory tree (such as one built with `debootstrap --arch=arm64` or extracted from an OCI tarball) without needing a container daemon.

### Provisioning a Sample ARM64 Rootfs (Example: Ubuntu 24.04)

```sh
ROOTFS="$HOME/Applications/arm64-nspawn-noble"
mkdir -p "$ROOTFS"

# Option A: Export a clean ARM64 rootfs from Podman (zero root required for export):
cid=$(podman create --arch arm64 ubuntu:24.04 /bin/true)
podman export "$cid" | tar -xf - -C "$ROOTFS"
podman rm "$cid"

# Option B: Bootstrap with debootstrap (requires sudo on Debian/Ubuntu):
# sudo debootstrap --arch=arm64 noble "$ROOTFS" http://ports.ubuntu.com/ubuntu-ports/
```

### Running Commands via `systemd-nspawn`

Because `craft64-static` is pinned with `F` (`fix-binary`), **do not** copy any binary into `$ROOTFS`:

```sh
sudo systemd-nspawn --quiet --directory="$ROOTFS" /bin/uname -m
# Expected output: aarch64

# Interactive ARM64 shell with isolated mounts and networking:
sudo systemd-nspawn --directory="$ROOTFS" /bin/bash
```

---

## 3. Classic `chroot`

For minimal scripts or sysroot maintenance where neither Podman nor `systemd-nspawn` is installed:

```sh
ROOTFS="$HOME/Applications/arm64-nspawn-noble"

# Single-command execution (works even without /proc thanks to binfmt_misc O+F flags):
sudo chroot "$ROOTFS" /bin/uname -m
```

For multi-process workloads (`apt`, `dpkg`, shell pipelines, shebang fallback via `/proc/self/exe`), bind-mount the virtual filesystems before entering `chroot` and unmount cleanly afterward:

```sh
ROOTFS="$HOME/Applications/arm64-nspawn-noble"
sudo mount --bind /proc "$ROOTFS/proc"
sudo mount --bind /sys "$ROOTFS/sys"
sudo mount --bind /dev "$ROOTFS/dev"
sudo mount --bind /dev/pts "$ROOTFS/dev/pts"

sudo chroot "$ROOTFS" /bin/bash -lc 'uname -m && ls /proc/self/exe'

sudo umount "$ROOTFS/dev/pts" "$ROOTFS/dev" "$ROOTFS/sys" "$ROOTFS/proc"
```

## Automated Verification

```sh
# Verify Distrobox (when installed):
./tools/container/verify-containers.sh --engine distrobox

# Verify systemd-nspawn and chroot against an existing ARM64 rootfs:
./tools/container/verify-containers.sh --engine nspawn,chroot --rootfs "$HOME/Applications/arm64-nspawn-noble"
```

## Known Pitfalls

- **Missing `/proc` inside bare `chroot`**: Single ARM64 binaries execute cleanly without `/proc` via `AT_EXECFD` (`O` flag), and single-threaded in-process `execve` works without reopening the host binary. However, multi-threaded `execve` fallback and tools inspecting `/proc/self/exe` require `/proc` to be mounted inside the chroot.
- **DNS resolution inside `chroot` / `nspawn`**: Copy or bind `/etc/resolv.conf` into `$ROOTFS/etc/resolv.conf` if `apt`/`apk` needs network access inside a bare chroot.
- **Do not reuse `$HOME/Applications/desktop-rootfs` as a writable `nspawn`/`chroot` rootfs**: Keep desktop app sysroots separate from mutable container rootfs directories so desktop app package inventories (`packages.tsv`) stay reproducible.

## Cleanup

```sh
# Ensure no bind mounts remain before removing a custom chroot/nspawn rootfs:
sudo umount "$HOME/Applications/arm64-nspawn-noble"/{dev/pts,dev,sys,proc} 2>/dev/null || true
rm -rf "$HOME/Applications/arm64-nspawn-noble"
```
