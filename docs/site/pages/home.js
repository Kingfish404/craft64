/* Homepage Interactive Widgets */
(function () {
	"use strict";

	const QUICK_CMDS = {
		deb: [
			"# Install Debian package (rv64gc, rva22, or rva23)",
			"sudo apt install ./craft64*_riscv64.deb",
			"craft64 binfmt status"
		].join("\n"),
		container: [
			"# Register craft64-static (POCF) once, then run rootless ARM64 containers",
			"./tools/container/setup-binfmt.sh --disable-competing",
			"podman run --rm --arch arm64 alpine uname -m"
		].join("\n"),
		source: [
			"# Build from source and run an AArch64 fixture",
			"make -j\"$(nproc)\" all fixtures",
			"build/host/craft64 --engine interp --rootfs build/cross/aarch64-rootfs -- \\",
			"  build/cross/aarch64-linux/hello-stdio"
		].join("\n"),
		deploy: [
			"# Auto-detect RV64 ISA profile and deploy over SSH",
			"RV64_HOST=<user@rv64-host> ./tools/rv64/install.sh"
		].join("\n")
	};

	function renderQuickStart() {
		const codeEl = document.getElementById("quickstart-code");
		const tabs = document.querySelectorAll("[data-qs-tab]");
		if (!codeEl || !tabs.length) {
			return;
		}
		function selectTab(key) {
			codeEl.textContent = QUICK_CMDS[key] || QUICK_CMDS.deb;
			tabs.forEach(function (btn) {
				btn.classList.toggle("active", btn.getAttribute("data-qs-tab") === key);
			});
		}
		tabs.forEach(function (btn) {
			btn.addEventListener("click", function () {
				selectTab(btn.getAttribute("data-qs-tab"));
			});
		});
		selectTab("deb");
	}

	function renderFeaturedApps() {
		const grid = document.getElementById("home-apps-grid");
		if (!grid || !window.C64_APPS_DATA) {
			return;
		}
		const pick = window.C64_UTIL.pick;
		const t = window.C64_UTIL.t;
		const esc = window.C64_UTIL.escapeHtml;
		const featured = window.C64_APPS_DATA.apps.filter(function (a) {
			return a.featured;
		});
		grid.innerHTML = featured.map(function (app) {
			const url = window.C64_APPS_DATA.repoBlob + app.runbook;
			const tagCls = app.status === "delegated" ? "tag-accent" : "tag-ok";
			return [
				'<article class="card card-link">',
				'	<div class="app-top">',
				'		<div>',
				'			<h3>' + esc(pick(app.name)) + '</h3>',
				'			<div class="meta-label">' + esc(app.platform) + '</div>',
				'		</div>',
				'		<span class="tag ' + tagCls + '">' + esc(app.status === "delegated" ? t("status_delegated") : t("status_verified")) + '</span>',
				'	</div>',
				'	<p class="app-desc">' + esc(pick(app.summary)) + '</p>',
				'	<div class="app-foot">',
				'		<code class="app-cmd">' + esc(app.command) + '</code>',
				'		<a href="' + esc(url) + '" target="_blank" rel="noopener">' + esc(t("runbook_link")) + '</a>',
				'	</div>',
				'</article>'
			].join("\n");
		}).join("\n");
	}

	document.addEventListener("DOMContentLoaded", function () {
		renderQuickStart();
		renderFeaturedApps();
	});

	window.addEventListener("c64:langchange", renderFeaturedApps);
})();
