.DEFAULT_GOAL := help
PACKAGE_ROOT ?= $(CURDIR)
CRAFT64_BIN ?= $(PACKAGE_ROOT)/bin/craft64
CRAFT64_INSTRUCTION_LIMIT_ARG = $(if $(CRAFT64_INSTRUCTION_LIMIT),--max-instructions $(CRAFT64_INSTRUCTION_LIMIT))
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
LIBEXECDIR ?= $(PREFIX)/libexec/craft64
LIBDIR ?= $(PREFIX)/lib
INCLUDEDIR ?= $(PREFIX)/include
DATADIR ?= $(PREFIX)/share/craft64
BASHCOMPDIR ?= $(PREFIX)/share/bash-completion/completions
ZSHCOMPDIR ?= $(PREFIX)/share/zsh/site-functions
FISHCOMPDIR ?= $(PREFIX)/share/fish/completions
BINFMTDIR ?= $(if $(filter /usr,$(PREFIX)),/usr/lib/binfmt.d,$(PREFIX)/lib/binfmt.d)
.PHONY: help verify run install uninstall install-binfmt uninstall-binfmt
help:
	@echo 'verify  run GUEST=/path/to/aarch64-bin [GUEST_ARGS=...]  install [PREFIX=...]  uninstall [PREFIX=...]  install-binfmt  uninstall-binfmt'
verify:
	@cd "$(PACKAGE_ROOT)" && sha256sum --strict --quiet -c SHA256SUMS
run:
	@if [ -z "$(GUEST)" ]; then echo 'Set GUEST=/path/to/aarch64-binary' >&2; exit 2; fi
	@"$(CRAFT64_BIN)" $(CRAFT64_ARGS) $(CRAFT64_INSTRUCTION_LIMIT_ARG) --rootfs "$(PACKAGE_ROOT)/rootfs" -- "$(GUEST)" $(GUEST_ARGS)
install:
	@install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(LIBEXECDIR)" "$(DESTDIR)$(LIBDIR)" \
		"$(DESTDIR)$(INCLUDEDIR)/craft64" "$(DESTDIR)$(DATADIR)" \
		"$(DESTDIR)$(BASHCOMPDIR)" "$(DESTDIR)$(ZSHCOMPDIR)" "$(DESTDIR)$(FISHCOMPDIR)"
	@install -m755 "$(PACKAGE_ROOT)/bin/craft64" "$(PACKAGE_ROOT)/bin/craft64-static" \
		"$(PACKAGE_ROOT)/bin/craft64-compiler-worker" "$(DESTDIR)$(BINDIR)/"
	@install -m755 "$(PACKAGE_ROOT)/libexec/craft64/craft64-app" "$(DESTDIR)$(LIBEXECDIR)/craft64-app"
	@install -m644 "$(PACKAGE_ROOT)/lib/libcraft64.a" "$(DESTDIR)$(LIBDIR)/"
	@install -m644 "$(PACKAGE_ROOT)"/include/craft64/*.h "$(DESTDIR)$(INCLUDEDIR)/craft64/"
	@install -m644 "$(PACKAGE_ROOT)/share/craft64/app-schema.json" "$(DESTDIR)$(DATADIR)/app-schema.json"
	@install -m644 "$(PACKAGE_ROOT)/share/craft64/craft64_app_pkg.py" "$(DESTDIR)$(DATADIR)/craft64_app_pkg.py"
	@install -m644 "$(PACKAGE_ROOT)/share/bash-completion/completions/craft64" "$(DESTDIR)$(BASHCOMPDIR)/craft64"
	@install -m644 "$(PACKAGE_ROOT)/share/zsh/site-functions/_craft64" "$(DESTDIR)$(ZSHCOMPDIR)/_craft64"
	@install -m644 "$(PACKAGE_ROOT)/share/fish/completions/craft64.fish" "$(DESTDIR)$(FISHCOMPDIR)/craft64.fish"
	@rm -rf "$(DESTDIR)$(DATADIR)/rootfs" && cp -a "$(PACKAGE_ROOT)/rootfs" "$(DESTDIR)$(DATADIR)/rootfs"
	@if [ -f "$(PACKAGE_ROOT)/share/binfmt.d/craft64-aarch64.conf" ] && [ "$$(uname -m)" != "aarch64" ]; then \
		install -d "$(DESTDIR)$(BINFMTDIR)"; \
		sed 's|/usr/bin/craft64|$(BINDIR)/craft64|g' "$(PACKAGE_ROOT)/share/binfmt.d/craft64-aarch64.conf" \
			> "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"; \
		chmod 644 "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"; \
	fi
	@echo "Installed craft64 to $(DESTDIR)$(PREFIX)"
uninstall:
	@rm -f "$(DESTDIR)$(BINDIR)/craft64" "$(DESTDIR)$(BINDIR)/craft64-static" \
		"$(DESTDIR)$(BINDIR)/craft64-compiler-worker" \
		"$(DESTDIR)$(LIBEXECDIR)/craft64-app" \
		"$(DESTDIR)$(DATADIR)/app-schema.json" "$(DESTDIR)$(DATADIR)/craft64_app_pkg.py" \
		"$(DESTDIR)$(BASHCOMPDIR)/craft64" "$(DESTDIR)$(ZSHCOMPDIR)/_craft64" \
		"$(DESTDIR)$(FISHCOMPDIR)/craft64.fish" \
		"$(DESTDIR)$(LIBDIR)/libcraft64.a" "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"
	@rm -rf "$(DESTDIR)$(INCLUDEDIR)/craft64" "$(DESTDIR)$(DATADIR)/rootfs"
install-binfmt:
	@if [ "$$(uname -m)" = "aarch64" ] && [ "$${FORCE_BINFMT:-0}" != "1" ]; then \
		echo "Refusing to register AArch64 ELF binfmt_misc on an AArch64 host (set FORCE_BINFMT=1 to override)." >&2; \
		exit 1; \
	fi
	@"$(PACKAGE_ROOT)/bin/craft64" binfmt register --interpreter "$(BINDIR)/craft64" --flags POCF --systemd
uninstall-binfmt:
	@"$(PACKAGE_ROOT)/bin/craft64" binfmt unregister --systemd
