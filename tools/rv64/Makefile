.DEFAULT_GOAL := help
PACKAGE_ROOT ?= $(CURDIR)
CRAFT64_BIN ?= $(PACKAGE_ROOT)/bin/craft64
CRAFT64_INSTRUCTION_LIMIT_ARG = $(if $(CRAFT64_INSTRUCTION_LIMIT),--max-instructions $(CRAFT64_INSTRUCTION_LIMIT))
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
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
	@install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(LIBDIR)" "$(DESTDIR)$(INCLUDEDIR)/craft64" \
		"$(DESTDIR)$(DATADIR)" "$(DESTDIR)$(BINFMTDIR)" \
		"$(DESTDIR)$(BASHCOMPDIR)" "$(DESTDIR)$(ZSHCOMPDIR)" "$(DESTDIR)$(FISHCOMPDIR)"
	@install -m755 "$(PACKAGE_ROOT)/bin/craft64" "$(PACKAGE_ROOT)/bin/craft64-static" \
		"$(PACKAGE_ROOT)/bin/craft64-compiler-worker" "$(PACKAGE_ROOT)/bin/craft64-binfmt" \
		"$(PACKAGE_ROOT)/bin/craft64-app" "$(PACKAGE_ROOT)/bin/craft64-shell" \
		"$(PACKAGE_ROOT)/bin/craft64-desktop-register" "$(PACKAGE_ROOT)/bin/craft64-appctl" \
		"$(DESTDIR)$(BINDIR)/"
	@install -m644 "$(PACKAGE_ROOT)/lib/libcraft64.a" "$(DESTDIR)$(LIBDIR)/"
	@install -m644 "$(PACKAGE_ROOT)"/include/craft64/*.h "$(DESTDIR)$(INCLUDEDIR)/craft64/"
	@install -m644 "$(PACKAGE_ROOT)/share/craft64/app-schema.json" "$(DESTDIR)$(DATADIR)/app-schema.json"
	@install -m644 "$(PACKAGE_ROOT)/share/craft64/craft64_app_pkg.py" "$(DESTDIR)$(DATADIR)/craft64_app_pkg.py"
	@install -m644 "$(PACKAGE_ROOT)/share/bash-completion/completions/craft64" "$(DESTDIR)$(BASHCOMPDIR)/craft64"
	@install -m644 "$(PACKAGE_ROOT)/share/zsh/site-functions/_craft64" "$(DESTDIR)$(ZSHCOMPDIR)/_craft64"
	@install -m644 "$(PACKAGE_ROOT)/share/fish/completions/craft64.fish" "$(DESTDIR)$(FISHCOMPDIR)/craft64.fish"
	@rm -rf "$(DESTDIR)$(DATADIR)/rootfs" && cp -a "$(PACKAGE_ROOT)/rootfs" "$(DESTDIR)$(DATADIR)/rootfs"
	@"$(PACKAGE_ROOT)/bin/craft64-binfmt" systemd-conf --interpreter "$(BINDIR)/craft64" --flags POCF > "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"
	@chmod 644 "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"
	@echo "Installed craft64 to $(DESTDIR)$(PREFIX)"
uninstall:
	@rm -f "$(DESTDIR)$(BINDIR)/craft64" "$(DESTDIR)$(BINDIR)/craft64-static" \
		"$(DESTDIR)$(BINDIR)/craft64-compiler-worker" "$(DESTDIR)$(BINDIR)/craft64-binfmt" \
		"$(DESTDIR)$(BINDIR)/craft64-app" "$(DESTDIR)$(BINDIR)/craft64-shell" \
		"$(DESTDIR)$(BINDIR)/craft64-desktop-register" "$(DESTDIR)$(BINDIR)/craft64-appctl" \
		"$(DESTDIR)$(DATADIR)/app-schema.json" "$(DESTDIR)$(DATADIR)/craft64_app_pkg.py" \
		"$(DESTDIR)$(BASHCOMPDIR)/craft64" "$(DESTDIR)$(ZSHCOMPDIR)/_craft64" \
		"$(DESTDIR)$(FISHCOMPDIR)/craft64.fish" \
		"$(DESTDIR)$(LIBDIR)/libcraft64.a" "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"
	@rm -rf "$(DESTDIR)$(INCLUDEDIR)/craft64" "$(DESTDIR)$(DATADIR)/rootfs"
install-binfmt:
	@"$(PACKAGE_ROOT)/bin/craft64-binfmt" register --interpreter "$(BINDIR)/craft64" --flags POCF --systemd
uninstall-binfmt:
	@"$(PACKAGE_ROOT)/bin/craft64-binfmt" unregister --systemd
