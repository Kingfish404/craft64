/* CRaft64 Supported Linux ARM64 Applications & Runbooks */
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
			command: "craft64-steam",
			runbook: "app/steam.md",
			summary: {
				en: "Runs the Store, Library, and Friends desktop client with native window dragging.",
				zh: "运行 ARM64 Steam 商店、游戏库与好友界面，支持原生窗口标题栏拖拽。"
			}
		},
		{
			id: "stardew-valley",
			featured: true,
			category: "games",
			status: "nested",
			name: { en: "Stardew Valley", zh: "星露谷物语" },
			platform: "x86-64 via FEX-Emu",
			gpuLabel: { en: "Mesa virpipe", zh: "Mesa virpipe" },
			command: "craft64-steam",
			runbook: "app/steam.md",
			summary: {
				en: "Launches through Steam's unmodified ARM64 container runtime and nested FEX-Emu.",
				zh: "经 Steam 原版 ARM64 容器运行时与嵌套 FEX-Emu 直接启动运行。"
			}
		},
		{
			id: "easyeda-pro",
			featured: true,
			category: "desktop",
			status: "verified",
			name: { en: "EasyEDA Pro", zh: "嘉立创 EDA 专业版" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Mesa virpipe WebGL", zh: "Mesa virpipe WebGL" },
			command: "craft64-easyeda-pro",
			runbook: "app/easyeda-pro.md",
			summary: {
				en: "Full schematic and PCB desktop IDE with hardware-accelerated WebGL rendering.",
				zh: "完整支持原理图与 PCB 桌面设计，支持宿主 GPU 硬件 WebGL 渲染。"
			}
		},
		{
			id: "obsidian",
			featured: true,
			category: "desktop",
			status: "verified",
			name: { en: "Obsidian", zh: "Obsidian 笔记" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Host EGL/GLES3 thunk", zh: "宿主 EGL/GLES3 直通" },
			command: "craft64-obsidian",
			runbook: "app/obsidian.md",
			summary: {
				en: "Electron knowledge base and Markdown editor running with zero-daemon GPU thunks.",
				zh: "Electron 知识库与 Markdown 编辑器，默认通过零守护进程 GPU 直通运行。"
			}
		},
		{
			id: "wps",
			featured: true,
			category: "desktop",
			status: "verified",
			name: { en: "WPS Office", zh: "WPS Office" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Qt XCB / EGL", zh: "Qt XCB / EGL" },
			command: "craft64-wps",
			runbook: "app/wps.md",
			summary: {
				en: "Opens Writer, Spreadsheets, and Presentation with host CJK font inheritance.",
				zh: "支持文字、表格与演示办公套件，自动继承宿主中文字体与字体配置。"
			}
		},
		{
			id: "feishu",
			featured: true,
			category: "desktop",
			status: "verified",
			name: { en: "Feishu / Lark", zh: "飞书" },
			platform: "Linux ARM64",
			gpuLabel: { en: "Host EGL/GLES3 thunk", zh: "宿主 EGL/GLES3 直通" },
			command: "craft64-feishu",
			runbook: "app/feishu.md",
			summary: {
				en: "Multi-process Electron collaboration client with full craft64-appctl lifecycle control.",
				zh: "多进程企业协作客户端，配套 craft64-appctl 完整进程树管理。"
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
			command: "craft64-dingtalk",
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
			command: "craft64-qq",
			runbook: "app/qq.md",
			summary: {
				en: "Electron NT messaging client with native ARM64 Node addons and Route 1 graphics.",
				zh: "Electron NT 客户端，支持原生 ARM64 Node 扩展与路由 1 硬件图形加速。"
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
			command: "craft64-weixin",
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
			id: "herdr",
			featured: false,
			category: "cli",
			status: "verified",
			name: { en: "Herdr CLI", zh: "Herdr 终端工作区" },
			platform: "Linux ARM64",
			gpuLabel: { en: "CLI / TUI", zh: "命令行 / TUI" },
			command: "craft64-herdr",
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
