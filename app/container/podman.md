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
craft64 binfmt status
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

## Passing `craft64` Runtime Environment Variables & Performance Tuning

### 1. Host-Shared `/dev/shm` JIT Cache (Fast Container Restarts & CI)

Bind-mounting a single host-owned `0700` `/dev/shm` directory with an explicit `CRAFT64_SHARED_CACHE` path lets completely separate rootless Podman containers reuse compiled JIT blocks regardless of guest UID (91-99% hit rate measured on SpacemiT K1/K3, cutting warm Node.js startup by 1.56x-2.30x):

```sh
mkdir -p -m 700 /dev/shm/craft64-containers
podman run --rm --arch arm64 \
	-v /dev/shm/craft64-containers:/dev/shm/craft64-cache:rw \
	-e CRAFT64_SHARED_CACHE=/dev/shm/craft64-cache \
	node:20-alpine node -p 'process.arch + " " + process.version'
```

For images that run as a non-root user (such as `USER node` / UID 1000) in rootless Podman, add `--userns=keep-id` so the bind-mounted `0700` directory UID matches `geteuid()` inside the container. Avoid hardcoding `/dev/shm/craft64-0` unless the container runs as UID 0; if an explicit `CRAFT64_SHARED_CACHE` directory fails the `geteuid()` + `0700` safety check, `craft64-static` skips it and logs `craft64: shm_cache skipped ... reason=owner_or_mode` to stderr.

### 2. Minimum Memory for Single Long-Lived Services

When a container runs one long-lived service as PID 1 with Podman's default 64 MiB `/dev/shm` and no host-mounted cache, `craft64-static` automatically skips creating an ephemeral SHM cache (saving ~64 MiB RSS / Private Dirty). If the service runs under an entrypoint wrapper (`--init` or shell) and does not share `/dev/shm` with other containers, pass `-e CRAFT64_SHARED_CACHE=off` explicitly:

```sh
podman run -d --name my-node-svc --arch arm64 \
	-e CRAFT64_SHARED_CACHE=off \
	-p 127.0.0.1:8080:8080 \
	node:20-alpine node server.js
```

### 3. Avoid `podman run --rm` in Tight Loops (`podman exec` is 6x-15x Faster)

On RV64 hosts, `podman create` alone takes ~3 seconds (Go CLI + storage layer setup), whereas `craft64-static` executes an Alpine command in 26-61 ms warm. For repeated CLI invocations, keep a single container running with `--init` and run commands via `podman exec`:

```sh
podman run -d --init --name arm64-work --arch arm64 --shm-size=256m alpine:latest sleep infinity
podman exec arm64-work uname -m
# Cleanly stops immediately on SIGTERM thanks to --init:
podman rm -f arm64-work
```

### 4. Debugging Environment Variables

Pass `CRAFT64_*` flags directly to `podman run` so they apply to PID 1 and inherited in-process `execve` children:

```sh
# Trace guest Linux syscalls for a failing binary inside a container:
podman run --rm --arch arm64 -e CRAFT64_SYSCALL_TRACE=1 alpine /bin/true

# Inspect cross-container SHM cache hit rate on exit:
podman run --rm --arch arm64 -e CRAFT64_SHARED_CACHE_STATS=1 alpine uname -m

# Force the interpreter to isolate a JIT issue:
podman run --rm --arch arm64 -e CRAFT64_ENGINE=interp alpine uname -m
```

### 5. Using Registry Mirrors

When direct access to `docker.io` is slow or restricted, verify a registry mirror returns HTTP `401` (registry auth challenge) or `200` (JSON manifest) rather than an HTML page, then pull with an explicit mirror prefix:

```sh
curl -s -o /dev/null -m 8 -w '%{http_code}\n' \
	-H 'Accept: application/vnd.oci.image.index.v1+json,application/vnd.docker.distribution.manifest.list.v2+json' \
	'https://<mirror>/v2/library/alpine/manifests/latest'

podman pull --arch arm64 <mirror>/library/alpine:latest
```

### 6. Persistent User Service (`systemd --user`)

Podman 5.x deprecated `podman generate systemd`. Write a minimal user unit in `~/.config/systemd/user/<app>.service` and enable user linger:

```ini
[Unit]
Description=<app> (ARM64 container via CRaft64 binfmt_misc)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
Restart=always
RestartSec=3
ExecStartPre=-/usr/bin/podman rm -f <app>
ExecStart=/usr/bin/podman run --init --name <app> --arch arm64 -e CRAFT64_SHARED_CACHE=off -p 127.0.0.1:8080:8080 <image>
ExecStop=/usr/bin/podman stop -t 5 <app>
ExecStopPost=-/usr/bin/podman rm -f <app>

[Install]
WantedBy=default.target
```

```sh
loginctl enable-linger "$(id -un)"
systemctl --user daemon-reload
systemctl --user enable --now <app>.service
```

## Automated Verification

```sh
./tools/container/verify-containers.sh --engine podman --images alpine,ubuntu:24.04 --build
# Or with a registry mirror:
./tools/container/verify-containers.sh --engine podman --mirror <mirror>/library --images alpine,ubuntu:24.04 --build
```

## Known Pitfalls

- **Do not pass host `CRAFT64_ROOTFS`**: Leaving `CRAFT64_ROOTFS` unset lets `craft64-static` bind automatically to the container's own `/` (`lib/ld-linux-aarch64.so.1` or `lib/ld-musl-aarch64.so.1`). Passing a host path like `$HOME/Applications/desktop-rootfs` breaks container isolation.
- **PID 1 ignores unhandled `SIGTERM`**: Just like native Linux containers, running `/bin/sleep` or a bare shell script as PID 1 causes `podman stop` to wait 10 s before `SIGKILL`. Pass `--init` to forward signals cleanly.
- **Image architecture cache mismatch**: If you previously pulled `alpine:latest` for native `riscv64`, Podman may reuse the cached manifest tag unless `--arch arm64` (or `podman pull --arch arm64 alpine:latest`) is specified explicitly.
- **Rootless `crun` vs `runc` seccomp on older RV64 distros**: If `podman run` fails immediately with `EPERM` or `SIGSYS` inside the JIT, verify with `--security-opt seccomp=unconfined` whether the host seccomp JSON lacks `riscv_flush_icache` or `memfd_create`.
- **Upgrading `craft64-static` while containers exist**: Because `binfmt_misc` flag `F` pins the interpreter inode at registration time, always replace the binary atomically (stage `.new` + `mv -f`) and run `sudo craft64 binfmt reload` (or `./tools/container/setup-binfmt.sh --disable-competing`) so the kernel refreshes the pinned inode. Then run `craft64 binfmt status` and restart any container still listed under `stale (deleted) interpreter processes`.
- **Release ISA packages (`release-rva23` vs `release-rva22`)**: `release-rva23` compiles static scalar code with `rv64gc_zba_zbb_zbs_zicond` only and probes vector/crypto extensions (`RVV`, `Zvbb`, `Zvbc`, `Zkn`) at runtime, so the same `craft64-static` binary runs safely on both SpacemiT K1 (`X60`) and K3 (`X100`). `--desktop` (`CRAFT64_DESKTOP=1`) is enabled by default.

## Cleanup

```sh
# Remove demo image and unused containers/images:
podman rmi -f craft64-demo-arm64:local 2>/dev/null || true
podman container prune -f

# Optional: unregister binfmt_misc when no longer needed:
./tools/container/setup-binfmt.sh --uninstall
```
