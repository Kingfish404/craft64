/* CRaft64 Supported Applications & Runbooks (Linux, Containers, Android, Darwin, Games, CLI) */
window.C64_APPS_DATA = {
	repoBlob: "https://github.com/Kingfish404/craft64/blob/main/",
	apps: [
		{
			id: "steam",
			featured: true,
			category: "desktop",
			status: "verified",
			name: { en: "Steam Client", zh: "Steam 客户端" },
			platform: "Linux ARM64",
			gpuLabel: { en: "EGL/GLES3 thunk or virpipe", zh: "EGL/GLES3 直通或 virpipe" },
			command: "craft64 app run steam",
			runbook: "app/steam.md",
			summary: {
				en: "Runs the Store, Library, and Friends desktop client with native window dragging.",
				zh: "运行 ARM64 Steam 商店、游戏库与好友界面，支持原生窗口标题栏拖拽。"
			}
		},
		{
			id: "stardew-valley",
			featured: false,
			category: "games",
			status: "delegated",
			name: { en: "Stardew Valley", zh: "星露谷物语" },
			platform: "x86-64 via box64 / felix86",
			gpuLabel: { en: "Mesa virpipe", zh: "Mesa virpipe" },
			command: "craft64 app run steam",
			runbook: "app/steam.md",
			summary: {
				en: "Delegates x86-64 game execution from ARM64 Steam directly to native RV64 box64 or felix86 (--x86-64-runner --replace-fex).",
				zh: "由 ARM64 Steam 经 --x86-64-runner --replace-fex 委托原生 RV64 box64 / felix86 单层转译运行，消除双层转译开销。"
			}
		},
		{
			id: "easyeda-pro",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "EasyEDA Pro", zh: "嘉立创 EDA 专业版" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Mesa virpipe WebGL", zh: "Mesa virpipe WebGL" },
			command: "craft64 app run easyeda-pro",
			runbook: "app/easyeda-pro.md",
			summary: {
				en: "Full schematic and PCB desktop IDE with hardware-accelerated WebGL rendering.",
				zh: "完整支持原理图与 PCB 桌面设计，支持宿主 GPU 硬件 WebGL 渲染。"
			}
		},
		{
			id: "obsidian",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "Obsidian", zh: "Obsidian 笔记" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Host EGL/GLES3 thunk", zh: "宿主 EGL/GLES3 直通" },
			command: "craft64 app run obsidian",
			runbook: "app/obsidian.md",
			summary: {
				en: "Electron knowledge base and Markdown editor running with zero-daemon GPU thunks.",
				zh: "Electron 知识库与 Markdown 编辑器，默认通过零守护进程 GPU 直通运行。"
			}
		},
		{
			id: "wps",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "WPS Office", zh: "WPS Office" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Qt XCB / EGL", zh: "Qt XCB / EGL" },
			command: "craft64 app run wps",
			runbook: "app/wps.md",
			summary: {
				en: "Opens Writer, Spreadsheets, and Presentation with host CJK font inheritance.",
				zh: "支持文字、表格与演示办公套件，自动继承宿主中文字体与字体配置。"
			}
		},
		{
			id: "podman-arm64",
			featured: true,
			category: "container",
			status: "verified",
			name: { en: "Rootless Podman", zh: "Rootless Podman 容器" },
			platform: "OCI ARM64 · binfmt_misc",
			gpuLabel: { en: "Zero emulator in image", zh: "镜像内零模拟器" },
			command: "podman run --arch arm64",
			runbook: "app/container/podman.md",
			summary: {
				en: "Runs and builds unmodified ARM64 Alpine/Ubuntu/Debian OCI images via craft64-static (POCF).",
				zh: "通过 craft64-static (POCF) 透明运行并构建原版 ARM64 Alpine/Ubuntu/Debian 镜像。"
			}
		},
		{
			id: "android-apk",
			featured: true,
			category: "android",
			status: "verified",
			name: { en: "Android APKs (RAR & Pinball)", zh: "Android APK 应用（RAR 与弹球）" },
			platform: "Android APK · ATL",
			gpuLabel: { en: "ART + GTK4 / X11", zh: "ART + GTK4 / X11" },
			command: "craft64 app run rar",
			runbook: "app/android/apk-apps.md",
			summary: {
				en: "Runs unmodified Android .apk apps (RAR 7.01, Vector Pinball) directly as native X11 windows without root or Waydroid.",
				zh: "无需 root 或 Waydroid，直接以原生窗口运行原版 Android APK（RAR 7.01、Vector Pinball）。"
			}
		},
		{
			id: "android-llama",
			featured: false,
			category: "android",
			status: "verified",
			name: { en: "llama.cpp (Android arm64-v8a)", zh: "llama.cpp（Android 端侧大模型）" },
			platform: "Android Bionic",
			gpuLabel: { en: "NEON to RVV 1.0 JIT", zh: "NEON 直降 RVV 1.0 JIT" },
			command: "craft64 shell android -- llama-simple",
			runbook: "app/android/llama-cpp.md",
			summary: {
				en: "Executes Android NDK quantized GGUF Transformer inference (SmolLM2) over Bionic pthreads and RVV 1.0.",
				zh: "基于 Android Bionic 线程与 RVV 1.0 JIT 运行 NDK 编译的量化 GGUF 大模型推理。"
			}
		},
		{
			id: "darwin-homebrew",
			featured: false,
			category: "darwin",
			status: "verified",
			name: { en: "Homebrew for macOS", zh: "macOS Apple Silicon Homebrew" },
			platform: "macOS arm64 Mach-O",
			gpuLabel: { en: "libSystem + ncurses", zh: "libSystem + ncurses" },
			command: "craft64 shell darwin brew",
			runbook: "app/darwin/homebrew-cli.md",
			summary: {
				en: "Installs and runs unmodified arm64_sequoia bottles (QuickJS, figlet, tree, vitetris, cmatrix) directly on RV64 Linux.",
				zh: "直接拉取并运行原版 arm64_sequoia macOS 软件包（QuickJS、figlet、tree、俄罗斯方块等）。"
			}
		},
		{
			id: "feishu",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "Feishu / Lark", zh: "飞书" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Host EGL/GLES3 thunk", zh: "宿主 EGL/GLES3 直通" },
			command: "craft64 app run feishu",
			runbook: "app/feishu.md",
			summary: {
				en: "Multi-process Electron collaboration client with full craft64 app lifecycle control.",
				zh: "多进程企业协作客户端，配套 craft64 app 完整进程树管理。"
			}
		},
		{
			id: "dingtalk",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "DingTalk", zh: "钉钉" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Qt XCB / EGL", zh: "Qt XCB / EGL" },
			command: "craft64 app run dingtalk",
			runbook: "app/dingtalk.md",
			summary: {
				en: "Qt desktop client and embedded webview with XDG menu and tray cleanup.",
				zh: "Qt 桌面客户端与内嵌网页视图，支持 XDG 桌面入口与干净退出。"
			}
		},
		{
			id: "qq",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "Linux QQ", zh: "Linux QQ" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Host EGL/GLES3 thunk", zh: "宿主 EGL/GLES3 直通" },
			command: "craft64 app run qq",
			runbook: "app/qq.md",
			summary: {
				en: "Electron NT messaging client with native ARM64 Node addons and Route 1 graphics.",
				zh: "Electron NT 客户端，支持原生 ARM64 Node 扩展与路由 1 硬件图形加速。"
			}
		},
		{
			id: "sublime-text",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "Sublime Text 4", zh: "Sublime Text 4" },
			platform: "Linux ARM64",
			gpuLabel: { en: "GTK3 / Cairo X11", zh: "GTK3 / Cairo X11" },
			command: "craft64 app run sublime-text",
			runbook: "app/sublime-text.md",
			summary: {
				en: "Official ARM64 Sublime Text 4 code editor packaged rootlessly with Xwayland rendering fixes.",
				zh: "官方 ARM64 Sublime Text 4 代码编辑器，无 root 打包并优化 Xwayland 渲染体验。"
			}
		},
		{
			id: "reaper",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "REAPER DAW", zh: "REAPER 音频工作站" },
			platform: "Linux ARM64",
			gpuLabel: { en: "GTK3 / ALSA & PulseAudio", zh: "GTK3 / 音频直通" },
			command: "craft64 app run reaper",
			runbook: "app/reaper.md",
			summary: {
				en: "Official Linux aarch64 digital audio workstation with rootless desktop registration.",
				zh: "官方 Linux aarch64 数字音频工作站，支持无 root 安装与桌面快捷入口。"
			}
		},
		{
			id: "geekbench",
			featured: false,
			category: "desktop",
			status: "verified",
			name: { en: "Geekbench 6", zh: "Geekbench 6" },
			platform: "Linux ARM64",
			gpuLabel: { en: "CLI / CPU Benchmark", zh: "命令行 / CPU 基准测试" },
			command: "craft64 app run geekbench6",
			runbook: "app/geekbench.md",
			summary: {
				en: "Runs the official Linux ARM64 Geekbench 6 CPU single- and multi-core benchmark suite.",
				zh: "运行官方 Linux ARM64 Geekbench 6 单核与多核 CPU 基准测试套件。"
			}
		},
		{
			id: "weixin",
			featured: false,
			category: "desktop",
			status: "caution",
			name: { en: "WeChat / Weixin", zh: "微信 Linux" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Qt XCB / EGL", zh: "Qt XCB / EGL" },
			command: "craft64 app run weixin",
			runbook: "app/weixin.md",
			summary: {
				en: "Launches the official Linux ARM64 desktop package and renders its login window.",
				zh: "可启动官方 Linux ARM64 桌面包并正常绘制登录界面。"
			},
			warning: {
				en: "Account-ban risk: do not log in with a primary WeChat account. Use a disposable test account only.",
				zh: "封号风险提示：请勿使用常用主账号登录，仅限使用测试小号验证。"
			}
		},
		{
			id: "docker-arm64",
			featured: false,
			category: "container",
			status: "verified",
			name: { en: "Docker & Buildx", zh: "Docker 与 Buildx 容器" },
			platform: "OCI ARM64 · binfmt_misc",
			gpuLabel: { en: "Zero emulator in image", zh: "镜像内零模拟器" },
			command: "docker run --platform linux/arm64",
			runbook: "app/container/docker.md",
			summary: {
				en: "Transparently runs and builds linux/arm64 containers under Docker Engine and Buildx using craft64-static.",
				zh: "通过 craft64-static 在 Docker 与 Buildx 下透明运行和构建 linux/arm64 镜像。"
			}
		},
		{
			id: "nspawn-chroot",
			featured: false,
			category: "container",
			status: "verified",
			name: { en: "Distrobox, nspawn & chroot", zh: "Distrobox、nspawn 与 chroot" },
			platform: "Linux ARM64 Rootfs",
			gpuLabel: { en: "binfmt_misc POCF", zh: "binfmt_misc POCF" },
			command: "./tools/container/setup-binfmt.sh",
			runbook: "app/container/nspawn-chroot.md",
			summary: {
				en: "Interactive ARM64 Distrobox dev shells, systemd-nspawn containers, and bare chroot sysroots without copying emulators.",
				zh: "无需向 rootfs 拷贝模拟器，即可运行 Distrobox 开发容器、systemd-nspawn 与经典 chroot。"
			}
		},
		{
			id: "android-termux",
			featured: false,
			category: "android",
			status: "verified",
			name: { en: "Termux (aarch64 CLI)", zh: "Termux（aarch64 命令行）" },
			platform: "Android Bionic",
			gpuLabel: { en: "Bionic linker64", zh: "Bionic linker64" },
			command: "craft64 shell android",
			runbook: "app/android/termux-cli.md",
			summary: {
				en: "Runs upstream Termux ARM64 .deb packages (jq, lua, sqlite3, cmatrix) directly under the shared Android 13 rootfs.",
				zh: "在共享 Android 13 Bionic rootfs 中直接运行上游 Termux ARM64 软件包（jq、lua、sqlite3、cmatrix）。"
			}
		},
		{
			id: "android-gles3",
			featured: false,
			category: "android",
			status: "verified",
			name: { en: "Android NDK GLES 3.0 Showcase", zh: "Android NDK GLES 3.0 3D 演示" },
			platform: "Android NDK API 30",
			gpuLabel: { en: "Host EGL/GLES3 thunk", zh: "宿主 EGL/GLES3 直通" },
			command: "craft64 shell android --gui -- gles3",
			runbook: "app/android/gles3-demo.md",
			summary: {
				en: "Links genuine Android libEGL.so and libGLESv3.so with automatic X11 windowing and Route 1 hardware GPU rendering.",
				zh: "链接原版 Android libEGL.so/libGLESv3.so，自动创建 X11 窗口并通过宿主 GPU 硬件渲染。"
			}
		},
		{
			id: "android-gles3-bench",
			featured: false,
			category: "android",
			status: "verified",
			name: { en: "Android NDK GLES 3.0 Benchmark", zh: "Android NDK GLES 3.0 基准测试" },
			platform: "Android NDK API 30",
			gpuLabel: { en: "Host EGL/GLES3 thunk", zh: "宿主 EGL/GLES3 直通" },
			command: "craft64 shell android --gui -- gles3-bench",
			runbook: "app/android/gles3-bench.md",
			summary: {
				en: "Four-scene hardware OpenGL ES 3.0 3D benchmark (Phong torus, wave terrain, instanced cubes, plasma tunnel).",
				zh: "四场景硬件 OpenGL ES 3.0 3D 基准测试（Phong 圆环、波浪地形、实例化立方体、全屏着色器）。"
			}
		},
		{
			id: "android-toybox",
			featured: false,
			category: "android",
			status: "verified",
			name: { en: "Android 13 Toybox & Bionic CLI", zh: "Android 13 Toybox 与 Bionic" },
			platform: "Android 13 Bionic",
			gpuLabel: { en: "linker64 / NDK check", zh: "linker64 / NDK 校验" },
			command: "craft64 shell android -- toybox",
			runbook: "app/android/toybox-cli.md",
			summary: {
				en: "Runs genuine Android 13 Bionic binaries with pthreads, TLS, dlopen/dlclose reload, and C++ exception unwinding.",
				zh: "运行原版 Android 13 Bionic 动态程序，验证多线程、TLS、dlopen 重载与 C++ 异常展开。"
			}
		},
		{
			id: "darwin-gfx",
			featured: false,
			category: "darwin",
			status: "verified",
			name: { en: "Apple Silicon arm64e Graphics", zh: "Apple Silicon arm64e 图形演示" },
			platform: "macOS arm64e Mach-O",
			gpuLabel: { en: "PAC stripping + X11 SHM", zh: "PAC 剥离 + X11 SHM" },
			command: "craft64 shell darwin --gui -- macos-gfx",
			runbook: "app/darwin/macos-gfx.md",
			summary: {
				en: "Runs an arm64e macOS Mach-O graphical binary with Stage 2 PAC stripping, 16 KiB pages, and MIT-SHM X11 presentation.",
				zh: "运行 arm64e macOS Mach-O 图形程序，支持 PAC 指令剥离、16 KiB 逻辑页与 X11 帧缓冲绘制。"
			}
		},
		{
			id: "darwin-cli",
			featured: false,
			category: "darwin",
			status: "verified",
			name: { en: "macOS / iOS / Universal Mach-O", zh: "macOS / iOS / 通用 Mach-O" },
			platform: "Darwin arm64 / arm64e",
			gpuLabel: { en: "BSD & Mach svc #0x80", zh: "BSD 与 Mach 系统调用" },
			command: "craft64 shell darwin -- macos-probe",
			runbook: "app/darwin/macos-cli.md",
			summary: {
				en: "Runs thin arm64/arm64e macOS, iOS 17, and Fat Universal Mach-O binaries with commpage, MAP_JIT W^X, and TSD TLS.",
				zh: "直接运行 macOS arm64/arm64e、iOS 17 与 Fat 通用 Mach-O，支持 commpage、MAP_JIT 与 TSD。"
			}
		},
		{
			id: "homebrew-arm64",
			featured: false,
			category: "cli",
			status: "verified",
			name: { en: "Homebrew for ARM64 Linux", zh: "ARM64 Linux Homebrew" },
			platform: "Linux ARM64",
			gpuLabel: { en: "arm64_linux bottles", zh: "arm64_linux 软件包" },
			command: "craft64 shell brew",
			runbook: "app/cli/homebrew-arm64.md",
			summary: {
				en: "Runs upstream Homebrew and Portable Ruby rootlessly under $HOME/.brew directly inside craft64 shell.",
				zh: "在 craft64 shell 中无 root 运行官方 ARM64 Linux Homebrew 与 Portable Ruby。"
			}
		},
		{
			id: "herdr",
			featured: false,
			category: "cli",
			status: "verified",
			name: { en: "Herdr CLI", zh: "Herdr 终端工作区" },
			platform: "Linux ARM64",
			gpuLabel: { en: "CLI / TUI", zh: "命令行 / TUI" },
			command: "craft64 shell herdr",
			runbook: "app/cli/herdr.md",
			summary: {
				en: "Runs the official static ARM64 terminal workspace manager directly on RV64 Linux.",
				zh: "在 RV64 Linux 上直接运行官方 ARM64 静态终端工作区管理器。"
			}
		},
		{
			id: "doom",
			featured: false,
			category: "games",
			status: "verified",
			name: { en: "DOOM (Freedoom)", zh: "DOOM (Freedoom)" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Software render", zh: "软件渲染" },
			command: "make game-test",
			runbook: "docs/ecosystem.md",
			summary: {
				en: "Matches native RV64 pixel-for-pixel with automated rolling SHA-256 verification.",
				zh: "与原生 RV64 逐像素完全一致，配套自动化滚动 SHA-256 校验。"
			}
		},
		{
			id: "core-cli",
			featured: false,
			category: "cli",
			status: "verified",
			name: { en: "Lua, SQLite, LZ4 & xxHash", zh: "Lua、SQLite、LZ4 与 xxHash" },
			platform: "Linux ARM64",
			gpuLabel: { en: "CLI / Server", zh: "命令行 / 服务端" },
			command: "make app-test",
			runbook: "docs/ecosystem.md",
			summary: {
				en: "Dynamic glibc and C++17 server/CLI workloads verified byte-for-byte against QEMU.",
				zh: "动态 glibc 与 C++17 服务端工具负载，与 QEMU 逐字节一致性通过。"
			}
		}
	]
};
