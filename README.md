# CRaft64

**CRaft64** is an AArch64 userspace compatibility runtime for little-endian RV64 Linux (written in C23). It runs AArch64 ELF64 executables (`ET_EXEC` / PIE `ET_DYN`) on little-endian RV64 Linux via an RV64/RVV 1.0 JIT (or a portable interpreter on development hosts), shipping as a CLI launcher, static `binfmt_misc` interpreter, out-of-process compiler worker, and embeddable library (`libcraft64.a`).

Unlike `x86-64 -> RV64` translators such as Box64 or felix86, CRaft64 translates **AArch64 to RV64 (`arm2rv`)** - matching ARMv8/RVWMO weak memory ordering (no x86 TSO penalty), lowering 128-bit NEON directly to RVV 1.0, and avoiding 32-bit x86 legacy while supporting nested `FEX-Emu` for x86-64 games.

![CRaft64 running ARM64 Steam on RV64 Linux](docs/assets/desktop-steam.png)

## Capabilities

| Area | Highlights |
| --- | --- |
| Guest ISA | AArch64 scalar, FP, NEON, barriers, LSE atomics, ARMv8.2-9.0 (`LRCPC`, `JSCVT`, `DotProd`, `FlagM`/`FlagM2`, `CRC32`, `SB`, Crypto, PAC, SVE/SVE2) - **73** scalar IDs, **366** helpers, **1,358** oracle observations |
| Host targets | RV64GC/LP64D (e.g. C920, JH7110), RVA22 (e.g. K1, P550), and RVA23 (e.g. K3) with runtime Zba/Zbb/Zbs/Zicond and RVV 1.0 (`VLEN=128/256`); portable interpreter on x86-64 Linux |
| JIT & memory | Superblock chaining, dynamic `512->16K` block cache, O(1) lazy `execve` slab rebind, 64K chain table, Probation-CLOCK arena GC, lock-free `/dev/shm` cross-process cache, 32 GiB Direct-VA + 4,096-entry `hi_tlb`, W^X slabs, parallel AOT |
| Desktop & GPU | Full Linux compatibility by default (`--desktop`; `--sandbox` for isolated single-task mode): threads/fork/exec/IPC/epoll/futex, native host thunks (`libc`, `libm`, `vDSO`, `libz`, `libzstd`, `liblz4`, `libbrotli`, `liblzma`, `libbz2`, `libwebp`, `libxxhash`, `libcrypto`, `libpixman`), Host EGL/GLES3/Vulkan thunks (**495** symbols), Mesa `virpipe` passthrough |
| Verified apps | ARM64 Steam (+ Stardew Valley via `FEX-Emu`), Obsidian, EasyEDA Pro, DOOM, Vice, WPS Office, Feishu, DingTalk, Linux QQ, WeChat, Herdr CLI, Lua, LZ4, xxHash, SQLite, C++17, CoreMark, Embench |
| Distribution | `binfmt_misc` (`POCF`), Debian `.deb` (`craft64`, `craft64-rva22`, `craft64-rva23`), offline `.tar.gz` kits |

## Performance

Measured with native PGO+LTO builds on **SpacemiT K3** (8x X100 @ 2.4 GHz, RVA23 + RVV 1.0 `VLEN=256`) and **SpacemiT K1** (8x X60 @ 1.6 GHz, RVA22 + Zicond + RVV 1.0 `VLEN=256`):

| Workload | K3 (`X100`) | K1 (`X60`) | vs Native | vs QEMU / Box64 / Felix86 |
| --- | ---: | ---: | ---: | --- |
| CoreMark (2K, iter/s) | **10,304.45** | **3,577.70** | **75.0% / 63.9%** | **4.17-4.23x** QEMU / **1.02-1.16x** box64 / **1.36-1.51x** felix86 |
| Embench `GSF=100` (19, reused) | **95.85 ms** | **302.84 ms** | **65.5% / 55.5%** | **4.25-4.77x** QEMU / **1.02-1.07x** box64 / **1.52-1.68x** felix86 |
| NEON `guest-steady` (1.31M ops) | **150.18 ms** | **295.07 ms** | **55.3% / 64.8%** | **10.17x** (K3) / **13.31x** (K1) QEMU |
| 8T compute (`--desktop`) | **3,555.55 Mop/s** | **491.27 Mop/s** | **90.6% / 97.4%** | **1.74-2.14x** QEMU / **1.10-1.16x** box64 / **1.16-1.32x** felix86 |
| IPC `pipe2`+`fork` / `fork`+`exec` | **341.9 MiB/s / 51.9 op/s** | **133.6 MiB/s / 18.5 op/s** | **79.1% / 73.5%** pipe | **1.01-1.62x** box64 pipe / **1.05x** box64 / **3.22x** felix86 K3 exec |
| Syscalls & thunks (`sysperf` 15) | **1,051.98 ms** | **5,896.19 ms** | **100.3% / 93.9%** | **20.4-34.9x** QEMU / **1.42-1.61x** felix86 / **0.99-1.00x** box64 |
| Hardware GPU (`800x600x200` tris) | **111.0** (thunk) / **79.8** (`virpipe`) FPS | - | **94.9%** native `virpipe` | **405x** vs `llvmpipe` / live EasyEDA WebGL (`-37.6%` RSS) |

CRaft64 and QEMU run identical AArch64 ELFs, while `box64` and `felix86` run x86-64 ELFs compiled from the same upstream sources. Full 5-engine tables (`craft64`, QEMU, `box64`, `felix86`, native RV64/RVV) and PMU profiles: [Release benchmarks](docs/testing/benchmarks.md).

## Quick Start

On RV64 Linux, install `craft64_<version>_riscv64.deb` (RV64GC universal), `craft64-rva22_<version>_riscv64.deb` (RVA22, e.g. K1/P550), or `craft64-rva23_<version>_riscv64.deb` (RVA23, e.g. K3) for `craft64`, `craft64-static`, `craft64-compiler-worker`, `craft64-binfmt`, bundled `/usr/share/craft64/rootfs`, and `libcraft64.a` ([binfmt guide](docs/binfmt.md) / [offline kits](docs/testing/rv64-kit.md)):

```text
sha256sum --strict -c SHA256SUMS --ignore-missing
sudo apt install ./craft64_<version>_riscv64.deb
craft64-binfmt status
```

From source on Linux, build the host tools and run a dynamic AArch64 fixture ([build prerequisites](docs/build.md)):

```sh
make all fixtures
build/host/craft64 --version
build/host/craft64 --engine interp --rootfs build/cross/aarch64-rootfs -- build/cross/aarch64-linux/hello-stdio
```

On RV64 Linux, exercise a cold parallel AOT build followed by a cached index hit:

<!-- run: rv64 -->
```sh
cache=$(mktemp -d)
trap 'rm -rf "$cache"' EXIT
craft64 --engine jit --jit-pretranslate aot --artifact-cache "$cache" --loader-timing -- build/cross/aarch64-linux/hello
craft64 --engine jit --jit-pretranslate aot --artifact-cache "$cache" --loader-repeat 3 --loader-timing -- build/cross/aarch64-linux/hello
```

CLI syntax: `craft64 [OPTIONS] [--] PROGRAM [ARG ...]`. Full Linux desktop compatibility mode (`--desktop`) is enabled by default on Linux; pass `--sandbox` for isolated single-task deterministic mode, and see [CLI and environment](docs/cli.md) for all flags and `CRAFT64_*` variables.

## Architecture

```text
AArch64 ELF + guest rootfs
          |
     loader template ---- frozen instruction words ---> local pool or worker
          |                                                   |
     fresh guest VM <---- validate source + publish RX ---- artifact / AOT index
          |
     interpreter or RV64 JIT ---- SVC ---- Linux user-mode services (VFS, IPC, futex)
          |                  \
     guest context            `-- host thunks --> libc, libm, vDSO, libz, libzstd,
                                                  libcrypto, libpixman, EGL/GLES3/Vulkan
```

See [Architecture](docs/architecture.md) for module ownership, W^X publication, Direct-VA, Probation-CLOCK GC, and embedding `libcraft64.a`, and [Desktop mode and GPU acceleration](docs/desktop-gpu.md) for Route 1 (EGL/GLES3/Vulkan thunks) and Route 2 (Mesa `virpipe` / `craft64-virgl-server`).

## Documentation

| Guide | Scope |
| --- | --- |
| [Build, test targets & packaging](docs/build.md) | Toolchains, all Make verification gates (`check`, `sanitize`, `tsan`, `rv64-test`, `doc-check`), PGO, `.deb` / `.tar.gz` |
| [CLI and environment](docs/cli.md) | Launcher options, `CRAFT64_*` variables, exit codes |
| [Desktop mode and GPU acceleration](docs/desktop-gpu.md) | `--desktop`, Host EGL/GLES3/Vulkan thunks, Mesa `virpipe` passthrough |
| [Desktop application runbooks](app/README.md) | Step-by-step setup for Steam, Obsidian, EasyEDA Pro, WPS Office, Feishu, DingTalk, Linux QQ, WeChat, and Herdr CLI |
| [Architecture](docs/architecture.md) / [Documentation index](docs/README.md) | Internal pipeline, C library API, ABI/IPC/fault specs, capability ledgers |
| [Linux `binfmt_misc`](docs/binfmt.md) / [Benchmarks](docs/testing/benchmarks.md) | Transparent `POCF` execution, 5-engine benchmark tables, hardware PMU profiles |
| [Contributing](CONTRIBUTING.md) / [Security policy](SECURITY.md) | Coding & safety invariants, commit/PR workflow, CI gates, vulnerability disclosure |

## Security and License

CRaft64 is a compatibility runtime, not a security sandbox - untrusted guests must run inside an OS isolation boundary ([Memory and faults](docs/specs/memory-faults.md) / [Security policy](SECURITY.md)). Licensed under the [MIT License](LICENSE).

## Citation

```bibtex
@software{jin2026craft64,
  author       = {Jin, Yu},
  title        = {{CRaft64}: An {AArch64} {Linux} Userspace Compatibility Runtime for {RV64} {Linux}},
  year         = {2026},
  version      = {0.4.0},
  publisher    = {GitHub},
  url          = {https://github.com/Kingfish404/craft64}
}
```

## Acknowledgements

- **Compute & Server Infrastructure**: Thanks to the [**THU Hardware Architecture & Security Lab (THU-HAS Lab)**](https://www.thu-haslab.org/) for providing server and computing infrastructure support for development and testing.
- **Hardware & Cloud Resources**: Thanks to **SpacemiT (进迭时空)** and the **RISC-V Ecological Application Innovation Center (RISC-V生态应用创新中心)** for providing RISC-V cloud computing instances (**two SpacemiT K1 instances**) via [gdriscv.com](https://gdriscv.com/#/).
- **Open-Source Ecosystem & Related Projects**: Thanks to the open-source communities behind **QEMU** (cross-architecture execution oracle), **Box64**, **felix86**, **FEX-Emu** (enabling nested x86-64 desktop/game workloads), and **Mesa (`virpipe`) / `virglrenderer`** (host GPU command-stream virtualization).

## References

CRaft64's JIT, memory model, and runtime optimizations draw on the following research papers and foundational systems:

- Bala, V., Duesterwald, E., & Banerjia, S. (2000). Dynamo: A transparent dynamic optimization system. In *Proceedings of the ACM SIGPLAN 2000 Conference on Programming Language Design and Implementation (PLDI '00)* (pp. 1-12). Association for Computing Machinery. https://doi.org/10.1145/349299.349303
- Bellard, F. (2005). QEMU, a fast and portable dynamic translator. In *Proceedings of the FREENIX Track: 2005 USENIX Annual Technical Conference (USENIX ATC '05)* (pp. 41-46). USENIX Association. https://www.usenix.org/conference/2005-usenix-annual-technical-conference/qemu-fast-and-portable-dynamic-translator
- Clark, M., & Hoult, B. (2017). rv8: A high performance RISC-V to x86 binary translator. In *Proceedings of the First Workshop on Computer Architecture Research with RISC-V (CARRV 2017)*. https://carrv.github.io/2017/papers/clark-rv8-carrv2017.pdf
- Corbató, F. J. (1969). A paging experiment with the Multics system. In H. Feshbach & K. U. Ingard (Eds.), *In honor of Philip M. Morse* (pp. 217-228). MIT Press.
- d'Antras, A., Gorgovan, C., Garside, J., & Luján, M. (2016). Optimizing indirect branches in dynamic binary translators. *ACM Transactions on Architecture and Code Optimization*, *13*(1), Article 7, 1-25. https://doi.org/10.1145/2866573
- Engelke, A., & Schulz, M. (2020). Instrew: Leveraging LLVM for high performance dynamic binary instrumentation. In *Proceedings of the 16th ACM SIGPLAN/SIGOPS International Conference on Virtual Execution Environments (VEE '20)* (pp. 172-184). Association for Computing Machinery. https://doi.org/10.1145/3381052.3381319
- Hazelwood, K. M., & Smith, M. D. (2003). Generational cache management of code traces in dynamic optimization systems. In *Proceedings of the 36th Annual IEEE/ACM International Symposium on Microarchitecture (MICRO-36)* (pp. 169-179). IEEE Computer Society. https://doi.org/10.1109/MICRO.2003.1253193
- Hong, D.-Y., Hsu, C.-C., Yew, P.-C., Wu, J.-J., Hsu, W.-C., Liu, P., Wang, C.-M., & Chung, Y.-C. (2012). HQEMU: A multi-threaded and retargetable dynamic binary translator on multicores. In *Proceedings of the Tenth International Symposium on Code Generation and Optimization (CGO '12)* (pp. 104-113). Association for Computing Machinery. https://doi.org/10.1145/2259016.2259030
- Hwu, W.-M. W., Mahlke, S. A., Chen, W. Y., Chang, P. P., Warter, N. J., Bringmann, R. A., Ouellette, R. G., Hank, R. E., Kiyohara, T., Haab, G. E., Holm, J. G., & Lavery, D. M. (1993). The superblock: An effective technique for VLIW and superscalar compilation. *The Journal of Supercomputing*, *7*(1-2), 229-248. https://doi.org/10.1007/BF01205185
- Spink, T., Wagstaff, H., & Franke, B. (2016). Hardware-accelerated cross-architecture full-system virtualization. *ACM Transactions on Architecture and Code Optimization*, *13*(4), Article 36, 1-25. https://doi.org/10.1145/2996798

