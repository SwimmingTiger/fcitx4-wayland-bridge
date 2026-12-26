VERSION ?= 0.2.1
TOPDIR := $(CURDIR)
BUILD := $(TOPDIR)/build
BIN := $(BUILD)/fcitx4-wayland-bridge
TEST_BUILD := $(BUILD)/tests
TEST_SERVER_HEADER := $(TEST_BUILD)/input-method-unstable-v1-server-protocol.h
TEST_SERVER := $(TEST_BUILD)/mock-input-method-server
TEST_FAKE := $(TEST_BUILD)/fake-fcitx
TEST_CANDIDATE := $(TEST_BUILD)/fake-candidate-window

PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
APPSDIR ?= $(DATADIR)/applications
DOCDIR ?= $(DATADIR)/doc/fcitx4-wayland-bridge

CC ?= cc
PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner

PROTOCOL_XML := protocols/input-method-unstable-v1.xml
PROTOCOL_HEADER := $(BUILD)/input-method-unstable-v1-client-protocol.h
PROTOCOL_SOURCE := $(BUILD)/input-method-unstable-v1-protocol.c
PROTOCOL_OBJECT := $(BUILD)/input-method-unstable-v1-protocol.o

PKGS := wayland-client xkbcommon glib-2.0 gio-2.0 x11
CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE \
	-DPROJECT_VERSION=\"$(VERSION)\" \
	-fPIE \
	$(shell $(PKG_CONFIG) --cflags $(PKGS))
LDFLAGS += -pie -Wl,-z,now -Wl,--as-needed
LIBS := $(shell $(PKG_CONFIG) --libs $(PKGS))

.PHONY: all clean install check check-fcitx check-integration tests

all: $(BIN)

$(BUILD):
	mkdir -p $@

$(PROTOCOL_HEADER): $(PROTOCOL_XML) | $(BUILD)
	$(WAYLAND_SCANNER) client-header $< $@

$(PROTOCOL_SOURCE): $(PROTOCOL_XML) | $(BUILD)
	$(WAYLAND_SCANNER) private-code $< $@

$(PROTOCOL_OBJECT): $(PROTOCOL_SOURCE) $(PROTOCOL_HEADER)
	$(CC) $(CFLAGS) -I$(BUILD) -c $< -o $@

$(BIN): src/fcitx4-wayland-bridge.c $(PROTOCOL_HEADER) $(PROTOCOL_OBJECT) | $(BUILD)
	$(CC) $(CFLAGS) -I$(BUILD) -c src/fcitx4-wayland-bridge.c -o $(BUILD)/fcitx4-wayland-bridge.o
	$(CC) $(LDFLAGS) $(BUILD)/fcitx4-wayland-bridge.o $(PROTOCOL_OBJECT) $(LIBS) -o $@

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(BINDIR)/fcitx4-wayland-bridge
	install -Dm644 data/fcitx4-wayland-bridge.desktop \
		$(DESTDIR)$(APPSDIR)/fcitx4-wayland-bridge.desktop
	install -Dm755 scripts/fcitx4-wayland-bridge-setup \
		$(DESTDIR)$(BINDIR)/fcitx4-wayland-bridge-setup
	install -Dm644 README.md $(DESTDIR)$(DOCDIR)/README.md
	install -Dm644 LICENSE $(DESTDIR)$(DOCDIR)/LICENSE
	install -Dm644 docs/ARCHITECTURE.md $(DESTDIR)$(DOCDIR)/ARCHITECTURE.md
	install -Dm644 docs/TESTING.md $(DESTDIR)$(DOCDIR)/TESTING.md

check: $(BIN)
	$(BIN) --version
	$(BIN) --help >/dev/null

check-fcitx: $(BIN)
	$(BIN) --check-fcitx

tests: $(TEST_FAKE) $(TEST_SERVER) $(TEST_CANDIDATE)

$(TEST_BUILD): | $(BUILD)
	mkdir -p $@

$(TEST_SERVER_HEADER): $(PROTOCOL_XML) | $(TEST_BUILD)
	$(WAYLAND_SCANNER) server-header $< $@

$(TEST_SERVER): tests/mock-input-method-server.c $(TEST_SERVER_HEADER) $(PROTOCOL_OBJECT) | $(TEST_BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -I$(TEST_BUILD) \
		tests/mock-input-method-server.c $(PROTOCOL_OBJECT) \
		$(shell $(PKG_CONFIG) --libs wayland-server xkbcommon) -o $@

$(TEST_FAKE): tests/fake-fcitx.c | $(TEST_BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) tests/fake-fcitx.c \
		$(shell $(PKG_CONFIG) --libs gio-2.0 glib-2.0) -o $@

$(TEST_CANDIDATE): tests/fake-candidate-window.c | $(TEST_BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) tests/fake-candidate-window.c \
		$(shell $(PKG_CONFIG) --libs x11) -o $@

check-integration: $(BIN) tests
	$(CURDIR)/tests/run-integration.sh

clean:
	rm -rf $(BUILD)
