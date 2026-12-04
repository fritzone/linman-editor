CXX      ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra
SDL_CFLAGS := $(shell sdl2-config --cflags)
SDL_LIBS   := $(shell sdl2-config --libs) -lSDL2_ttf -lSDL2_image
PREFIX   ?= $(HOME)/.local

lmedit: lmedit.cpp lmedit_icon.h
	$(CXX) $(CXXFLAGS) $(SDL_CFLAGS) lmedit.cpp -o lmedit $(SDL_LIBS)

# The window icon is compiled in from lmedit.svg.
lmedit_icon.h: lmedit.svg
	{ echo 'static const char ICON_SVG[] = R"SVG('; cat lmedit.svg; echo ')SVG";'; } > $@

# Puts lmedit in the desktop menu (with its icon) for the current user.
install: lmedit
	install -Dm755 lmedit $(PREFIX)/bin/lmedit
	install -Dm644 lmedit.svg $(PREFIX)/share/icons/hicolor/scalable/apps/lmedit.svg
	sed 's|@BIN@|$(PREFIX)/bin/lmedit|' lmedit.desktop.in > $(PREFIX)/share/applications/lmedit.desktop
	-gtk-update-icon-cache -q $(PREFIX)/share/icons/hicolor 2>/dev/null
	-update-desktop-database -q $(PREFIX)/share/applications 2>/dev/null

clean:
	rm -f lmedit lmedit_icon.h

.PHONY: clean install
