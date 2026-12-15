#!/usr/bin/env python3
"""Static validator for app/ runbooks, app/schema.json, and CLI/site parity.

This checker is strictly static: it NEVER executes shell code blocks inside
app/ Markdown runbooks.
"""
import importlib.machinery
import importlib.util
import json
from pathlib import Path
import re
import sys
from urllib.parse import unquote, urlsplit

ROOT = Path(__file__).resolve().parents[2]
APP_DIR = ROOT / "app"
SCHEMA_PATH = APP_DIR / "schema.json"
CRAFT64_APP_PATH = ROOT / "tools/app/craft64-app"
SITE_APPS_JS = ROOT / "docs/site/data/apps.js"
SUBCMD_DEF = ROOT / "src/cli/subcmd.def"
CLI_DOC = ROOT / "docs/cli.md"


def load_craft64_app_module():
	loader = importlib.machinery.SourceFileLoader("craft64_app_mod", str(CRAFT64_APP_PATH))
	spec = importlib.util.spec_from_loader(loader.name, loader)
	mod = importlib.util.module_from_spec(spec)
	loader.exec_module(mod)
	return mod


def check_schema_and_parity(mod):
	errors = []
	if not SCHEMA_PATH.is_file():
		return [f"missing {SCHEMA_PATH.relative_to(ROOT)}"]
	try:
		schema = json.loads(SCHEMA_PATH.read_text(encoding="utf-8"))
	except (OSError, json.JSONDecodeError) as exc:
		return [f"invalid JSON in app/schema.json: {exc}"]

	props = set((schema.get("properties") or {}).keys())
	if props != set(mod.ALLOWED_TOP_KEYS):
		errors.append(
			f"app/schema.json properties mismatch craft64-app ALLOWED_TOP_KEYS: "
			f"only_schema={sorted(props - set(mod.ALLOWED_TOP_KEYS))}, "
			f"only_tool={sorted(set(mod.ALLOWED_TOP_KEYS) - props)}"
		)

	valid_vectors = [
		{
			"schema": 1, "id": "easyeda-pro", "name": "EasyEDA Pro", "domain": "linux",
			"exec": "easyeda-pro/easyeda-pro", "args": ["--no-sandbox", "--gtk-version=3"],
			"gpu": ["virgl", "sw"], "gpu_args": {"sw": ["--disable-gpu"]},
			"ld_library_path": ["easyeda-pro"], "env": {"ELECTRON_DISABLE_SANDBOX": "1"},
			"icon": "easyeda-pro/icon/icon_256x256.png", "wm_class": "EasyEDA Pro",
			"mime_types": ["application/x-easyeda-pro"],
		},
		{
			"schema": 1, "id": "wps", "name": "WPS Office", "domain": "linux",
			"default_component": "wpsoffice", "default_component_with_args": "wps",
			"component_env": "WPS_APP",
			"components": {
				"wpsoffice": {"exec": "office6/wpsoffice", "label": "WPS Office"},
				"wps": {"exec": "office6/wps", "label": "Writer"},
				"et": {"exec": "office6/et", "label": "Spreadsheets"},
			},
			"gpu": ["virgl", "thunk", "sw"],
			"wm_class": "wps",
		},
		{
			"schema": 1, "id": "steam", "name": "Steam", "domain": "linux",
			"launcher": "launch-steam.sh", "hooks": {"post_quit": "cleanup-steam.sh"},
			"gpu": ["virgl", "thunk", "sw"], "wm_class": "steamwebhelper",
			"mime_types": ["x-scheme-handler/steam"],
		},
		{
			"schema": 1, "id": "rar", "name": "RAR", "domain": "android-apk",
			"apk": "app.apk", "args": ["-w", "960", "-h", "640"], "icon": "icon.png",
		},
		{
			"schema": 1, "id": "geekbench6", "name": "Geekbench 6", "domain": "linux",
			"ui": "terminal", "exec": "geekbench6",
		},
		{
			"schema": 1, "id": "weixin", "name": "WeChat", "domain": "linux",
			"exec": "app/wechat", "risk": {
				"level": "high", "confirm_required": True,
				"summary": "Account risk under binary translation.",
			},
		},
	]
	for vec in valid_vectors:
		errs, _w = mod.validate_manifest_dict(vec, app_dir=None, check_files=False)
		if errs:
			errors.append(f"valid parity vector '{vec['id']}' rejected: {errs}")

	invalid_vectors = [
		("missing_id", {"schema": 1, "name": "X", "domain": "linux", "exec": "bin/x"}),
		("reserved_id_all", {"schema": 1, "id": "all", "name": "X", "domain": "linux", "exec": "bin/x"}),
		("reserved_id_run", {"schema": 1, "id": "run", "name": "X", "domain": "linux", "exec": "bin/x"}),
		("unknown_key", {"schema": 1, "id": "x", "name": "X", "domain": "linux", "exec": "bin/x", "user_data": []}),
		("two_entries", {"schema": 1, "id": "x", "name": "X", "domain": "linux", "exec": "a", "launcher": "b"}),
		("apk_wrong_domain", {"schema": 1, "id": "x", "name": "X", "domain": "linux", "apk": "app.apk"}),
		("abs_exec", {"schema": 1, "id": "x", "name": "X", "domain": "linux", "exec": "/usr/bin/x"}),
		("dotdot_exec", {"schema": 1, "id": "x", "name": "X", "domain": "linux", "exec": "../x"}),
		("bad_gpu", {"schema": 1, "id": "x", "name": "X", "domain": "linux", "exec": "x", "gpu": ["auto"]}),
		("bad_env_name", {"schema": 1, "id": "x", "name": "X", "domain": "linux", "exec": "x", "env": {"1BAD": "v"}}),
		("bad_risk_empty", {
			"schema": 1, "id": "x", "name": "X", "domain": "linux", "exec": "x",
			"risk": {"level": "high", "confirm_required": True, "summary": ""},
		}),
		("bad_apk_shared_match", {
			"schema": 1, "id": "x", "name": "X", "domain": "android-apk", "apk": "app.apk",
			"process_match": ["atl-rootfs/lib/ld-musl-aarch64.so.1"],
		}),
	]
	for label, vec in invalid_vectors:
		errs, _w = mod.validate_manifest_dict(vec, app_dir=None, check_files=False)
		if not errs:
			errors.append(f"invalid parity vector '{label}' was unexpectedly accepted")

	return errors


def strip_fenced_code(text):
	out = []
	in_fence = False
	fence_ch = ""
	fence_len = 0
	for line in text.splitlines():
		stripped = line.lstrip()
		if not in_fence:
			m = re.match(r"^(`{3,}|~{3,})", stripped)
			if m:
				in_fence = True
				fence_ch = m.group(1)[0]
				fence_len = len(m.group(1))
				out.append("")
				continue
			out.append(line)
		else:
			if re.match(rf"^{re.escape(fence_ch)}{{{fence_len},}}\s*$", stripped):
				in_fence = False
			out.append("")
	return "\n".join(out)


def extract_schema_json_blocks(text):
	blocks = []
	lines = text.splitlines()
	i = 0
	while i < len(lines):
		if lines[i].strip() == "<!-- schema: app.json -->":
			j = i + 1
			while j < len(lines) and not lines[j].strip():
				j += 1
			if j < len(lines) and re.match(r"^```json\s*$", lines[j].strip()):
				start_line = j + 2
				buf = []
				j += 1
				while j < len(lines) and not re.match(r"^```\s*$", lines[j].strip()):
					buf.append(lines[j])
					j += 1
				blocks.append((start_line, "\n".join(buf)))
				i = j
		i += 1
	return blocks


def check_runbooks(mod):
	errors = []
	link_re = re.compile(r"!?\[[^\]]*\]\(([^)]+)\)")
	md_files = sorted(APP_DIR.rglob("*.md"))
	json_block_count = 0

	for md in md_files:
		rel = md.relative_to(ROOT)
		text = md.read_text(encoding="utf-8")

		# Check relative Markdown links outside fenced code blocks.
		plain = strip_fenced_code(text)
		for m in link_re.finditer(plain):
			raw = m.group(1).strip()
			if raw.startswith("<") and raw.endswith(">"):
				raw = raw[1:-1].strip()
			target = raw.split()[0]
			if not target or target.startswith("#"):
				continue
			parsed = urlsplit(target)
			if parsed.scheme in ("http", "https", "mailto"):
				continue
			dest = (md.parent / unquote(parsed.path)).resolve()
			if not dest.exists():
				errors.append(f"broken relative link in {rel}: '{target}'")

		# Validate annotated app.json blocks.
		blocks = extract_schema_json_blocks(text)
		for lineno, payload in blocks:
			json_block_count += 1
			try:
				obj = json.loads(payload)
			except json.JSONDecodeError as exc:
				errors.append(f"invalid JSON in {rel}:{lineno}: {exc}")
				continue
			errs, _w = mod.validate_manifest_dict(obj, app_dir=None, check_files=False)
			for e in errs:
				errors.append(f"schema violation in {rel}:{lineno}: {e}")

	# High-risk gate check for app/weixin.md.
	weixin_md = APP_DIR / "weixin.md"
	if not weixin_md.is_file():
		errors.append("missing app/weixin.md")
	else:
		wtxt = weixin_md.read_text(encoding="utf-8")
		if "[!CAUTION]" not in wtxt or "AGENT CONFIRMATION REQUIRED" not in wtxt:
			errors.append("app/weixin.md must preserve [!CAUTION] and AGENT CONFIRMATION REQUIRED banner")
		wblocks = extract_schema_json_blocks(wtxt)
		if wblocks:
			try:
				wobj = json.loads(wblocks[0][1])
				if not (isinstance(wobj.get("risk"), dict) and wobj["risk"].get("confirm_required") is True):
					errors.append("app/weixin.md app.json example must set risk.confirm_required=true")
			except json.JSONDecodeError:
				pass

	return errors, len(md_files), json_block_count


def check_site_apps_js():
	errors = []
	if not SITE_APPS_JS.is_file():
		return errors
	text = SITE_APPS_JS.read_text(encoding="utf-8")
	for m in re.finditer(r'runbook:\s*"([^"]+)"', text):
		target = ROOT / m.group(1)
		if not target.is_file():
			errors.append(f"docs/site/data/apps.js references missing runbook '{m.group(1)}'")
	return errors


def check_subcmd_parity():
	errors = []
	if not SUBCMD_DEF.is_file():
		return errors
	def_text = SUBCMD_DEF.read_text(encoding="utf-8")
	subcmds = re.findall(r'C64_SUBCMD\(\s*"([a-z0-9-]+)"', def_text)
	if not subcmds:
		errors.append("src/cli/subcmd.def declares zero C64_SUBCMD entries")
		return errors

	if CLI_DOC.is_file():
		cli_text = CLI_DOC.read_text(encoding="utf-8")
		for sc in subcmds:
			if f"`craft64-{sc}`" not in cli_text or f"`{sc}`" not in cli_text:
				errors.append(f"docs/cli.md missing subcommand documentation for '{sc}' / 'craft64-{sc}'")

	comp_files = [
		ROOT / "tools/completions/craft64.bash",
		ROOT / "tools/completions/_craft64",
		ROOT / "tools/completions/craft64.fish",
	]
	for cf in comp_files:
		if not cf.is_file():
			continue
		ctext = cf.read_text(encoding="utf-8")
		for sc in subcmds:
			if sc not in ctext:
				errors.append(f"{cf.relative_to(ROOT)} missing subcommand '{sc}'")
	return errors


def main():
	mod = load_craft64_app_module()
	errors = []
	errors.extend(check_schema_and_parity(mod))
	rb_errs, md_count, json_count = check_runbooks(mod)
	errors.extend(rb_errs)
	errors.extend(check_site_apps_js())
	errors.extend(check_subcmd_parity())

	if errors:
		for e in errors:
			print(f"app-check FAIL: {e}", file=sys.stderr)
		return 1

	print(f"app-check passed ({md_count} runbooks, {json_count} app.json blocks, schema parity OK)")
	return 0


if __name__ == "__main__":
	sys.exit(main())
