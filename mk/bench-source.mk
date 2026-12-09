# Suites can share a verified input cache across independent build trees.
SOURCE_CACHE ?= $(OUT)
ARCHIVE := $(SOURCE_CACHE)/upstream.tar.gz
HISTORY := https://api.github.com/repos/$(UPSTREAM)/commits?until=$(SNAPSHOT)&per_page=1
SOURCE_URL := $(if $(COMMIT),https://codeload.github.com/$(UPSTREAM)/tar.gz/$(COMMIT),$(HISTORY))
SOURCE := $(SOURCE_CACHE)/source-$(SHA256)
STAMP := $(SOURCE)/.verified
.PHONY: verify
$(ARCHIVE):
	@mkdir -p "$(@D)"
	@set -eu; part=$$(mktemp "$@.part.XXXXXXXX"); trap 'rm -f "$$part"' EXIT; \
	    ref="$(COMMIT)"; \
	    if [ -z "$$ref" ]; then \
	        token="$${GITHUB_TOKEN:-$${GH_TOKEN:-}}"; \
	        if [ -n "$$token" ]; then \
	            ref=$$(curl -fsSL --retry 3 -H "Accept: application/vnd.github+json" -H "Authorization: Bearer $$token" "$(HISTORY)" | python3 -c 'import json,sys; print(json.load(sys.stdin)[0]["sha"])'); \
	        else \
	            ref=$$(curl -fsSL --retry 3 -H "Accept: application/vnd.github+json" "$(HISTORY)" | python3 -c 'import json,sys; print(json.load(sys.stdin)[0]["sha"])'); \
	        fi; \
	    fi; \
	    curl -fsSL --retry 3 "https://codeload.github.com/$(UPSTREAM)/tar.gz/$$ref" -o "$$part"; \
	    echo "$(SHA256)  $$part" | sha256sum -c -; mv -f "$$part" "$@"

verify: $(ARCHIVE)
	@echo "$(SHA256)  $(ARCHIVE)" | sha256sum -c -

.PHONY: source-path source-manifest
source-path:
	@printf '%s\n' "$(abspath $(SOURCE))"
source-manifest:
	@printf '%s\t%s\t%s\n' "$(SNAPSHOT)" "$(SHA256)" "$(SOURCE_URL)"

$(STAMP): $(ARCHIVE) | verify
	@set -eu; (flock -x 9; if test "$@" -nt "$(ARCHIVE)"; then exit 0; fi; \
	    mkdir -p "$(SOURCE)"; tar xzf "$(ARCHIVE)" --strip-components=1 --no-same-owner -C "$(SOURCE)"; \
	    touch "$@") 9<"$(SOURCE_CACHE)"
