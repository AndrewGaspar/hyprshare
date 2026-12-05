# hyprshare — Hyprland plugin (spike)
#
# Builds against a Hyprland SOURCE TREE checked out at exactly the commit the running compositor was
# built from (NOT /usr/include/hyprland: that belongs to stock hyprland, with different layouts).
# The tree must have been configured once so src/version.h and protocols/*.hpp exist — see README.md
# ("Preparing the headers tree") or scripts/prepare-headers.sh.

HYPRLAND_SRC ?= $(HOME)/.cache/hypxrland-worktrees/hyprshare-headers
# Alternative (for packaging): a directory holding a hypxrland hyprland.pc, e.g.
#   make HYPRLAND_PC_DIR=/usr/lib/hypxrland/pkgconfig
# takes include paths from it instead of the source tree. It is searched before $PKG_CONFIG_PATH,
# which still resolves hyprland.pc's own dependencies (aquamarine, hyprutils, ...).
HYPRLAND_PC_DIR ?=
# glaze is header-only and only reachable through some Hyprland headers; same pin as the package.
GLAZE_INCLUDE ?= $(HOME)/.cache/hyprshare-tools/glaze-b518eec7/include

CXX ?= c++

ifneq ($(strip $(HYPRLAND_PC_DIR)),)
HYPRLAND_PKG_CONFIG = PKG_CONFIG_PATH=$(HYPRLAND_PC_DIR)$(if $(PKG_CONFIG_PATH),:$(PKG_CONFIG_PATH)) pkg-config
endif

# The compositor's HYPRLAND_VERSION define: hyprland.pc's version, or the tree's VERSION file.
# Override with HYPRLAND_VERSION=x.y.z. Never hard-coded, so a new HypXRland release needs no edit here.
ifneq ($(strip $(HYPRLAND_PC_DIR)),)
HYPRLAND_VERSION ?= $(shell $(HYPRLAND_PKG_CONFIG) --modversion hyprland 2>/dev/null)
else
HYPRLAND_VERSION ?= $(shell cat $(HYPRLAND_SRC)/VERSION 2>/dev/null)
endif

# Defines that hyprland_lib is compiled with in the hypxrland package build (Release, WITH_OPENXR=ON,
# Vulkan headers present, systemd). Taken from build-pkg/compile_commands.json. HAVE_OPENXR and
# NDEBUG change what headers declare, so they must match the compositor.
HYPRLAND_DEFINES = \
	-DNDEBUG \
	-DHAVE_OPENXR=1 \
	-DHAVE_XR_VULKAN_PROBE=1 \
	-DUSES_SYSTEMD \
	-DHAS_EXECINFO \
	-DNOMINMAX \
	-DGLSLANG_IS_SHARED_LIBRARY=1 \
	'-DHYPRLAND_VERSION="$(HYPRLAND_VERSION)"' \
	'-DDATAROOTDIR="/usr/share"'

PKGS = pixman-1 libdrm pangocairo libinput libudev wayland-server xkbcommon aquamarine hyprutils hyprlang hyprgraphics hyprcursor lua

CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=gnu++26 -fPIC -fno-lto -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-narrowing -Wno-pointer-arith
ifneq ($(strip $(HYPRLAND_PC_DIR)),)
HYPRLAND_INCLUDES = $(shell $(HYPRLAND_PKG_CONFIG) --cflags hyprland)
TREE_CHECK        =
else
HYPRLAND_INCLUDES = -I$(HYPRLAND_SRC) -I$(HYPRLAND_SRC)/src -I$(HYPRLAND_SRC)/protocols
TREE_CHECK        = check-tree
endif

CPPFLAGS += $(HYPRLAND_DEFINES) \
	$(HYPRLAND_INCLUDES) \
	$(if $(wildcard $(GLAZE_INCLUDE)),-isystem $(GLAZE_INCLUDE)) \
	$(shell pkg-config --cflags $(PKGS))
# -z nodelete: the compositor keeps pointers into this .so after unload (config value names,
# decorations a hidden window only destroys once shown again, pass-element vtables). Keeping the
# image mapped makes those inert instead of dangling.
LDFLAGS += -shared -Wl,-z,nodelete
LDLIBS += $(shell pkg-config --libs lua wayland-server)

SRC = src/main.cpp src/ShareRedirector.cpp src/Glyph.cpp src/CaptureSessions.cpp src/ChangeEvent.cpp
OBJ = $(SRC:src/%.cpp=build/%.o)
# Versioned file name: Hyprland dlopens by path, so never overwrite a .so a live session has loaded.
TARGET = build/hyprshare-v5.so

all: $(TARGET)

$(TARGET): $(OBJ)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ -o $@ $(LDLIBS)

build/%.o: src/%.cpp src/*.hpp | build check-version $(TREE_CHECK)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

build:
	mkdir -p build

check-version:
	@test -n "$(HYPRLAND_VERSION)" || { echo "cannot determine the Hyprland version: no hyprland.pc in HYPRLAND_PC_DIR, no $(HYPRLAND_SRC)/VERSION; pass HYPRLAND_VERSION="; exit 1; }

# The Hyprland version the plugin is built for (what the compositor's HYPRLAND_VERSION define is).
print-hyprland-version:
	@echo $(HYPRLAND_VERSION)

check-tree:
	@test -f $(HYPRLAND_SRC)/src/version.h || { echo "$(HYPRLAND_SRC)/src/version.h missing: prepare the headers tree first (README.md)"; exit 1; }
	@test -f $(HYPRLAND_SRC)/protocols/hyprland-toplevel-export-v1.hpp || { echo "generated protocol headers missing in $(HYPRLAND_SRC)/protocols"; exit 1; }

# Prints the hash this plugin was compiled for (from the tree's version.h) next to the live one.
hash: check-tree
	@echo "plugin tree: $$(sed -n 's/^#define GIT_COMMIT_HASH *"\(.*\)"/\1/p' $(HYPRLAND_SRC)/src/version.h)"
	@echo "compositor:  $$(hyprctl version -j 2>/dev/null | sed -n 's/.*"commit": *"\([0-9a-f]*\)".*/\1/p')"

tests:
	$(MAKE) -C tests

clean:
	rm -rf build
	$(MAKE) -C tests clean

.PHONY: all check-version print-hyprland-version check-tree hash tests clean
