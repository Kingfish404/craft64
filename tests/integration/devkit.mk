.DEFAULT_GOAL := help
PACKAGE_ROOT ?= $(CURDIR)
CRAFT64_BIN ?= $(PACKAGE_ROOT)/bin/craft64
CRAFT64_INSTRUCTION_LIMIT_ARG = $(if $(CRAFT64_INSTRUCTION_LIMIT),--max-instructions $(CRAFT64_INSTRUCTION_LIMIT))
GUEST ?= $(PACKAGE_ROOT)/fixtures/hello
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
LIBEXECDIR ?= $(PREFIX)/libexec/craft64
LIBDIR ?= $(PREFIX)/lib
INCLUDEDIR ?= $(PREFIX)/include
DATADIR ?= $(PREFIX)/share/craft64
BINFMTDIR ?= $(if $(filter /usr,$(PREFIX)),/usr/lib/binfmt.d,$(PREFIX)/lib/binfmt.d)
.PHONY: help verify smoke run bench coremark embench neon startup install uninstall install-binfmt uninstall-binfmt
help:
	@echo 'verify  smoke  run [GUEST=... GUEST_ARGS=...]  install [PREFIX=...]  install-binfmt  uninstall-binfmt  bench  coremark  embench  neon  startup'
verify:
	@cd "$(PACKAGE_ROOT)" && sha256sum --strict --quiet -c SHA256SUMS
smoke: verify
	@PACKAGE_ROOT="$(PACKAGE_ROOT)" CRAFT64_INSTRUCTION_LIMIT="$(CRAFT64_INSTRUCTION_LIMIT)" "$(PACKAGE_ROOT)/tests/integration/rv64-smoke.sh"
run:
	@"$(CRAFT64_BIN)" $(CRAFT64_ARGS) $(CRAFT64_INSTRUCTION_LIMIT_ARG) --rootfs "$(PACKAGE_ROOT)/rootfs" -- "$(GUEST)" $(GUEST_ARGS)
install:
	@install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(LIBEXECDIR)" "$(DESTDIR)$(LIBDIR)" "$(DESTDIR)$(INCLUDEDIR)/craft64" "$(DESTDIR)$(DATADIR)" "$(DESTDIR)$(BINFMTDIR)"
	@install -m755 "$(PACKAGE_ROOT)/bin/craft64" "$(PACKAGE_ROOT)/bin/craft64-static" "$(PACKAGE_ROOT)/bin/craft64-compiler-worker" "$(DESTDIR)$(BINDIR)/"
	@install -m755 "$(PACKAGE_ROOT)/libexec/craft64/craft64-app" "$(DESTDIR)$(LIBEXECDIR)/craft64-app"
	@install -m644 "$(PACKAGE_ROOT)/lib/libcraft64.a" "$(DESTDIR)$(LIBDIR)/"
	@install -m644 "$(PACKAGE_ROOT)"/include/craft64/*.h "$(DESTDIR)$(INCLUDEDIR)/craft64/"
	@install -m644 "$(PACKAGE_ROOT)/share/craft64/app-schema.json" "$(DESTDIR)$(DATADIR)/app-schema.json"
	@install -m644 "$(PACKAGE_ROOT)/share/craft64/craft64_app_pkg.py" "$(DESTDIR)$(DATADIR)/craft64_app_pkg.py"
	@rm -rf "$(DESTDIR)$(DATADIR)/rootfs" && cp -a "$(PACKAGE_ROOT)/rootfs" "$(DESTDIR)$(DATADIR)/rootfs"
	@sed 's|/usr/bin/craft64|$(BINDIR)/craft64|g' "$(PACKAGE_ROOT)/share/binfmt.d/craft64-aarch64.conf" > "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"
	@chmod 644 "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf"
	@echo "Installed craft64 to $(DESTDIR)$(PREFIX)"
uninstall:
	@rm -f "$(DESTDIR)$(BINDIR)/craft64" "$(DESTDIR)$(BINDIR)/craft64-static" "$(DESTDIR)$(BINDIR)/craft64-compiler-worker" "$(DESTDIR)$(LIBEXECDIR)/craft64-app"
	@rm -f "$(DESTDIR)$(LIBDIR)/libcraft64.a" "$(DESTDIR)$(BINFMTDIR)/craft64-aarch64.conf" "$(DESTDIR)$(DATADIR)/app-schema.json" "$(DESTDIR)$(DATADIR)/craft64_app_pkg.py"
	@rm -rf "$(DESTDIR)$(INCLUDEDIR)/craft64" "$(DESTDIR)$(DATADIR)/rootfs"
install-binfmt:
	@"$(PACKAGE_ROOT)/bin/craft64" binfmt register --interpreter "$(BINDIR)/craft64" --flags POCF --systemd
uninstall-binfmt:
	@"$(PACKAGE_ROOT)/bin/craft64" binfmt unregister --systemd
bench coremark embench neon startup:
	@BUILD_ROOT="$(PACKAGE_ROOT)" CRAFT64_BIN="$(CRAFT64_BIN)" "$(PACKAGE_ROOT)/tests/bench/$(if $(filter bench,$@),record,$@).sh"
