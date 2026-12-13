/* Applications & Compatibility Directory Controller */
(function () {
	"use strict";

	let activeCategory = "all";
	let searchQuery = "";

	function statusTag(status) {
		const t = window.C64_UTIL.t;
		if (status === "caution") {
			return { cls: "tag-warn", text: t("status_caution") };
		}
		if (status === "delegated") {
			return { cls: "tag-accent", text: t("status_delegated") };
		}
		return { cls: "tag-ok", text: t("status_verified") };
	}

	function renderApps() {
		const grid = document.getElementById("apps-directory-grid");
		const countEl = document.getElementById("apps-count");
		if (!grid || !window.C64_APPS_DATA) {
			return;
		}
		const pick = window.C64_UTIL.pick;
		const t = window.C64_UTIL.t;
		const esc = window.C64_UTIL.escapeHtml;
		const q = searchQuery.trim().toLowerCase();

		const list = window.C64_APPS_DATA.apps.filter(function (app) {
			if (activeCategory !== "all" && app.category !== activeCategory) {
				return false;
			}
			if (!q) {
				return true;
			}
			const haystack = [
				app.name.en,
				app.name.zh,
				app.platform,
				app.command,
				app.summary.en,
				app.summary.zh,
				app.gpuLabel.en,
				app.gpuLabel.zh
			].join(" ").toLowerCase();
			return haystack.indexOf(q) !== -1;
		});

		if (countEl) {
			countEl.textContent = list.length + " / " + window.C64_APPS_DATA.apps.length;
		}

		if (!list.length) {
			grid.innerHTML = '<div class="card"><p>No matching applications.</p></div>';
			return;
		}

		grid.innerHTML = list.map(function (app) {
			const tag = statusTag(app.status);
			const url = window.C64_APPS_DATA.repoBlob + app.runbook;
			const warnHtml = app.warning
				? '<div class="warn-note">' + esc(pick(app.warning)) + '</div>'
				: "";
			return [
				'<article class="card card-link">',
				'	<div class="app-top">',
				'		<div>',
				'			<h3>' + esc(pick(app.name)) + '</h3>',
				'			<div class="meta-label">' + esc(app.platform) + ' · ' + esc(pick(app.gpuLabel)) + '</div>',
				'		</div>',
				'		<span class="tag ' + tag.cls + '">' + esc(tag.text) + '</span>',
				'	</div>',
				'	<p class="app-desc">' + esc(pick(app.summary)) + '</p>',
				warnHtml,
				'	<div class="app-foot">',
				'		<code class="app-cmd">' + esc(app.command) + '</code>',
				'		<a href="' + esc(url) + '" target="_blank" rel="noopener">' + esc(t("runbook_link")) + '</a>',
				'	</div>',
				'</article>'
			].join("\n");
		}).join("\n");
	}

	document.addEventListener("DOMContentLoaded", function () {
		document.querySelectorAll("[data-app-cat]").forEach(function (btn) {
			btn.addEventListener("click", function () {
				activeCategory = btn.getAttribute("data-app-cat");
				document.querySelectorAll("[data-app-cat]").forEach(function (b) {
					b.classList.toggle("active", b === btn);
				});
				renderApps();
			});
		});
		const input = document.getElementById("apps-search");
		if (input) {
			input.addEventListener("input", function () {
				searchQuery = input.value;
				renderApps();
			});
		}
		renderApps();
	});

	window.addEventListener("c64:langchange", renderApps);
})();
