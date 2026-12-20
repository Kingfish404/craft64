# Docker Engine & Buildx (`--platform linux/arm64`)

## Environment Summary

| Field | Value |
| --- | --- |
| Container engine | Docker Engine (`dockerd` or rootless Docker) + `docker buildx` |
| Target platform | `--platform linux/arm64` |
| `binfmt_misc` interpreter | `/usr/local/bin/craft64-static` or `/usr/bin/craft64-static` (`flags=POCF`) |
| Emulator inside container | **None** (unmodified upstream ARM64 OCI images) |
| Provisioning helper | `tools/container/setup-binfmt.sh` & `tools/container/verify-containers.sh` |

## Prerequisites on the RV64 Host

1. **Register `craft64-static` in `binfmt_misc`** (see [README.md](README.md)):

```sh
./tools/container/setup-binfmt.sh --disable-competing
craft64 binfmt status
```

2. **Verify Docker Engine & Buildx**:

```sh
docker --version
docker info --format '{{.Architecture}} {{.ServerVersion}}'
docker buildx version
```

> [!WARNING]
> **Do NOT run `docker run --privileged tonistiigi/binfmt --install arm64`** (or `multiarch/qemu-user-static`). Those containers overwrite `/proc/sys/fs/binfmt_misc` with `qemu-aarch64`, bypassing `craft64-static`. If another tool overwrote `binfmt_misc`, restore CRaft64 with:
> ```sh
> ./tools/container/setup-binfmt.sh --disable-competing
> ```

## Running Unmodified ARM64 Containers

### 1. Unified `craft64 shell container` (Docker & `nerdctl`)

Once `craft64-static` is registered, `craft64 shell container` automatically uses `docker` (or `nerdctl`) when installed, or you can select it explicitly with `--backend docker` (or `CRAFT64_CONTAINER_BACKEND=docker`):

```sh
# Ephemeral Alpine ARM64 shell or one-shot command via Docker:
craft64 shell container --backend docker --image alpine:latest -- uname -m

# Attach to an existing named Docker container (starts it if stopped):
docker run -d --name craft64-arm64 --platform linux/arm64 ubuntu:24.04 sleep infinity
craft64 shell container --backend docker --name craft64-arm64 -- dpkg --print-architecture
```

### 2. Alpine & Ubuntu Smoke Checks

```sh
docker run --rm --platform linux/arm64 alpine uname -m
# Expected output: aarch64

docker run --rm --platform linux/arm64 ubuntu:24.04 /bin/bash -lc '
	uname -m
	dpkg --print-architecture
'
```

### 3. Multi-Process, Compose & Persistent SHM Cache

```sh
docker run --rm --platform linux/arm64 --shm-size=512m ubuntu:24.04 /bin/bash -lc '
	apt-get update -qq
	apt-get install -y -qq --no-install-recommends python3
	python3 -c "import platform; print(platform.machine())"
'
```

To reuse CRaft64's shared translation cache across repeated `docker run` invocations (Strategy B in [README.md](README.md)), bind-mount a host directory into `/dev/shm/craft64-0`:

```sh
mkdir -p -m 700 /dev/shm/craft64-containers
docker run --rm --platform linux/arm64 \
	-v /dev/shm/craft64-containers:/dev/shm/craft64-0:rw \
	ubuntu:24.04 uname -m
```

In `compose.yaml` (`docker compose`), set `platform: linux/arm64` per service so ARM64 and native RV64 services can coexist in the same stack:

```yaml
services:
  arm64-tool:
    image: ubuntu:24.04
    platform: linux/arm64
    shm_size: 256m
    command: ["uname", "-m"]
```

### 4. Building ARM64 Images with `docker buildx` or `docker build`

Because `craft64-static` is registered at the kernel level with `POCF`, both `docker buildx` (default `docker` driver or `docker-container` BuildKit builder) and classic `docker build --platform linux/arm64` execute ARM64 `RUN` instructions transparently:

```sh
tmpdir=$(mktemp -d)
cat > "$tmpdir/Dockerfile" <<'EOF'
FROM alpine:latest
RUN uname -m > /etc/built-arch && grep -qx aarch64 /etc/built-arch
CMD ["cat", "/etc/built-arch"]
EOF

if docker buildx version >/dev/null 2>&1; then
	docker buildx build --platform linux/arm64 --load -t craft64-demo-arm64:local "$tmpdir"
else
	docker build --platform linux/arm64 -t craft64-demo-arm64:local "$tmpdir"
fi
docker run --rm --platform linux/arm64 craft64-demo-arm64:local
rm -rf "$tmpdir"
```

## Rootless Docker Notes

Rootless Docker (`dockerd-rootless.sh`) runs inside an unprivileged user namespace while still inheriting the host kernel's `binfmt_misc` table. Because `craft64-static` is registered with the `F` (`fix-binary`) flag, rootless Docker executes ARM64 containers with no extra privileges and no emulator files inside the container.

## Automated Verification

```sh
./tools/container/verify-containers.sh --engine docker --images alpine,ubuntu:24.04 --build
```

## Known Pitfalls

- **Competing `qemu-aarch64` installed by Docker packages or Buildx helpers**: Always check `craft64 binfmt status` after upgrading Docker or QEMU packages; disable competing handlers with `./tools/container/setup-binfmt.sh --disable-competing`.
- **Docker daemon seccomp profile**: Default Docker seccomp profiles on older RV64 distributions may lack `riscv_flush_icache` or `memfd_create`. Test with `--security-opt seccomp=unconfined` if a container exits with `EPERM`/`SIGSYS`, then add the missing syscall to a custom `--security-opt seccomp=/path/to/profile.json`.
- **`DOCKER_DEFAULT_PLATFORM`**: Avoid exporting `DOCKER_DEFAULT_PLATFORM=linux/arm64` globally in your login shell if you also run native RV64 containers; pass `--platform linux/arm64` per command instead.
- **Large `/dev/shm`**: Pass `--shm-size=512m` for heavy multi-process builds so `craft64-static`'s shared translation cache is not constrained by Docker's 64 MiB default.

## Cleanup

```sh
docker rmi -f craft64-demo-arm64:local 2>/dev/null || true
docker container prune -f

# Optional: unregister binfmt_misc when no longer needed:
./tools/container/setup-binfmt.sh --uninstall
```
