# Out-of-tree VLC plugin build.
#
# Validated on Windows/MSYS2/mingw-w64 against a real VLC 3.0.2 SDK: this
# exact Makefile (mingw-w64 branch below) has built and linked skp_demux
# repeatedly across the whole Phase 0-4 development/debugging arc -- see
# BUILD_AND_TEST.md for the out-of-tree build shims this required
# (N_()/poll()-via-WSAPoll(), MODULE_STRING/VLC_MODULE_NAME, .o-before-
# -lvlccore link ordering).
#
# The Linux and macOS branches below are NOT yet validated against a real
# build on those platforms -- OS auto-detection picks a plausible plugin
# extension, linker flags, and default install path per platform, but the
# macOS values in particular are written from documentation only. macOS's
# exact plugin-bundle linking convention (-bundle vs -shared, -undefined
# dynamic_lookup) is one of the things a real macOS build would need to
# confirm empirically before trusting it. See BUILD_AND_TEST_MACOS.md's
# "Unverified" callouts.
#
# Override VLC_PLUGIN_DEST / PLUGIN_EXT on the command line if the guesses
# below don't match your setup, e.g.:
#   make install VLC_PLUGIN_DEST="$HOME/Library/Application Support/org.videolan.vlc/plugins/demux"

CC ?= cc
UNAME_S := $(shell uname -s)

SRCS = src/skp_demux.c src/skp_header.c src/skp_substream.c src/skp_esout.c
OBJS = $(SRCS:.c=.o)

# Fail fast with a clear message rather than a wall of undefined-macro
# compiler errors if PKG_CONFIG_PATH isn't set up yet -- this is exactly
# the kind of "toolchain problem, not logic problem" Phase 0 exists to
# catch early.
PKGCONFIG_CHECK := $(shell pkg-config --exists vlc-plugin && echo yes)
ifneq ($(PKGCONFIG_CHECK),yes)
$(warning pkg-config could not find "vlc-plugin" -- set PKG_CONFIG_PATH to \
point at a real VLC SDK's pkgconfig directory before running make. On \
macOS this means building VLC itself from source first -- there is no \
downloadable SDK archive like Windows has. See BUILD_AND_TEST_MACOS.md.)
endif

VLC_PLUGIN_CFLAGS := $(shell pkg-config --cflags vlc-plugin)
VLC_PLUGIN_LIBS   := $(shell pkg-config --libs vlc-plugin)

ifeq ($(UNAME_S),Darwin)
    PLUGIN_EXT      ?= dylib
    # macOS loadable modules are conventionally built as -bundle, not
    # -shared -- Phase 0 should confirm this is actually what VLC's own
    # macOS plugin loader expects for out-of-tree modules before trusting
    # it for real. -undefined dynamic_lookup defers libvlccore symbol
    # resolution to load time, matching how VLC itself dlopen()s plugins.
    LDFLAGS         = -bundle -undefined dynamic_lookup $(VLC_PLUGIN_LIBS)
    VLC_PLUGIN_DEST ?= $(HOME)/Library/Application Support/org.videolan.vlc/plugins/demux
else ifeq ($(UNAME_S),Linux)
    PLUGIN_EXT      ?= so
    LDFLAGS         = -shared -Wl,--no-undefined $(VLC_PLUGIN_LIBS)
    VLC_PLUGIN_DEST ?= $(HOME)/.local/share/vlc/plugins/demux
else
    # Assume MSYS2/mingw-w64 (Windows). MODULE_STRING/VLC_MODULE_NAME and
    # _WIN32_WINNT are required manually for out-of-tree builds -- see
    # https://wiki.videolan.org/OutOfTreeCompile/ and the Phase 0 notes in
    # BUILD_AND_TEST.md. -lws2_32 is needed for the winsock2.h/WSAPoll
    # shim in src/skp_demux.c.
    PLUGIN_EXT      ?= dll
    CPPFLAGS        += -D_WIN32_WINNT=0x0601 \
                        -DMODULE_STRING='"skp_demux"' -DVLC_MODULE_NAME=skp_demux
    LDFLAGS         = -shared -Wl,--no-undefined $(VLC_PLUGIN_LIBS) -lws2_32
    VLC_PLUGIN_DEST ?= /c/Program Files/VideoLAN/VLC/plugins/demux
endif

PLUGIN = libskp_plugin.$(PLUGIN_EXT)

CFLAGS = -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2 -fPIC \
         $(CPPFLAGS) $(VLC_PLUGIN_CFLAGS)

all: $(PLUGIN)

$(PLUGIN): $(OBJS)
	$(CC) $(OBJS) $(LDFLAGS) -o $@

%.o: %.c src/skp_header.h src/skp_substream.h src/skp_esout.h
	$(CC) $(CFLAGS) -c $< -o $@

install: $(PLUGIN)
	mkdir -p "$(VLC_PLUGIN_DEST)"
	cp $(PLUGIN) "$(VLC_PLUGIN_DEST)/"
	@echo ""
	@echo "Installed to: $(VLC_PLUGIN_DEST)/$(PLUGIN)"
ifeq ($(UNAME_S),Darwin)
	@echo "On macOS, prefer pointing VLC at this via the VLC_PLUGIN_PATH"
	@echo "environment variable instead of copying into VLC.app's own"
	@echo "bundle -- writing into the app bundle invalidates its code"
	@echo "signature and can trip Gatekeeper. See BUILD_AND_TEST_MACOS.md."
else
	@echo "Now run once to force VLC to rebuild its plugin cache:"
	@echo "  vlc -vvv --reset-plugins-cache"
endif

clean:
	rm -f $(OBJS) $(PLUGIN)

.PHONY: all install clean
