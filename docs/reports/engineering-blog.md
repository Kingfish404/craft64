# 在 RISC-V 上运行飞书、钉钉与 Steam：纯 C23 开发 ARM64->RV64 二进制翻译器的工程实践

> [!NOTE]
> **预览版（Work-in-Progress Preview）**：本文为未完成预览稿，内容与实验数据仍在持续完善中。下文描述的系统实现与实测结果均基于 CRaft64 提交 `28df74a`（`28df74a0df7da996b10ba818b12af88062276918`）。

**概要**：面向 RISC-V（RV64）Linux 桌面生态，CRaft64 没有沿袭主流的 `x86-64 -> RV64` 路径，而是采用约 5 万行零依赖 C23 开发了一套 `AArch64 -> RV64` 用户态动态二进制翻译器。在 SpacemiT K3 与 K1 两代实机平台上，CRaft64 达到 CoreMark 原生 **75.0%**、8 核并行计算 **90.6%-97.4%**、系统调用综合基准 **100.3%**、NEON 向量快于 QEMU **10-13x**，并成功运行 Steam（含嵌套 `FEX-Emu` 游戏）、WPS Office、立创 EDA 专业版、飞书、钉钉与微信。

本文从架构动机与核心设计出发，重点复盘在真实 RISC-V 硬件上定位并解决的 6 组典型系统问题、3 项违背直觉的性能实测结论，以及面向下一代 RISC-V 处理器的 5 项硬件演进建议。

---

## 一、为什么选择在 RISC-V 上翻译 ARM64？

谈到 Linux 跨架构兼容，行业关注点大多集中在 `x86-64 -> ARM64`（如 Rosetta 2、FEX-Emu、Box64）或 `x86-64 -> RISC-V`（如 Box64、felix86）。但面向 RISC-V 桌面工作负载，选择 **`AArch64 -> RV64`（`arm2rv`）** 在体系结构匹配度与软件生态两方面具备三项显著优势：

1. **弱内存序模型天然对齐，避免 x86 TSO 模拟开销**
   x86-64 承诺总存储顺序（TSO），在弱序架构（ARM64 / RISC-V）上严格维持 TSO 往往需要插入大量内存屏障，在高竞争多线程场景下开销显著。相反，**ARMv8 与 RVWMO 同属弱内存序模型**，AArch64 的 `LDAXR/STLXR`、`LDADDAL`、`DMB` 可以近乎一对一地映射至 RV64 的 `LR/SC`、`AMO` 与 `FENCE`。实测结果印证了这一点：在 K3 上运行 4 线程与 8 线程高竞争原子基准时，CRaft64 分别领先运行 x86 路径的 Box64 **2.17x** 与 **1.46x**。

2. **规整的 64 位 RISC 指令集对接，NEON 可直接映射至 RVV 1.0**
   AArch64 摒弃了变长编码、x87 浮点栈、段寄存器以及 32 位遗留 ABI，是规整的 32 位定长指令集，具备 31 个通用寄存器与 32 个 128 位 NEON 向量寄存器。现代 RISC-V（RVA22/RVA23 + RVV 1.0）同样提供 31 个通用寄存器与 32 个向量寄存器，两者在寄存器拓扑和执行模型上高度契合。

3. **覆盖主流 ARM64 商业桌面生态，并支持嵌套兼容 x86-64**
   随着 ARM64 Linux 桌面平台的普及，**飞书、钉钉、微信、WPS Office、立创 EDA 专业版**均已发布官方原生 Linux ARM64 安装包，Valve 也在持续推进 ARM64 Steam 客户端。同时，当 ARM64 用户态容器完整运行后，其内部可直接承载 `FEX-Emu` 以兼容纯 x86-64 游戏与工具链：

```text
  x86-64 游戏（《星露谷物语》）
         |  FEX-Emu 动态翻译
         v
  ARM64 用户态（Steam Linux Runtime）
         |  CRaft64 动态翻译
         v
  RV64 硬件（SpacemiT K3 + PowerVR GPU via virpipe）
```

通过这条双层翻译链路，我们在未修改的官方 Steam 客户端中正常启动了《星露谷物语》（Stardew Valley），并借助宿主机 GPU 命令流透传完成完整渲染。

---

## 二、5 万行零依赖 C23：CRaft64 的四项核心设计

通用翻译器（如 QEMU-user）为兼顾多架构可移植性，往往在中间表示、访存检查、条件码物化与系统库执行上采取保守策略，导致单核稳态性能通常停留在原生的 15%-20%。CRaft64 选择了面向 `arm2rv` 深度特化的轻量路线：**零外部运行时依赖（不依赖 LLVM 或 GLib），采用严格 C23 开发（核心代码 162 个文件、50,412 行）**。支撑其性能的核心架构可概括为四个子系统：

```mermaid
flowchart LR
    A["ARM64 机器码"] --> B["归一化解码 + SSA IR\n(死标志消除 / 常量折叠)"]
    B --> C["RV64/RVV JIT\n(14 寄存器胶囊 + Superblock)"]
    C --> D["W^X 双映射执行池\n(RW/RX memfd + Probation-CLOCK GC)"]
    E["Guest 内存访问"] --> F["Direct-VA 直连\n(低开销热路径 + SIGSEGV 精确恢复)"]
    G["热点 C 库 / 图形 API / Syscall"] --> H["Host 原生 Thunk\n(libc/libm/OpenSSL/EGL/virpipe)"]
    C -.-> F
    C -.-> H
```

### 1. 全局寄存器胶囊与延迟标志位合成
频繁在栈或上下文结构体中保存/恢复客体寄存器，是动态翻译器的主要开销来源之一。CRaft64 利用 RV64 的 31 个通用寄存器，定义了跨基本块保持稳定的**全局寄存器胶囊（Global Register Capsule）**：
- 将 14 个高频 ARM64 寄存器（`X0-X6`、`X19-X23`、`X30/LR` 与栈指针 `SP`）常驻于 RV64 物理寄存器，并在热循环或大基本块中按需动态借用最多 2 个扩展槽或置换未使用的冷槽，消除跨块边界的寄存器搬运；
- 对整数条件码（`NZCV`）采用延迟求值，仅在真正被条件分支或条件选择消费时才直接融合为单条 RV64 比较分支或 RVA23 `Zicond` 序列，被后续指令覆盖的死标志位在 IR 阶段直接消除；
- 面向热循环与函数调用构建**超级块（Superblock）**，静态跳转与 `BL`/`RET` 直接链接并配对硬件返回地址栈（RAS），使翻译代码获得接近原生的分支预测准确率。

### 2. Direct-VA：借助硬件页表替代软件访存检查
如果每条 `LDR`/`STR` 都需要查询软件 TLB 并核对页权限，访存密集型负载的性能会显著下降。

CRaft64 采用基于 Linux 虚拟内存机制的混合访存方案：**通过 `memfd` 将 Guest 低 35 位（`[0, 32 GiB)`）地址空间映射到宿主机的一段连续虚拟窗口（Direct-VA）**。在默认的零偏移（`exact`）模式下，配合编译期指针不越界证明（`pointer_proof`），热循环中的普通客体访存可直接退化为单条 `ld`/`sd`；即便需要运行时保护，也仅增加一条 `srli + bnez` 越界检查，无需软件权限位查找。

对于越界访问、缺页以及超过 1 TiB 的高虚拟地址空间（如 Electron/V8 指针压缩堆）：
- 超出 32 GiB 孔径的高地址访存通过每线程 **4,096 项 `hi_tlb`** 内联软件 TLB 加速，命中后直接访存；
- 真正的按需分页、写时复制（CoW）、自修改代码写入与权限违例全部交由 Linux 内核触发 `SIGSEGV`，由信号处理器通过有序故障表精确定位指令、还原客体寄存器与延迟条件码，再转入冷路径处理或向客体递送信号。

### 3. 严格 W^X 双映射与 Probation-CLOCK 代码缓存回收
为兼顾 Linux W^X 安全约束（禁止同时可写与可执行）与多进程 Electron 的高代码生成吞吐，CRaft64 将每个可执行代码池通过同一 `memfd` 映射为两个虚拟视图：`RW` 视图供编译器写入，`RX` 视图供 CPU 执行，发布时调用 Linux `__riscv_flush_icache` 完成跨核指令缓存同步，全程避免频繁调用 `mprotect()`。

面对多进程桌面应用的代码缓存压力，CRaft64 实现了 **Probation-CLOCK 回收器**：新代码池写满后封存为 `SEALED`；超过软上限时，CLOCK 指针将较旧的 `SEALED` 区域降级为试用状态（`PROBATION`），先解链外部跳转入口但保留机器码；若热循环再次命中该区域，可 $O(1)$ 晋升回 `SEALED` 免于重编译，仅连续 8 个 epoch 未被访问或存活率低于 25% 的冷区域才会被回收。

### 4. 原生宿主库 Thunk 与双路硬件 GPU 卸载
对于接口稳定、计算密集的基础库与图形栈，直接委派给宿主机原生实现是收益最高的加速路径：
- **基础库 Thunk**：动态拦截 `libc`、`libm`、`vDSO`、`zlib`、`zstd`、`OpenSSL` 与 `pixman` 的热点符号，直接转发至 RV64 宿主机原生库执行。这使得 15 项系统调用与库函数综合基准 `sysperf` 达到原生性能的 **100.3%**。
- **双路硬件 GPU 卸载**：在软件光栅化（`llvmpipe`）下，桌面 WebGL 与 3D 渲染极易占满全部 CPU 核心且帧率极低（`0.27 FPS`）。CRaft64 同时提供两条硬件加速路径：Route 1 直接将 ARM64 `libEGL`/`libGLESv2`/`libvulkan` 符号桥接至宿主机 GPU 驱动（在 K3 PowerVR GPU 上测得 **111.0 FPS**，较 `llvmpipe` 快 **405x**）；Route 2 通过 `virglrenderer` 建立跨进程 Unix Socket 渲染管道（`virpipe`），使 Electron WebGL 与双层翻译的 x86 游戏均可卸载至宿主机 GPU（ARM64 `virpipe` 达 **79.8 FPS**，为原生 `virpipe` 的 **94.9%**）。

---

## 三、SpacemiT K3 与 K1 实机基准评估

我们在两代量产 RISC-V 平台上，对 **CRaft64**、**Native RV64**、**QEMU-user（ARM64->RV64）**、**Box64（x86-64->RV64）** 与 **felix86（x86-64->RV64）** 进行了统一工作负载对比（全部启用结果校验，取三次有效试次中位数）：

- **SpacemiT K3**：8 核 X100 @ 2.4 GHz（RVA23 + RVV 256-bit，PowerVR BXM-4-64 GPU，32 GiB RAM，Linux 6.18.3）
- **SpacemiT K1**：8 核 X60 @ 1.6 GHz（RVA22 + Zicond + RVV 256-bit，16 GiB RAM，Linux 6.6）

| 测试项 | 平台 | CRaft64 | Native RV64 | QEMU-user | Box64 (x86) | felix86 (x86) | 对比结论 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **CoreMark** (iter/s ^) | K3 | **10,304** | 13,731 | 2,473 | 10,140 | 7,557 | 原生 **75.0%**，**4.17x** QEMU，**1.02x** Box64 |
| **CoreMark** (iter/s ^) | K1 | **3,578** | 5,597 | 846 | 3,092 | 2,368 | 原生 **63.9%**，**4.23x** QEMU，**1.16x** Box64 |
| **Embench 19 项几何均值** (ms v) | K3 | **95.85** | 62.76 | 457.55 | 102.22 | 160.67 | 原生 **65.5%**，**4.77x** QEMU，**1.07x** Box64 |
| **Embench 19 项几何均值** (ms v) | K1 | **302.84** | 167.93 | 1,286.26 | 309.41 | 458.85 | 原生 **55.5%**，**4.25x** QEMU，**1.02x** Box64 |
| **NEON 稳态向量** (ms v) | K3 | **150.18** | 83.01 | 1,526.81 | - | - | **10.17x** QEMU，原生 **55.3%** |
| **NEON 稳态向量** (ms v) | K1 | **295.07** | 191.13 | 3,926.45 | - | - | **13.31x** QEMU，原生 **64.8%** |
| **8 核并发计算** (Mop/s ^) | K3 | **3,556** | 3,925 | 1,665 | 3,076 | 2,690 | 原生 **90.6%**，**1.16x** Box64 |
| **8 核并发计算** (Mop/s ^) | K1 | **491.3** | 504.1 | 282.1 | 444.7 | 422.7 | 原生 **97.4%**（2 核达 **100.1%**） |
| **4 核强竞争原子** (Mop/s ^) | K3 | **13.16** | 15.68 | 5.68 | 6.07 | 10.41 | 弱序模型优势：**2.17x** Box64 |
| **15 项系统调用 `sysperf`** (ms v) | K3 | **1,052** | 1,055 | 36,737 | 1,044 | 1,690 | 原生 **100.3%**，**34.92x** QEMU（K1 亦略优于 Box64） |
| **`fork+execve` 吞吐** (op/s ^) | K3 | **51.87** | 885.61 | 12.97 | 49.37 | 16.09 | 较早期优化提升 **5.76x**，**1.05x** Box64 |

在真实桌面应用验证中，所有测试均覆盖完整的登录、界面渲染与日常交互：
- **Steam ARM64**（K3）：完整进入商店与游戏库，冷启 `70.2 s`；经缓存与内存优化后 10 进程总 PSS 从 `10.46 GiB` 降至 `3.46 GiB`（**-66.9%**），界面维持 `60 FPS`；并在内嵌 `FEX-Emu` 下启动运行《星露谷物语》。
- **WPS Office**（K3）：`8.96 s` 冷启动进入文档编辑界面，常驻内存 `1.87 GiB`，文本输入与滚动响应正常。
- **立创 EDA 专业版**（K3）：基于 ARM64 Electron 36，启用 WebGL 硬件加速后常驻内存下降 **37.6%**（至 `4.40 GiB`），同时补全 AArch64 `ADC`/`SBC` JIT 降级后将 BoringSSL TLS 握手提速 **17.8x**。
- **飞书与钉钉**（K3 与 K1 双平台）：除在 2.4 GHz K3 上稳定运行外，在 1.6 GHz 的 K1 上也完整走通了飞书登录后三栏工作区与实时会话渲染（8 进程零崩溃，整机剩余 `5.3 GiB` 可用内存）及钉钉主窗口交互。

---

## 四、真实硬件调试复盘：6 组典型系统问题

优化微基准主要考验指令生成与寄存器分配；而让飞书、钉钉、Steam 这类包含十余个子进程、定制 Chromium 内核与风控 SDK 的大型商业应用稳定运行，则集中暴露出操作系统语义、内存模型与硬件特性上的深层问题。

### 案例 1：`sysinfo().freeram` 忽略页缓存，导致内存自适应策略误触发 4x 性能退化

**现象**：同一版本 CRaft64 在刚重启的 K1 上启动飞书表现正常，但在系统运行多轮测试或切换应用后，飞书登录与主界面渲染耗时突然恶化近 4 倍。

**根因分析**：CRaft64 的内存感知回收器会依据宿主机可用内存动态调节每个子进程的 JIT 代码池上限；当检测到可用内存低于 2 GiB 时，worker 线程代码池上限会收缩至 **6 MiB** 以防范 OOM。但进程统计显示，16 GiB 内存的 K1 上每个飞书子进程均被锁定在 6 MiB 下限，每 **1.5 秒触发 55-85 次代码缓存淘汰与重编译**。

排查发现，早期内存探测调用了 Linux `sysinfo(&si)` 的 `si.freeram + si.bufferram`。在 Linux 中，该字段**完全不包含 Page Cache（文件页缓存）与可回收 Slab**。系统运行多轮应用后，内核将近 10 GiB 内存用于文件缓存，导致 `si.freeram` 仅剩 **1.76 GiB**（低于 2 GiB 阈值），而 `/proc/meminfo` 中实际立即可分配的 **`MemAvailable` 高达 9.26 GiB**。

**解决与启示**：改为优先解析 `/proc/meminfo` 中的 `MemAvailable` 字段（配合 2 秒单调时钟缓存）。修复后 K1 上飞书的无效缓存抖动归零，侧栏渲染时间从 16 分钟以上恢复至约 4 分 11 秒。在 Linux 上实现内存感知调度时，应始终以 `MemAvailable` 为准，而非 `sysinfo().freeram`。

---

### 案例 2：缺失 `SIOCGIFCONF` 导致钉钉登录后 4 秒被服务端强制下线

**现象**：钉钉在 K1 上扫码登录并进入主窗口后，约 **4 秒**即弹出"登录环境异常"提示并退回登录页，且每次复现均如此。

**根因分析**：排查客户端日志发现，服务端主动下发了 `/push/kickout` 指令（`code=119989`），根源在于每次启动时风控组件 `libaliumidsdk.so` 计算出的设备指纹 `umid_token` 均不一致，导致长连接上报的设备标识与登录态冲突。进一步追踪系统调用表明，该库在初始化阶段调用了 POSIX 网络控制接口 **`SIOCGIFCONF` (`0x8912`)** 枚举本机网卡，再结合 `SIOCGIFHWADDR` 读取 MAC 地址生成确定性指纹。由于当时网络 `ioctl` 模拟层未实现 `SIOCGIFCONF` 并返回 `-ENOTTY`，风控库静默回退至随机令牌，从而触发云端风控踢出。

**解决与启示**：在网络 `ioctl` 模拟层完整补齐 `SIOCGIFCONF`（涵盖 `ifc_buf == NULL` 长度探测、`ifc_len == 0` 边界及截断拷贝）后，跨进程 `umid_token` 完全一致，登录态恢复稳定。商业客户端常依赖冷门系统接口构造环境指纹，返回 `-ENOTTY`/`-ENOSYS` 往往不会立刻崩溃，而会表现为隐蔽的业务层拒绝服务。

---

### 案例 3：`MAP_SHARED | PROT_WRITE` 只写映射引发原生 Thunk 权限分裂

**现象**：钉钉登录后在同步群消息阶段，`Sync_v2` 线程在宿主机原生 `libc` 的 `memmove` Thunk 中触发 `SIGSEGV`（`SEGV_ACCERR`）崩溃。

**根因分析**：检查崩溃地址对应的映射属性，发现客体进程调用了只写、不可读的共享文件映射：

```c
mmap(NULL, len, PROT_WRITE, MAP_SHARED, fd, 0);
```

Direct-VA 在硬件页表层无法安全提供"只写不可读"直通视图，因此有意将不含读权限的页在宿主机上映射为 `PROT_NONE`，强制访存走软件受检慢路径。但当时更新软件权限位图时，却仍将客体的 `PROT_WRITE` 原样写入。当客体调用 `memmove` 进入原生 `libc` Thunk 时，Thunk 依据软件位图判定目标页可直写，直接向宿主机 `PROT_NONE` 地址写入数据，绕过翻译器异常恢复而触发 `SEGV_ACCERR`。

**解决与启示**：重构内存虚拟化层，使宿主机真实页保护与软件权限位图由同一个纯函数单源派生 -  - 凡宿主机映射为 `PROT_NONE` 的页，软件位图同步清零，强制 Thunk 走受检路径。凡采用"硬件页表 + 软件缓存"双轨加速的设计，两套状态必须保持严格的不变量一致性。

---

### 案例 4：Electron / 飞书的双重硬编码看门狗与 `--no-sandbox` 副作用

**现象**：在 1.6 GHz 的 K1 上，飞书扫码登录后主窗口标题栏正常切换，但内容区持续白屏，且终端无任何崩溃堆栈输出。

**根因分析**：审计所有子进程的退出码与信号日志后，定位到两重独立的应用层超时机制：

1. **20 秒 `SIGKILL` 重启循环**：兼容性环境下传入 `--no-sandbox` 会隐式关闭 Chromium 的 zygote 进程预热，导致飞书登录后独立拉起的 `renderer-messenger-standalone` 进程每次都需冷加载 322 MiB `libframe.so`。在 1.6 GHz 核心上该过程超过浏览器主进程内置的约 20 秒看门狗阈值，子进程被反复 `SIGKILL` 强杀重启。传入 `--remote-debugging-port=9222` 可激活飞书的 `[DevtoolsMode]`（生产版默认关闭外部调试端口），促使 Messenger 复用已预热的 `profile_main` 渲染进程，规避冷拉起超时。
2. **15 秒静默 `_exit(0)` 退出**：后台核心服务 `jsruntime_service` 在启动 15 秒后以退出码 `0` 正常退出。查阅 Chromium `ChildThreadImpl::EnsureConnected()` 逻辑可知，子进程初始化时硬编码了 **15 秒** Mojo IPC 握手超时；若在慢速 CPU 上初始化超时，子进程会主动调用 `_exit(0)` 退出以防残留，因此不产生任何崩溃信号。传入 Chromium 原生参数 `--ipc-connection-timeout=120` 即可消除该问题。

**解决与启示**：配置上述两项参数后，飞书在 K1 上完整拉起全部 8 个工作进程并正常渲染聊天工作区。在较慢核心或跨架构翻译环境下排查 Electron 无报错白屏时，应优先审计子进程退出码与内置看门狗阈值。

---

### 案例 5：RISC-V 硬件与内核生态中的两项底层性能陷阱

除商业应用自身特性外，当前 RISC-V 硬件与内核组合还暴露了两项容易被忽略的底层瓶颈：

1. **缺乏 `Svadu` 硬件 A/D 位时，`fork()` 后首次只读访问亦触发内核缺页**
   在 K3/K1 上分析 `fork+execve` 时，发现极短命的子进程单次竟产生 **4,143 次 minor page fault（仅内核缺页处理就耗时 18.2 ms）**。原因在于当前硬件未实现 `Svadu`（硬件自动更新页表 Accessed/Dirty 位），Linux 在 `fork()` 后为软件维护 A/D 位与 CoW，连子进程对继承页的**首次只读访问**都会陷入内核处理（约 `3.5 us`/次）。早期 CRaft64 静态预分配了 20 MiB（16,384 组）块表，使子进程触碰了数千个继承页面。将块表改为 `512 -> 16K` 动态扩容，并结合 64 字节脏页位图与 $O(1)$ 惰性重绑定后，缺页次数下降 **54%**（降至 `1,886` 次），K3 `fork+execve` 吞吐达到 `51.87 op/s`，超过 Box64。
2. **K1（Linux 6.6）上 `sched_getcpu()` 退化为隐性 `SYS_getcpu` 系统调用**
   为支持 Linux `rseq`，CRaft64 在快路径系统调用返回时需同步当前逻辑核 ID。在 K3（Linux 6.18，glibc `__rseq_size == 28`）上，内联读取宿主 TLS 中的 `rseq->cpu_id` 仅需单周期；而在 K1（Linux 6.6，glibc `__rseq_size == 0`）上，`sched_getcpu()` 会静默退化为一次完整的 **`SYS_getcpu` 内核陷入（约 `2.2 us`）**，使每次快路径系统调用开销近似加倍。通过为无 `rseq` 环境设计分摊查询回退，彻底消除了该隐性开销，使 K1 `sysperf`（`5,896 ms`）与 Box64（`5,904 ms`）持平略优。

---

### 案例 6：3 项违背直觉的性能实测结论

在性能调优过程中，多项直觉假设在硬件 PMU 采样与 A/B 对比实测中被证伪：

#### 结论 1：高 IPC 并不代表翻译效率已接近极限
在早期基线版本（CoreMark 约原生 `63%`）上采集 K3 硬件 PMU 计数器时，CRaft64 的 IPC 达到 **2.39**（高于原生的 **2.06**），分支误预测率仅 `0.36%`（低于原生 `0.44%`），L1I/L1D 缺失率仅 `0.06 / 0.10 MPKI`。但进一步查看指令退休计数后发现，原生每轮迭代执行 **359,000** 条指令，而当时 CRaft64 执行了 **661,500** 条，**动态指令膨胀比高达 `1.84x`**。表观高 IPC 源于大量可并行的冗余搬运与地址计算指令，最终吞吐受限于 `2.39 / (2.06 x 1.84) ~ 63.1%`。后续通过扩展寄存器胶囊与延迟标志融合将 K3 CoreMark 提升至原生 **75.0%**，但进一步向原生逼近的关键依然是压缩动态指令膨胀比。

#### 结论 2：禁用客体 V8 JIT（仅运行解释器）反而导致加载变慢
直觉上容易认为，在翻译器内部禁用 V8 多层 JIT 可避免双层编译与代码页失效，从而加快 Electron 启动。但在 K1 飞书上的同账号 A/B 对比表明：关闭 V8 JIT（纯 Ignition 解释执行）后，解析 64 MiB Webpack 主包的阻塞耗时从默认 V8 JIT 的 `123-189 s` 上升至 **`228 s`**，后续 React 挂载任务也从 `2-4 s` 恶化至 **`13-75 s`**。将高分发开销的客体字节码解释器叠加于二进制翻译器之上，会成倍放大总指令数。合理方向是保留客体 JIT，并通过局部页范围失效与充足缓存容量承载其动态代码生成。

#### 结论 3：细粒度磁盘翻译缓存在低 IOPS 闪存上可能是负优化
将翻译结果按基本块落盘缓存，在高速 NVMe 环境下效果良好，但在配备 eMMC 的 K1 上加载约 650 MiB 原生共享库时，Electron 进程会写入超过 **14 万个细粒度缓存文件（310+ MiB）**，随机小 I/O 耗尽 eMMC 带宽，使启动时间从约 1 分钟恶化至超过 6 分钟。CRaft64 现场翻译一个基本块仅需数微秒，远快于 eMMC 上的跨目录文件打开与读取开销。目前 CRaft64 已默认在 `--desktop` 非 AOT 模式下跳过逐块落盘；面向闪存设备的持久化缓存必须设计为按 ELF 打包的单文件只读镜像，通过单次 `mmap` 映射。

---

## 五、软件侧的下一阶段重点

要在 RISC-V 桌面上进一步缩小与原生的性能与内存差距，软件侧仍有四项核心工作值得推进：

1. **继续压缩标量指令膨胀并直译 ARMv8 Crypto/SVE**：结合 RVA23 扩展推进跨基本块寄存器重分配与寻址融合，并将前端已覆盖的 ARMv8 加密与 SVE 指令直接映射至 K3 等处理器已具备的 RISC-V Vector Crypto（`Zvkn`/`Zvkb`）硬件单元。
2. **进程内/跨进程只读共享代码池**：飞书、Steam 等应用通常会拉起 8-12 个共享同一份 200-300 MiB 核心库的子进程。若能实现共享只读 RX 代码池（仅保留每线程私有轻量跳转表），内存占用与新开子进程的冷启动耗时均可显著下降。
3. **单文件 `mmap` 共享 AOT 捆绑包**：按 ELF `Build-ID` 将预编译代码段组织为内容寻址的只读单文件，在避免 eMMC 随机写放大的同时大幅削减冷启动编译峰值。
4. **图形栈演进至 Wayland DMA-BUF 与 Venus Vulkan**：在现有 `virpipe`（OpenGL 3.3 / GLES 3.2）基础上进一步打通宿主机 DMA-BUF 零拷贝帧共享与 VirtIO-GPU Venus Vulkan 透传，支撑更广泛的现代图形与 Proton/DXVK 负载。

---

## 六、面向下一代 RISC-V CPU 的 5 项硬件演进建议

从两代实机平台的剖析数据看，软件优化已将标量与并发性能推进至原生 75%-97%，但要将跨架构翻译整体推向 85%-95% 区间，下一代 RISC-V 处理器在 ISA、微架构与存储系统层面的五项演进将带来显著增益：

1. **补齐 `Zacas`（含 128-bit `amocas.q`）+ `Zabha` + `Zfa` 与全速非对齐访存**
   ARM64 广泛使用 LSE 原子（`CAS`/`CASP` 及 8/16 位原子操作），缺乏 `Zacas`/`Zabha` 时只能展开为 `LR/SC` 重试循环与位掩码，高竞争下吞吐受限；`Zfa` 的 `fminm/fmaxm`、`fround` 与 `fcvtmod.w.d` 直接对齐 ARM64 浮点舍入与 V8 热点 `FJCVTZS`；硬件原生支持全速非对齐标量与 RVV 访存，则可放开宿主与 JIT 的全面向量化。
2. **在微架构前端实现 5 类 DBT 高频指令对的 2-to-1 宏融合**
   在不修改 ISA 的前提下，若解码/派发阶段可融合 `sh1/2/3add + ld/sd`（变址访存）、`lui/auipc + addi/ld`、`srli + bnez`（Direct-VA 边界检查）、`slt/sub + czero`（条件选择）以及连续偏移的 `ld/ld`、`sd/sd`（对齐高频 `LDP`/`STP` 栈帧操作），即可等效提升 20%-35% 的前端带宽与 ROB 利用率。
3. **增强 RVV 对 128-bit 短向量混宽负载的执行效率**
   桌面与媒体生态（NEON / SSE）以 128-bit 固定宽度、多元素宽度交替操作为主。若 `vsetivli` 在保持 128-bit 等效字节长度切换 `e8/e16/e32/e64` 时能通过重命名做到零拍停顿，且 `vrgather.vv/.vi` 与 `vslide` 具备全带宽低延迟硬件通路（避免微码化），NEON 稳态性能有望从当前的 55%-65% 提升至原生 80% 以上。
4. **将 `Sv48` + `Svadu` + 硬件 I/D Cache 一致性作为桌面与服务器芯片标配**
   当前 `Sv39` 仅提供 256 GiB 用户虚拟地址，远小于 ARM64/x86-64 的 48 位空间（128-256 TiB），迫使 CRaft64 将 Direct-VA 限制于 32 GiB，使 V8 >1 TiB 沙箱、Wasm 护栏与 `FEX-Emu` 退回软件 `hi_tlb` 与高 VA 拷贝缓冲。全面启用 **`Sv48`**（配套大容量 L2 STLB、`Svnapot` 64 KiB 连续页聚合与 2 MiB 大页以抵消 4 级页表遍历延迟）即可支持多 TiB 客体 1:1 Direct-VA。同时，`Svadu` 可消除 `fork()` 后的读缺页放大，硬件 I/D 一致性则能大幅削减多核双层 JIT 场景下的 `__riscv_flush_icache` 跨核 IPI 开销。
5. **面向长期 ISA 协同：补齐 32 位零扩展算术族与轻量进位/溢出产生指令**
   AArch64 写入 32 位寄存器 `Wn` 会隐式清零高 32 位，而 RV64 `*w` 指令执行符号扩展，这是 `arm2rv` 最顽固的语义差异之一。若未来扩展补齐 `add.uw` 同族的零扩展算术指令（如 `sub.uw`）及轻量带进位/溢出指令，有望进一步将动态指令膨胀压低至 `1.15x-1.25x`。

---

## 结语

回顾开发这套约 5 万行 C23 运行时的工程实践，一个清晰的体会是：**让动态二进制翻译器在微基准上跑出高分只是起点，决定其能否支撑复杂商业桌面生态的，往往是内存感知缓存回收、硬件页表与权限不变量、跨核同步机制、长尾内核接口以及与底层微架构的协同程度。** 正是在逐一拆解内存探测误判、只写映射权限分裂、`fork()` 缺页放大与多核双层 JIT 瓶颈的过程中，RISC-V 桌面软硬件协同演进的真实路径才得以清晰呈现。

项目源码与完整评测脚本已开源托管于 GitHub：[github.com/Kingfish404/craft64](https://github.com/Kingfish404/craft64)（MIT License）。

---

## AI / LLM 使用说明

CRaft64 的架构设计、技术决策、性能剖析方向与系统调试由人类作者主导，大量 C23 实现代码、重构与测试脚手架在人类审查和持续验证下借助 LLM 编程智能体开发；本文的整理与润色亦使用了 LLM 辅助。文中所有基准数据、硬件 PMU 指标与桌面应用结果均来自 SpacemiT K3/K1 实机采集与校验和核验，参考文献均核对原始出处，人类作者对全部内容承担责任。

---

## 致谢与参考文献

感谢进迭时空（SpacemiT）与 RISC-V 生态应用创新中心（[gdriscv.com](https://gdriscv.com/#/)）提供 SpacemiT K1 云计算实例用于多平台对比测试，感谢 QEMU、Box64、felix86、FEX-Emu 及 Mesa (`virpipe`) / `virglrenderer` 等开源社区生态。

CRaft64 的 JIT 架构、间接分支优化、内存虚拟化与代码缓存回收主要参考了以下研究文献：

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
