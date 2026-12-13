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
craft64-binfmt status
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

### 1. Alpine & Ubuntu Smoke Checks

```sh
docker run --rm --platform linux/arm64 alpine uname -m
# Expected output: aarch64

docker run --rm --platform linux/arm64 ubuntu:24.04 /bin/bash -lc '
	uname -m
	dpkg --print-architecture
'
```

### 2. Multi-Process & Build Workloads

```sh
docker run --rm --platform linux/arm64 --shm-size=512m ubuntu:24.04 /bin/bash -lc '
	apt-get update -qq
	apt-get install -y -qq --no-install-recommends python3
	python3 -c "import platform; print(platform.machine())"
'
```

### 3. Building ARM64 Images with `docker buildx`

Because `craft64-static` is registered at the kernel level with `POCF`, both the default `docker` driver and `docker-container` BuildKit builders execute ARM64 `RUN` instructions transparently:

```sh
tmpdir=$(mktemp -d)
cat > "$tmpdir/Dockerfile" <<'EOF'
FROM alpine:latest
RUN uname -m > /etc/built-arch && grep -qx aarch64 /etc/built-arch
CMD ["cat", "/etc/built-arch"]
EOF

docker buildx build --platform linux/arm64 --load -t craft64-demo-arm64:local "$tmpdir"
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

- **Competing `qemu-aarch64` installed by Docker packages or Buildx helpers**: Always check `craft64-binfmt status` after upgrading Docker or QEMU packages; disable competing handlers with `./tools/container/setup-binfmt.sh --disable-competing`.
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
