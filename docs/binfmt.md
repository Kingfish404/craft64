# Linux `binfmt_misc` integration

`craft64` acts directly as a Linux `binfmt_misc` interpreter so little-endian AArch64 ELF executables (`ET_EXEC` and PIE `ET_DYN`, `e_machine = 0x00b7`) run transparently on RV64 Linux hosts and inside AArch64 chroots or OCI containers.

## Kernel auxiliary vector handling

When the Linux kernel invokes `craft64` (or `craft64-static`) via `binfmt_misc`, the launcher inspects the process auxiliary vector before CLI parsing:

- **`P` (`preserve-argv0`, `AT_FLAGS & 1`)**: skips launcher option parsing for `argv[1..]`, opens the host ELF at `argv[1]` and forwards `argv[2..]` as guest `argv[0..]` so multicall binaries (`busybox`, login shells, `git`) observe their original `argv[0]`.
- **`O` (`open-binary`, `AT_EXECFD`)**: duplicates and rewinds the kernel-supplied executable descriptor directly inside `c64_loader_prepare`, supporting execute-only (`0111`) binaries and chroots without `/proc`, then closes the inherited descriptor before guest execution.
- **`C` (`credentials`)**: lets the kernel apply binary credentials and ownership rules safely alongside `O`.
- **`F` (`fix-binary`)**: keeps the interpreter pinned in the kernel across mount namespaces. Host registrations default to dynamic `/usr/bin/craft64` so host-library and GPU thunks remain active; use `/usr/bin/craft64-static` when running inside foreign-architecture `chroot`, Docker, Podman or `systemd-nspawn` containers without RV64 libc.

When neither `--rootfs` nor `CRAFT64_ROOTFS` is set, the launcher automatically searches `/` first when invoked via `binfmt_misc`, then `../share/craft64/rootfs`, `../rootfs`, `$XDG_DATA_HOME/craft64/rootfs`, `$HOME/.local/share/craft64/rootfs`, `$HOME/Applications/desktop-rootfs`, `/usr/share/craft64/rootfs`, `/usr/local/share/craft64/rootfs`, `/usr/aarch64-linux-gnu` and `/` for a valid AArch64 `ET_DYN` interpreter matching the binary's ABI (`lib/ld-linux-aarch64.so.1`, `lib/ld-musl-aarch64.so.1`, or resolved host `PT_INTERP` symlinks such as Homebrew's `$PREFIX/lib/ld.so -> /lib/ld-linux-aarch64.so.1` in desktop mode, while verifying a valid AArch64 system loader whenever `/` or a standalone host loader is used). [CLI parser](../src/cli/options.c) / [Rootfs discovery](../src/cli/paths.c)

## Registration files and management CLI

The repository ships ready-to-install drop-ins for both `systemd-binfmt(8)` and Debian `binfmt-support`, plus the built-in `binfmt` subcommand in `craft64` and container setup runbooks. [systemd drop-in](../packaging/binfmt/craft64-aarch64.conf) / [Debian binfmt descriptor](../packaging/binfmt/craft64-aarch64.binfmt) / [Built-in subcommand](../src/cli/binfmt_cmd.c) / [Container runbooks](../app/container/README.md)

```sh
build/host/craft64 binfmt print --interpreter /usr/bin/craft64 --flags POCF
build/host/craft64 binfmt print --static --interpreter /usr/bin/craft64-static --flags POCF
build/host/craft64 binfmt print --darwin --interpreter /usr/bin/craft64 --flags POCF
```

### Installing on an RV64 Linux system

1. **Debian / Ubuntu (`.deb`)**: install `craft64_<version>_riscv64.deb` (RV64GC) or `craft64-rva23_<version>_riscv64.deb` (RVA23+RVV 1.0). The package installs `/usr/bin/craft64` (including built-in `binfmt` and `shell` subcommands), `/usr/bin/craft64-static`, `/usr/bin/craft64-compiler-worker`, `/usr/libexec/craft64/craft64-app`, `/usr/share/craft64/rootfs`, `/usr/share/craft64/app-schema.json`, shell completions, `/usr/lib/binfmt.d/craft64-aarch64.conf` and `/usr/share/binfmts/craft64-aarch64`, and refreshes `binfmt_misc` in `postinst`.
2. **Offline `.tar.gz` kit**: unpack the release tarball, verify `SHA256SUMS`, then run staged or system installation (`sudo` with the kit's `install` and `install-binfmt` targets).
3. **Container-ready static registration (rootless Podman, Docker, `systemd-nspawn`, `chroot`, Distrobox)**: use `tools/container/setup-binfmt.sh` (or `--static` on the built-in `binfmt` subcommand) to register `craft64-static` with `POCF` so foreign-architecture containers run with zero emulator files inside the image, and verify container readiness strictly with `binfmt status --container` (checks global `enabled`, entry `enabled`, `F` flag, and static linkage with no `PT_INTERP`). [Container setup guide](../app/container/README.md)
4. **Optional ARM64 Mach-O registration**: pass `--darwin` (registers `craft64-macho-arm64` matching `\xcf\xfa\xed\xfe\x0c\x00\x00\x01` with full 8-byte mask) or `--all` (both AArch64 ELF and ARM64 Mach-O).
5. **Manual registration or inspection** via the built-in `binfmt` subcommand:

<!-- no-run -->
```text
sudo craft64 binfmt register --interpreter /usr/bin/craft64 --flags POCF --systemd
sudo craft64 binfmt register --static --interpreter /usr/bin/craft64-static --flags POCF --systemd --disable-competing
sudo craft64 binfmt register --all --interpreter /usr/bin/craft64 --flags POCF --systemd
sudo craft64 binfmt reload
craft64 binfmt status
craft64 binfmt status --container
craft64 binfmt verify /path/to/aarch64-binary
sudo craft64 binfmt unregister --all --systemd
```

If another handler such as `qemu-aarch64` is already enabled for AArch64 ELFs, `binfmt status` prints a warning to stderr; `binfmt register --systemd` installs `/etc/binfmt.d/zz-craft64-aarch64.conf` so `systemd-binfmt` registers CRaft64 after `/usr/lib/binfmt.d/qemu-aarch64.conf` across reboots (Linux `binfmt_misc` matches LIFO), or disable the competing entry before relying on transparent dispatch.

## Fail-closed 20-byte mask and readback verification

Linux `fs/binfmt_misc.c` decodes the `magic` and `mask` fields with C-string hex unescaping (`string_unescape_inplace`) and accepts an entry whenever both decoded lengths are equal. If a shell or script accidentally unescapes `\x00` into a raw NUL byte before writing `/proc/sys/fs/binfmt_misc/register` (for example via `zsh` built-in `echo`, `bash` `echo -e`, or `printf "$line"`), a mask that also has `\x00` at byte 7 (`EI_OSABI`) truncates at the exact same offset as `magic` (7 bytes, `7f454c46020101` / `ffffffffffffff`), dropping `e_machine` (`0x00b7`) and hijacking native RV64 ELF64 executables.

To prevent this permanently:

- **NUL-free 20-byte mask**: `ELF_MASK` uses `\xfc` at byte 7 (`EI_OSABI`), which matches both SYSV (`0x00`) and GNU/Linux (`0x03`) AArch64 ELFs while containing zero `\x00` bytes. If any external command unescapes `\x00`, `magic` truncates to 7 bytes while `mask` stays 20 bytes, so the kernel rejects registration with `-EINVAL`.
- **Automatic readback and rollback**: `binfmt register` / `reload` and the `.deb` `postinst` hook immediately read back `/proc/sys/fs/binfmt_misc/craft64-aarch64` to verify `offset 0`, the exact 20-byte AArch64 `magic`, and the exact 20-byte `mask`. Any mismatch triggers an immediate `-1` unregister rollback and aborts before installing a systemd drop-in.
- **Strict status auditing**: `binfmt status` (and `status --container`) validates `offset`, `magic`, and `mask` on every check and fails loudly if an entry is truncated or targets the wrong architecture. Always register via the built-in `binfmt register` subcommand or `systemd-binfmt` rather than ad-hoc shell `echo` / `printf` redirection.
