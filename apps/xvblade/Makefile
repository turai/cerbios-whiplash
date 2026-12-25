# Shared install step for distribution packages (Arch PKGBUILD, debian/rules).
PREFIX ?= /usr
DESTDIR ?=
CARGO ?= cargo

build:
	$(CARGO) build --release --locked --offline

install:
	install -Dm755 target/release/xvblade $(DESTDIR)$(PREFIX)/bin/xvblade
	install -Dm755 target/release/xvbx $(DESTDIR)$(PREFIX)/bin/xvbx
	install -Dm644 packaging/xvblade.service $(DESTDIR)$(PREFIX)/lib/systemd/system/xvblade.service
	install -Dm644 packaging/xvblade.conf $(DESTDIR)/etc/xvblade.conf
	install -Dm644 README.md $(DESTDIR)$(PREFIX)/share/doc/xvblade/README.md
	install -Dm644 LICENSE $(DESTDIR)$(PREFIX)/share/licenses/xvblade/LICENSE

dist:
	tar --exclude=./target --exclude=./.git --transform="s,^\.,xvblade-$(VERSION)," -czf target/xvblade-$(VERSION).tar.gz . && echo target/xvblade-$(VERSION).tar.gz

VERSION = $(shell sed -n 's/^version = "\(.*\)"/\1/p' Cargo.toml)

.PHONY: build install dist
