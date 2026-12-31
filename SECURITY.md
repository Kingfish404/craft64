# Security Policy

## Security Model & Scope

**CRaft64 is a userspace compatibility runtime, not a security sandbox.**

Guest AArch64 programs run with the host process's OS credentials, filesystem access (subject to configured `--rootfs` / `--desktop` mappings), and IPC/GPU endpoints. Untrusted AArch64 binaries **must** be executed inside an operating-system isolation boundary (container, namespace/seccomp policy, or VM). See [Memory and faults](docs/specs/memory-faults.md) for the exact memory and fault boundary.

Security reports that are **in scope** include:

- **W^X enforcement bypasses** in JIT executable arena allocation or code publication (`src/core/host/linux/rx_mem.c`, `src/runtime/jit/install.c`).
- **Untrusted artifact / IPC validation flaws** allowing memory corruption, out-of-bounds execution, or host code execution when loading cached artifacts or communicating with `craft64-compiler-worker` (`src/compile/artifact/`, `src/compile/ipc/`, `src/compile/pool/`).
- **Privilege escalation or path-traversal flaws** in `craft64 binfmt`, Debian packaging scripts, or `install` / `uninstall` helpers (`src/cli/binfmt_cmd.c`, `packaging/`, `tools/cross/`).
- **Supply-chain or integrity verification bypasses** in archive checksums, provenance attestations, or pinned workload downloads (`SHA256SUMS` inside release archives, `tests/apps/sources.tsv`).

Bugs that simply allow an already-authorized guest program to access host resources permitted by `--desktop` or host OS permissions are outside the threat model unless they violate a documented runtime boundary.

## Supported Versions

| Version | Supported |
| --- | --- |
| `main` | Yes |
| Latest tagged release | Yes |
| Older releases | No |

Minimum supported host operating system: **Linux 6.6+** (required for RV64 `riscv_hwprobe`, `PR_RISCV_V_GET_CONTROL` / `PR_RISCV_V_SET_CONTROL` vector context management, `memfd`, `pidfd`, and `binfmt_misc` `POCF`).

## Reporting a Vulnerability

Please **do not** disclose security vulnerabilities in public GitHub issues or pull requests.

Instead, report vulnerabilities privately through either of the following channels:

1. **GitHub Private Vulnerability Reporting (preferred)**: Open a draft security advisory at `https://github.com/Kingfish404/craft64/security/advisories/new`.
2. **Email**: Send details to `lambda.jinyu@gmail.com` with `[CRaft64 Security]` in the subject line.

Please include:

- A clear description of the vulnerability and affected component/file.
- Minimal reproduction steps or proof-of-concept inputs (and target ISA tier / flags if relevant).
- Expected impact and any suggested remediation.

We aim to acknowledge reports promptly, coordinate a fix and regression test privately, and credit reporters in the release notes unless anonymity is requested.
