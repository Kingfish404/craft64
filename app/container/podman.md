# Rootless Podman (`--arch arm64`)

## Environment Summary

| Field | Value |
| --- | --- |
| Container engine | Podman (rootless recommended; rootful also supported) |
| Target platform | `linux/arm64` (`--arch arm64`) |
| `binfmt_misc` interpreter | `/usr/local/bin/craft64-static` or `/usr/bin/craft64-static` (`flags=POCF`) |
| Emulator inside container | **None** (unmodified upstream ARM64 OCI images) |
| Verified guest libc | glibc (`ubuntu:24.04`, `debian:bookworm`, `fedora`) and musl (`alpine`) |
| Provisioning helper | `tools/container/setup-binfmt.sh` & `tools/container/verify-containers.sh` |

## Prerequisites on the RV64 Host

1. **Register `craft64-static` in `binfmt_misc`** (one-time `sudo` setup; see [README.md](README.md)):

```sh
./tools/container/setup-binfmt.sh --disable-competing
craft64-binfmt status
```

Verify the status output reports `flags: POCF` and `linkage: static (container-ready)` with no competing active AArch64 handler warning.

2. **Install and verify rootless Podman on the RV64 host**:

```sh
# Debian / Ubuntu / Bianbu RV64 hosts:
sudo apt-get update
sudo apt-get install -y podman crun uidmap slirp4netns fuse-overlayfs

# Verify subordinate UID/GID ranges for the current non-root user:
grep "^$(id -un):" /etc/subuid /etc/subgid
```

If your user is missing subordinate IDs, allocate a standard range once:

```sh
sudo usermod --add-subuids 100000-165535 --add-subgids 100000-165535 "$(id -un)"
podman system migrate
```

Check rootless configuration:

```sh
podman info --format '{{.Host.Security.Rootless}} {{.Host.OCIRuntime.Name}} {{.Store.GraphDriverName}}'
```

## Running Unmodified ARM64 Containers (Zero Root, Zero Emulator)

### 1. Alpine Linux (`musl` + `busybox` multicall `argv[0]` check)

```sh
podman run --rm --arch arm64 alpine uname -m
# Expected output: aarch64

podman run --rm --arch arm64 alpine /bin/sh -c '
	echo "arch=$(uname -m) argv0=$0"
	apk --version
	ls -la /usr/bin/craft64-static /usr/bin/qemu-aarch64-static 2>&1 || true
'
```

### 2. Ubuntu 24.04 / Debian (`glibc` + `apt` multi-process check)

```sh
podman run --rm --arch arm64 ubuntu:24.04 uname -m
# Expected output: aarch64

podman run --rm -it --arch arm64 ubuntu:24.04 /bin/bash -lc '
	uname -m
	dpkg --print-architecture
	ldd /bin/ls
'
```

### 3. Package Installation & Multi-Process Workloads

Give the container extra `/dev/shm` when running multi-process package managers or compilers so `craft64-static`'s shared translation cache has room:

```sh
podman run --rm --arch arm64 --shm-size=512m ubuntu:24.04 /bin/bash -lc '
	apt-get update -qq
	apt-get install -y -qq --no-install-recommends python3 jq
	python3 -c "import platform; print(platform.machine())"
	echo "{\"arch\":\"arm64\"}" | jq -r .arch
'
```

### 4. Building Native ARM64 OCI Images on RV64 (`podman build --arch arm64`)

Because `binfmt_misc` (`F`) dispatches `RUN` steps transparently without copying any translator into the rootfs, the resulting OCI image is completely clean and portable to real ARM64 servers:

```sh
tmpdir=$(mktemp -d)
cat > "$tmpdir/Containerfile" <<'EOF'
FROM alpine:latest
RUN apk add --no-cache file curl \
 && uname -m > /etc/built-arch \
 && grep -qx aarch64 /etc/built-arch
CMD ["cat", "/etc/built-arch"]
EOF

podman build --arch arm64 -t craft64-demo-arm64:local "$tmpdir"
podman run --rm --arch arm64 craft64-demo-arm64:local
rm -rf "$tmpdir"
```

## Passing `craft64` Runtime Environment Variables

Environment variables prefixed with `CRAFT64_` are honored directly by `craft64-static` inside the container:

```sh
# Trace guest Linux syscalls for a failing binary inside a container:
podman run --rm --arch arm64 -e CRAFT64_SYSCALL_TRACE=1 alpine /bin/true

# Force the interpreter to isolate a JIT issue:
podman run --rm --arch arm64 -e CRAFT64_ENGINE=interp alpine uname -m

# Disable disk artifact cache explicitly:
podman run --rm --arch arm64 -e CRAFT64_ARTIFACT_CACHE=off alpine uname -m
```

## Automated Verification

```sh
./tools/container/verify-containers.sh --engine podman --images alpine,ubuntu:24.04 --build
```

## Known Pitfalls

- **Do not pass host `CRAFT64_ROOTFS`**: Leaving `CRAFT64_ROOTFS` unset lets `craft64-static` bind automatically to the container's own `/` (`lib/ld-linux-aarch64.so.1` or `lib/ld-musl-aarch64.so.1`). Passing a host path like `$HOME/Applications/desktop-rootfs` breaks container isolation.
- **Image architecture cache mismatch**: If you previously pulled `alpine:latest` for native `riscv64`, Podman may reuse the cached manifest tag unless `--arch arm64` (or `podman pull --arch arm64 alpine:latest`) is specified explicitly.
- **Rootless `crun` vs `runc` seccomp on older RV64 distros**: If `podman run` fails immediately with `EPERM` or `SIGSYS` inside the JIT, verify with `--security-opt seccomp=unconfined` whether the host seccomp JSON lacks `riscv_flush_icache` or `memfd_create`.
- **Small default `/dev/shm` (64 MiB)**: Increase with `--shm-size=512m` for heavy builds or long-lived multi-process containers.
- **Rootless lingering services**: If running background ARM64 containers via Podman systemd user units (`quadlet`), enable user linger once with `loginctl enable-linger "$(id -un)"`.

## Cleanup

```sh
# Remove demo image and unused containers/images:
podman rmi -f craft64-demo-arm64:local 2>/dev/null || true
podman container prune -f

# Optional: unregister binfmt_misc when no longer needed:
./tools/container/setup-binfmt.sh --uninstall
```
