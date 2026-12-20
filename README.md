# CRaft64

**CRaft64** is an AArch64 userspace compatibility runtime for little-endian RV64 Linux, written in zero-dependency C23. It executes AArch64 ELF64 binaries (`ET_EXEC` / PIE `ET_DYN`) via an RV64/RVV 1.0 JIT (or a portable interpreter on development hosts), shipping as a CLI launcher, static `binfmt_misc` interpreter, out-of-process compiler worker, and embeddable library (`libcraft64.a`).

Unlike `x86-64 -> RV64` translators such as Box64 or felix86, CRaft64 translates **AArch64 to RV64 (`arm2rv`)** - aligning ARMv8 and RVWMO weak memory ordering (no x86 TSO penalty), mapping 128-bit NEON directly to RVV 1.0, and avoiding 32-bit x86 legacy while supporting nested `FEX-Emu` for x86-64 games.

![CRaft64 running ARM64 Steam on RV64 Linux](docs/assets/desktop-steam.png)

## Capabilities

| Area | Highlights |
| --- | --- |
| Guest ISA | AArch64 scalar, FP, NEON, barriers, LSE atomics, and ARMv8.2-9.0 extensions: `LRCPC`, `JSCVT`, `DotProd`, `FlagM`/`FlagM2`, `CRC32`, `SB`, Crypto, PAC, SVE/SVE2 |
| Host targets | Little-endian RV64 **Linux 6.6+** across RV64GC, RVA22, and RVA23 with runtime Zba/Zbb/Zbs/Zicond and RVV 1.0 `VLEN=128..16384`; portable interpreter on x86-64 Linux |
| JIT & memory | Superblock chaining, dynamic code cache with arena GC, shared `/dev/shm` and AOT caching, Direct-VA with precise fault recovery, W^X code publication |
| Linux & GPU | Full Linux compatibility by default: threads, `fork`/`exec`, IPC, host `libc`/`libm`/`vDSO`/compression/crypto/`libpixman` thunks, Host EGL/GLES3/Vulkan thunks, Mesa `virpipe` passthrough |
| Verified apps | ARM64 Steam with `FEX-Emu` games, Obsidian, EasyEDA Pro, DOOM, Vice, WPS Office, Feishu, DingTalk, Linux QQ, WeChat, Herdr CLI, Lua, LZ4, xxHash, SQLite, C++17, CoreMark, Embench |
| Distribution | `binfmt_misc`, Debian `.deb` packages, offline `.tar.gz` kits |

## Performance

Measured on **SpacemiT K3**, **SiFive Premier P550**, and **UltraRISC UR-CP100**:

| Workload | K3 | P550 | UR-CP100 | vs QEMU | % Native |
| --- | ---: | ---: | ---: | ---: | ---: |
| CoreMark (iter/s, higher is better) | **10,304.45** | **8,514.59** | **7,965.82** | **4.17x** | **75.0% / 77.0% / 71.3%** |
| Embench-IoT (ms, lower is better) | **95.85** | **135.82** | **129.22** | **4.77x** | **65.5% / 61.4% / 52.4%** |
| UnixBench 1C (index, higher is better) | **433.6 / 334.5** | **259.0 / 201.6** | **374.4 / 294.5** | **2.64x** | **58.3% / 52.1% / 52.3%** |

Notes:
- Platforms: K3 is 8x `X100` at 2.4 GHz with RVA23 + RVV 1.0 `VLEN=256`; P550 is 4-core scalar `rv64gc_zba_zbb` without RVV on `Sv48`; UR-CP100 is 8-core scalar RVA22 without RVV on `Sv48`.
- Higher is better for `vs QEMU` (speedup over `qemu-aarch64` on K3; P550 CoreMark is **4.51x** QEMU) and `% Native` (K3 / P550 / UR-CP100 against native RV64 on each board). `UnixBench 1C` reports `Common Binary Index / Binary Index` with `vs QEMU` and `% Native` on Common9.
- Full 5-engine cross-translator tables, K1 data, NEON/RVV, multi-thread compute, IPC, syscalls and host thunks, hardware GPU, desktop apps, and PMU profiles: [Release benchmarks](docs/testing/benchmarks.md).

## Quick Start

On RV64 Linux, install the `.deb` package matching your ISA tier (`craft64` for RV64GC, `craft64-rva22` for K1/P550, or `craft64-rva23` for K3; see [binfmt guide](docs/binfmt.md) / [offline kits](docs/testing/rv64-kit.md)):

<!-- no-run -->
```text
sha256sum --strict -c SHA256SUMS --ignore-missing
sudo apt install ./craft64_<version>_riscv64.deb
craft64 binfmt status
```

From source on Linux, build the host tools and run a dynamic AArch64 fixture ([build prerequisites](docs/build.md)):

```sh
make all fixtures
build/host/craft64 --version
build/host/craft64 --engine interp --rootfs build/cross/aarch64-rootfs -- build/cross/aarch64-linux/hello-stdio
```

On RV64 Linux, run a cold AOT build followed by a cached hit:

<!-- run: rv64 -->
```sh
cache=$(mktemp -d)
trap 'rm -rf "$cache"' EXIT
craft64 --engine jit --jit-pretranslate aot --artifact-cache "$cache" --loader-timing -- build/cross/aarch64-linux/hello
craft64 --engine jit --jit-pretranslate aot --artifact-cache "$cache" --loader-repeat 3 --loader-timing -- build/cross/aarch64-linux/hello
```

CLI syntax: `craft64 [OPTIONS] [--] PROGRAM [ARG ...]`. Full Linux compatibility is enabled by default; pass `--sandbox` for isolated single-task runs. See [CLI and environment](docs/cli.md) for all flags and `CRAFT64_*` variables.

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
     guest context            `-- host thunks --> libc, libm, vDSO, compression,
                                                  crypto, pixman, EGL/GLES3/Vulkan
```

See [Architecture](docs/architecture.md) for module boundaries, JIT/memory internals, and embedding `libcraft64.a`, and [Desktop mode and GPU acceleration](docs/desktop-gpu.md) for GPU acceleration routes.

## Documentation

| Guide | Scope |
| --- | --- |
| [Build, test targets & packaging](docs/build.md) | Toolchains, Make verification targets, and `.deb` / `.tar.gz` packaging |
| [CLI and environment](docs/cli.md) | Launcher options, `CRAFT64_*` variables, exit codes |
| [Desktop mode and GPU acceleration](docs/desktop-gpu.md) | Linux desktop compatibility, Host EGL/GLES3/Vulkan thunks, Mesa `virpipe` passthrough |
| [Desktop application runbooks](app/README.md) | Setup guides for Steam, Obsidian, EasyEDA Pro, WPS Office, Feishu, DingTalk, Linux QQ, WeChat, and Herdr CLI |
| [Architecture](docs/architecture.md) / [Documentation index](docs/README.md) | Internal pipeline, C library API, ABI/IPC/fault specs, capability ledgers |
| [Linux `binfmt_misc`](docs/binfmt.md) / [Benchmarks](docs/testing/benchmarks.md) | Transparent `POCF` execution, 5-engine benchmarks, hardware PMU profiles |
| [Contributing](CONTRIBUTING.md) / [Security policy](SECURITY.md) | Coding conventions, commit/PR workflow, CI gates, vulnerability disclosure |

## Security and License

CRaft64 is a compatibility runtime, not a security sandbox - untrusted guests must run inside an OS isolation boundary ([Memory and faults](docs/specs/memory-faults.md) / [Security policy](SECURITY.md)). Licensed under the [MIT License](LICENSE).

## Citation

Exact release versions and citation metadata are maintained in [CITATION.cff](CITATION.cff):

```bibtex
@software{jin2026craft64,
  author       = {Jin, Yu},
  title        = {{CRaft64}: An {AArch64} {Linux} Userspace Compatibility Runtime for {RV64} {Linux}},
  year         = {2026},
  publisher    = {GitHub},
  url          = {https://github.com/Kingfish404/craft64}
}
```

## Acknowledgements

- **Compute & Server Infrastructure**: Thanks to the [**THU Hardware Architecture & Security Lab (THU-HAS Lab)**](https://www.thu-haslab.org/) for providing server and computing infrastructure support for development and testing.
- **Hardware & Cloud Resources**: Thanks to **SpacemiT (进迭时空)** and the **RISC-V Ecological Application Innovation Center (RISC-V生态应用创新中心)** for providing RISC-V cloud computing instances (**two K1 instances** and **one K3 instance**) via [gdriscv.com](https://gdriscv.com/#/).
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

