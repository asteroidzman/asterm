# asterm - lean Vulkan terminal
PREFIX ?= /usr/local
CC ?= cc
PKGS = wayland-client xkbcommon vulkan freetype2 harfbuzz fontconfig libpng libjpeg zlib mpv egl
CFLAGS ?= -O2 -march=native -pipe
CFLAGS += -std=gnu17 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
          -D_GNU_SOURCE -Ibuild -Isrc $(shell pkg-config --cflags $(PKGS))
LDLIBS = $(shell pkg-config --libs $(PKGS)) -lutil -lm -lpthread

WLP = $(shell pkg-config --variable=pkgdatadir wayland-protocols)
PROTOS = $(WLP)/stable/xdg-shell/xdg-shell.xml \
         $(WLP)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml \
         $(WLP)/staging/cursor-shape/cursor-shape-v1.xml \
         $(WLP)/unstable/tablet/tablet-unstable-v2.xml \
         $(WLP)/staging/ext-background-effect/ext-background-effect-v1.xml
PROTO_H = $(patsubst %.xml,build/%-client-protocol.h,$(notdir $(PROTOS)))
PROTO_C = $(patsubst %.xml,build/%-protocol.c,$(notdir $(PROTOS)))
SHADERS = build/quad.vert.inc build/quad.frag.inc

SRC = $(wildcard src/*.c)
OBJ = $(patsubst src/%.c,build/%.o,$(SRC)) $(PROTO_C:.c=.o)

asterm: $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

build/%.o: src/%.c src/asterm.h $(PROTO_H) $(SHADERS) | build
	$(CC) $(CFLAGS) -c -o $@ $<

build/%.o: build/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

build/%-client-protocol.h: | build
	wayland-scanner client-header $(filter %/$*.xml,$(PROTOS)) $@
build/%-protocol.c: | build
	wayland-scanner private-code $(filter %/$*.xml,$(PROTOS)) $@

build/%.inc: shaders/% | build
	glslc -O -mfmt=c -o $@ $<

build:
	mkdir -p build

install: asterm
	install -Dm755 asterm $(DESTDIR)$(PREFIX)/bin/asterm
	install -Dm644 asterm.desktop $(DESTDIR)$(PREFIX)/share/applications/asterm.desktop
	install -Dm644 asterm.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/asterm.svg
	gtk-update-icon-cache -q -t $(DESTDIR)$(PREFIX)/share/icons/hicolor 2>/dev/null || true

clean:
	rm -rf build asterm

.PHONY: install clean
