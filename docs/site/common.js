/* CRaft64 Shared Site Shell: Opaque 72px Header, Skip Link, Bilingual i18n, Theme, Footer */
(function () {
	"use strict";

	const REPO = "https://github.com/Kingfish404/craft64";

	function getLang() {
		const saved = localStorage.getItem("c64-lang");
		return saved === "zh" ? "zh" : "en";
	}

	const darkMedia = window.matchMedia ? window.matchMedia("(prefers-color-scheme: dark)") : null;

	function getSavedTheme() {
		const saved = localStorage.getItem("c64-theme");
		return saved === "dark" || saved === "light" ? saved : null;
	}

	function resolveTheme() {
		const saved = getSavedTheme();
		if (saved) {
			return saved;
		}
		return darkMedia && darkMedia.matches ? "dark" : "light";
	}

	function t(key) {
		const lang = window.C64_STATE.lang;
		const dict = (window.C64_I18N && window.C64_I18N[lang]) || {};
		return dict[key] || (window.C64_I18N && window.C64_I18N.en[key]) || key;
	}

	function pick(obj) {
		if (!obj || typeof obj === "string") {
			return obj || "";
		}
		return obj[window.C64_STATE.lang] || obj.en || "";
	}

	function syncThemeButton() {
		const btn = document.getElementById("theme-toggle");
		if (btn) {
			btn.textContent = window.C64_STATE.theme === "dark" ? t("theme_light") : t("theme_dark");
		}
	}

	function applyTheme(theme, persist) {
		window.C64_STATE.theme = theme;
		if (persist) {
			document.documentElement.setAttribute("data-theme", theme);
			localStorage.setItem("c64-theme", theme);
		} else {
			const saved = getSavedTheme();
			if (saved) {
				document.documentElement.setAttribute("data-theme", saved);
			} else {
				document.documentElement.removeAttribute("data-theme");
			}
		}
		syncThemeButton();
	}

	function applyLang(lang) {
		window.C64_STATE.lang = lang;
		localStorage.setItem("c64-lang", lang);
		document.documentElement.lang = lang === "zh" ? "zh-CN" : "en";
		document.querySelectorAll("[data-i18n]").forEach(function (el) {
			el.textContent = t(el.getAttribute("data-i18n"));
		});
		document.querySelectorAll("[data-i18n-placeholder]").forEach(function (el) {
			el.setAttribute("placeholder", t(el.getAttribute("data-i18n-placeholder")));
		});
		const langBtn = document.getElementById("lang-toggle");
		if (langBtn) {
			langBtn.textContent = lang === "en" ? "中文" : "EN";
		}
		applyTheme(window.C64_STATE.theme);
		window.dispatchEvent(new CustomEvent("c64:langchange", { detail: { lang: lang } }));
	}

	function renderHeader() {
		const mount = document.getElementById("site-header");
		if (!mount) {
			return;
		}
		const page = document.body.getAttribute("data-page") || "home";
		mount.className = "site-header";
		mount.innerHTML = [
			'<div class="wrap nav-inner">',
			'	<a class="skip-link" href="#main" data-i18n="skip_link">Skip to content</a>',
			'	<a class="brand" href="index.html">',
			'		<img class="brand-mark" src="assets/logo.svg" alt="" width="28" height="28">',
			'		<span>CRaft64</span>',
			'	</a>',
			'	<nav class="nav-links" id="nav-links" aria-label="Main">',
			'		<a href="index.html"' + (page === "home" ? ' aria-current="page"' : '') + ' data-i18n="nav_home">Overview</a>',
			'		<a href="apps.html"' + (page === "apps" ? ' aria-current="page"' : '') + ' data-i18n="nav_apps">Apps</a>',
			'		<a href="' + REPO + '/blob/main/docs/README.md" target="_blank" rel="noopener" data-i18n="nav_docs">Docs</a>',
			'		<a class="nav-github-mobile" href="' + REPO + '" target="_blank" rel="noopener" data-i18n="nav_github">GitHub</a>',
			'	</nav>',
			'	<div class="nav-actions">',
			'		<button type="button" class="ctrl-btn" id="lang-toggle" aria-label="Switch language">中文</button>',
			'		<button type="button" class="ctrl-btn" id="theme-toggle" aria-label="Switch theme">Dark</button>',
			'		<a class="ctrl-btn nav-github-desktop" href="' + REPO + '" target="_blank" rel="noopener" data-i18n="nav_github">GitHub</a>',
			'		<button type="button" class="ctrl-btn nav-toggle" id="nav-toggle" aria-label="Toggle menu" aria-expanded="false">☰</button>',
			'	</div>',
			'</div>'
		].join("\n");

		document.getElementById("lang-toggle").addEventListener("click", function () {
			applyLang(window.C64_STATE.lang === "en" ? "zh" : "en");
		});
		document.getElementById("theme-toggle").addEventListener("click", function () {
			applyTheme(window.C64_STATE.theme === "dark" ? "light" : "dark", true);
		});
		const toggle = document.getElementById("nav-toggle");
		const links = document.getElementById("nav-links");
		toggle.addEventListener("click", function () {
			const open = links.classList.toggle("open");
			toggle.setAttribute("aria-expanded", String(open));
		});
	}

	function renderFooter() {
		const mount = document.getElementById("site-footer");
		if (!mount) {
			return;
		}
		mount.className = "site-footer";
		mount.innerHTML = [
			'<div class="wrap">',
			'	<div class="footer-grid">',
			'		<div class="footer-col">',
			'			<a class="brand" href="index.html">',
			'				<img class="brand-mark" src="assets/logo.svg" alt="" width="28" height="28">',
			'				<span>CRaft64</span>',
			'			</a>',
			'			<p data-i18n="footer_desc">Zero-dependency C23 AArch64 Linux userspace compatibility runtime for RV64 Linux.</p>',
			'		</div>',
			'		<div class="footer-col">',
			'			<h3 data-i18n="footer_col_site">Pages</h3>',
			'			<ul>',
			'				<li><a href="index.html" data-i18n="nav_home">Overview</a></li>',
			'				<li><a href="apps.html" data-i18n="nav_apps">Apps</a></li>',
			'				<li><a href="llms.txt">llms.txt</a></li>',
			'			</ul>',
			'		</div>',
			'		<div class="footer-col">',
			'			<h3 data-i18n="footer_col_docs">Documentation</h3>',
			'			<ul>',
			'				<li><a href="' + REPO + '/blob/main/docs/architecture.md" target="_blank" rel="noopener">Architecture</a></li>',
			'				<li><a href="' + REPO + '/blob/main/docs/desktop-gpu.md" target="_blank" rel="noopener">Desktop &amp; GPU</a></li>',
			'				<li><a href="' + REPO + '/blob/main/docs/build.md" target="_blank" rel="noopener">Build &amp; packaging</a></li>',
			'				<li><a href="' + REPO + '/blob/main/docs/binfmt.md" target="_blank" rel="noopener">binfmt_misc</a></li>',
			'			</ul>',
			'		</div>',
			'		<div class="footer-col">',
			'			<h3 data-i18n="footer_col_comm">Repository</h3>',
			'			<ul>',
			'				<li><a href="' + REPO + '" target="_blank" rel="noopener">GitHub</a></li>',
			'				<li><a href="' + REPO + '/releases" target="_blank" rel="noopener">Releases</a></li>',
			'				<li><a href="' + REPO + '/blob/main/CITATION.cff" target="_blank" rel="noopener">Citation</a></li>',
			'				<li><a href="' + REPO + '/blob/main/SECURITY.md" target="_blank" rel="noopener">Security</a></li>',
			'			</ul>',
			'		</div>',
			'	</div>',
			'	<div class="footer-bottom">',
			'		<span>CRaft64 · <span data-i18n="footer_license">MIT License</span></span>',
			'	</div>',
			'</div>'
		].join("\n");
	}

	function bindCopyButtons() {
		document.addEventListener("click", function (ev) {
			const btn = ev.target.closest("[data-copy-target]");
			if (!btn) {
				return;
			}
			const target = document.getElementById(btn.getAttribute("data-copy-target"));
			if (!target) {
				return;
			}
			const text = target.textContent.trim();
			if (navigator.clipboard && navigator.clipboard.writeText) {
				navigator.clipboard.writeText(text).then(function () {
					btn.textContent = t("copied");
					setTimeout(function () {
						btn.textContent = t("copy");
					}, 1600);
				});
			}
		});
	}

	window.C64_STATE = {
		lang: getLang(),
		theme: resolveTheme()
	};
	window.C64_UTIL = {
		t: t,
		pick: pick,
		escapeHtml: function (str) {
			return String(str)
				.replace(/&/g, "&amp;")
				.replace(/</g, "&lt;")
				.replace(/>/g, "&gt;")
				.replace(/"/g, "&quot;");
		}
	};

	const initialSaved = getSavedTheme();
	if (initialSaved) {
		document.documentElement.setAttribute("data-theme", initialSaved);
	}
	if (darkMedia && darkMedia.addEventListener) {
		darkMedia.addEventListener("change", function () {
			if (!getSavedTheme()) {
				applyTheme(resolveTheme(), false);
			}
		});
	}

	document.addEventListener("DOMContentLoaded", function () {
		renderHeader();
		renderFooter();
		bindCopyButtons();
		applyLang(window.C64_STATE.lang);
	});
})();
