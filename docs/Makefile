# CRaft64 GitHub Pages Website — Build, Validation & Local Preview
.DEFAULT_GOAL := help

PYTHON ?= python3
NODE ?= node
CHROME ?= $(shell command -v google-chrome || command -v chromium-browser || command -v chromium)

HOST ?= 127.0.0.1
PORT ?= 8000
OUT_DIR ?= /tmp/craft64-docs-preview

PAGES := index.html apps.html

.PHONY: help build check preview serve screenshots clean

help:
	@printf 'CRaft64 Website Targets (run from docs/ or with make -C docs <target>):\n'
	@printf '  make build        Validate HTML links, JS syntax, Tab indentation, and .nojekyll\n'
	@printf '  make check        Run build + repo names.sh and hygiene.sh gates\n'
	@printf '  make preview      Serve docs/ locally at http://%s:%s/ (alias: serve)\n' '$(HOST)' '$(PORT)'
	@printf '  make screenshots  Capture headless browser previews into %s\n' '$(OUT_DIR)'
	@printf '  make clean        Remove temporary preview screenshots (%s)\n' '$(OUT_DIR)'
	@printf '\nVariables:\n'
	@printf '  HOST=%s  PORT=%s  OUT_DIR=%s\n' '$(HOST)' '$(PORT)' '$(OUT_DIR)'

define VALIDATE_PY
from pathlib import Path
import json, os, re, shutil, subprocess
import xml.etree.ElementTree as ET

root = Path(".")
pages = sorted(root.glob("*.html"))
jss = sorted((root / "site").rglob("*.js"))
csss = sorted((root / "site").rglob("*.css"))
assert pages, "no HTML pages found in docs/"

for required in ("llms.txt", "robots.txt", "sitemap.xml"):
	if not (root / required).is_file():
		raise SystemExit(f"Missing docs/{required}")
ET.fromstring((root / "sitemap.xml").read_text(encoding="utf-8"))

links = 0
schemas = 0
ld_re = re.compile(r'<script\s+type="application/ld\+json">(.*?)</script>', re.S)
for page in pages:
	text = page.read_text(encoding="utf-8")
	for attr, val in re.findall(r'\b(href|src)="([^"]+)"', text):
		if val.startswith(("http://", "https://", "#", "mailto:")):
			continue
		target = (page.parent / val.split("#")[0].split("?")[0]).resolve()
		if not target.exists():
			raise SystemExit(f"{page}: broken local {attr}=\"{val}\"")
		links += 1
	blocks = ld_re.findall(text)
	if not blocks:
		raise SystemExit(f"{page}: missing application/ld+json schema.org block")
	for raw in blocks:
		obj = json.loads(raw)
		if obj.get("@context") != "https://schema.org":
			raise SystemExit(f"{page}: invalid JSON-LD @context")
		schemas += 1

node = shutil.which(os.environ.get("NODE", "node"))
if node:
	for js in jss:
		res = subprocess.run([node, "--check", str(js)], capture_output=True, text=True)
		if res.returncode != 0:
			raise SystemExit(f"JS syntax error in {js}:\n{res.stderr}")

for path in [*jss, *csss]:
	for idx, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
		if not line or line.lstrip().startswith("*"):
			continue
		lead = line[:len(line) - len(line.lstrip(" \t"))]
		if " " in lead:
			raise SystemExit(f"Space indentation forbidden in {path}:{idx} (use Tabs)")

mode = f"{len(jss)} JS verified via node" if node else f"{len(jss)} JS (node not found)"
print(f"Website build check passed: {len(pages)} pages, {links} local assets, {schemas} JSON-LD schemas, llms.txt/sitemap.xml, {len(csss)} CSS, {mode}")
endef
export VALIDATE_PY

build:
	@test -f .nojekyll || { printf 'Missing docs/.nojekyll\n' >&2; exit 1; }
	@NODE='$(NODE)' $(PYTHON) -c "$$VALIDATE_PY"

check: build
	@../tools/check/names.sh
	@../tools/check/hygiene.sh

preview: build
	@printf 'Serving CRaft64 website at http://%s:%s/ (Ctrl+C to stop)\n' '$(HOST)' '$(PORT)'
	@$(PYTHON) -m http.server '$(PORT)' --bind '$(HOST)'

serve: preview

screenshots: build
	@test -n '$(CHROME)' || { printf 'No Chrome/Chromium binary found (set CHROME=...)\n' >&2; exit 1; }
	@mkdir -p '$(OUT_DIR)'
	@for page in $(PAGES); do \
		name=$${page%.html}; \
		'$(CHROME)' --headless=new --disable-gpu --no-sandbox \
			--window-size=1440,1400 \
			--screenshot='$(OUT_DIR)'/"$$name.png" \
			"file://$(CURDIR)/$$page" 2>/dev/null; \
		printf 'Captured %s/%s.png\n' '$(OUT_DIR)' "$$name"; \
	done

clean:
	@rm -rf '$(OUT_DIR)'
	@printf 'Cleaned %s\n' '$(OUT_DIR)'
