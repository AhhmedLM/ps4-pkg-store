TITLE       := PS4 PKG Store
VERSION     := 01.00
APP_VER     := 01.51
TITLE_ID    := PKGS00001
CONTENT_ID  := IV0000-PKGS00001_00-PS4PKGSTORE00001
PKG_OUT     := PS4_PKG_Store.pkg

SRCS := \
	src/main.cpp \
	src/arabic_shaper.cpp \
	src/archive_stream.cpp \
	src/config.cpp \
	src/catalog.cpp \
	src/stream_proxy.cpp \
	src/downloader.cpp \
	src/lan_share.cpp \
	src/updater.cpp \
	src/pkg_installer.cpp \
	src/web_bridge.cpp \
	src/input.cpp \
	src/ui.cpp \
	third_party/qrcodegen.cpp

CORE_SRCS := \
	src/arabic_shaper.cpp \
	src/archive_stream.cpp \
	src/config.cpp \
	src/catalog.cpp \
	src/stream_proxy.cpp \
	src/downloader.cpp \
	src/lan_share.cpp \
	src/updater.cpp \
	src/pkg_installer.cpp \
	src/web_bridge.cpp

# ---------------------------------------------------------------------------
# Host Linux Build (for testing & 1080p visual verification)
# ---------------------------------------------------------------------------
HOST_CXX      := g++
HOST_CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -Isrc -Ithird_party $(shell pkg-config --cflags sdl2 SDL2_ttf libcurl libarchive 2>/dev/null)
HOST_LDFLAGS  := $(shell pkg-config --libs sdl2 SDL2_ttf libcurl libarchive 2>/dev/null) -lpthread
HOST_BIN      := build/ps4-pkg-store-host
TEST_BIN      := build/test-core

.PHONY: all host test ps4 pkg docker-pkg clean

all: host

host: $(HOST_BIN)

$(HOST_BIN): $(SRCS)
	@mkdir -p build
	$(HOST_CXX) $(HOST_CXXFLAGS) $(SRCS) -o $@ $(HOST_LDFLAGS)

test: $(TEST_BIN)
	./$(TEST_BIN)

$(TEST_BIN): $(CORE_SRCS) tests/test_core.cpp
	@mkdir -p build
	$(HOST_CXX) $(HOST_CXXFLAGS) $(CORE_SRCS) tests/test_core.cpp -o $@ $(HOST_LDFLAGS)

# ---------------------------------------------------------------------------
# Native PS4 OpenOrbis Build (.elf -> eboot.bin -> PS4_PKG_Store.pkg)
# Run inside OpenOrbis / PacBrew environment (or via `make docker-pkg`)
# ---------------------------------------------------------------------------
TOOLCHAIN   ?= /opt/pacbrew/ps4/openorbis
PS4_OBJDIR  := build/ps4_obj
PS4_STAGE   := build/ps4_pkg
PS4_OBJS    := $(patsubst %.cpp,$(PS4_OBJDIR)/%.o,$(SRCS))

PS4_CXX     := $(TOOLCHAIN)/bin/clang++
PS4_LD      := $(TOOLCHAIN)/bin/ld.lld
PS4_PKGTOOL := $(TOOLCHAIN)/bin/linux/PkgTool.Core
PS4_FSELF   := $(TOOLCHAIN)/bin/linux/create-fself
PS4_GP4     := $(TOOLCHAIN)/bin/linux/create-gp4

PS4_CXXFLAGS := --target=x86_64-pc-freebsd12-elf -std=c++17 -O2 -fPIC -funwind-tables \
	-D__PS4__ -D__OPENORBIS__ -D__ORBIS__ -DPS4 -D__BSD_VISIBLE -D_BSD_SOURCE \
	-isysroot $(TOOLCHAIN) -isystem $(TOOLCHAIN)/include -isystem $(TOOLCHAIN)/include/c++/v1 \
	-Ithird_party/ps4_libs -I$(TOOLCHAIN)/usr/include -I$(TOOLCHAIN)/usr/include/SDL2 -Isrc -Ithird_party

PS4_LIBS := \
	-L$(TOOLCHAIN)/lib -L$(TOOLCHAIN)/usr/lib \
	-lSDL2_ttf -lfreetype third_party/ps4_libs/libarchive.a third_party/ps4_libs/liblzma.a third_party/ps4_libs/libjbc.a -lbz2 -lpng16 -lz \
	-lSDL2 -lsamplerate \
	-lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz \
	-lSceUserService -lSceAudioOut -lScePad \
	-lSceSysmodule -lSceSystemService \
	-lSceAppInstUtil -lSceBgft \
	-lSceNet -lSceNetCtl -lScePigletv2VSH \
	-lm -lpthread -lc++ -lc++abi -lc -lclang_rt.builtins-x86_64 -lkernel -lSceLibcInternal

PS4_AUTHINFO := 000000000000000000000000001C004000FF000000000080000000000000000000000000000000000000008000400040000000000000008000000000000000080040FFFF000000F000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000

PS4_LDFLAGS := -m elf_x86_64 -pie --eh-frame-hdr --script $(TOOLCHAIN)/link.x \
	-L$(TOOLCHAIN)/lib -L$(TOOLCHAIN)/usr/lib

$(PS4_OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(PS4_CXX) $(PS4_CXXFLAGS) -c $< -o $@

ps4: $(PS4_STAGE)/eboot.bin

$(PS4_STAGE)/eboot.bin: $(PS4_OBJS)
	@mkdir -p $(PS4_STAGE)
	$(PS4_LD) -o $(PS4_STAGE)/app.elf $(PS4_LDFLAGS) \
		--start-group \
		$(TOOLCHAIN)/lib/crt1.o $(TOOLCHAIN)/lib/crti.o \
		$(PS4_OBJS) $(PS4_LIBS) \
		$(TOOLCHAIN)/lib/crtn.o \
		--end-group
	OO_PS4_TOOLCHAIN=$(TOOLCHAIN) $(PS4_FSELF) -in=$(PS4_STAGE)/app.elf -out=$(PS4_STAGE)/app.oelf --eboot "$@" --paid 0x3800000000000035 --authinfo $(PS4_AUTHINFO)

pkg: $(PS4_STAGE)/eboot.bin
	@mkdir -p $(PS4_STAGE)/sce_sys/about $(PS4_STAGE)/sce_module $(PS4_STAGE)/assets/fonts
	@cp -f $(TOOLCHAIN)/samples/piglet/sce_sys/about/right.sprx $(PS4_STAGE)/sce_sys/about/right.sprx
	@cp -f $(TOOLCHAIN)/samples/piglet/sce_module/libc.prx $(PS4_STAGE)/sce_module/libc.prx
	@cp -f $(TOOLCHAIN)/samples/piglet/sce_module/libSceFios2.prx $(PS4_STAGE)/sce_module/libSceFios2.prx
	@cp -f sce_sys/icon0.png $(PS4_STAGE)/sce_sys/icon0.png
	@cp -f sce_sys/pic1.png $(PS4_STAGE)/sce_sys/pic1.png
	@cp -f assets/fonts/*.ttf $(PS4_STAGE)/assets/fonts/
	@rm -f $(PS4_STAGE)/sce_sys/param.sfo $(PS4_STAGE)/pkg.gp4 $(PS4_STAGE)/*.pkg
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_new $(PS4_STAGE)/sce_sys/param.sfo
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo APP_TYPE --type Integer --maxsize 4 --value 1
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo APP_VER --type Utf8 --maxsize 8 --value '$(APP_VER)'
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo ATTRIBUTE --type Integer --maxsize 4 --value 0
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo CATEGORY --type Utf8 --maxsize 4 --value 'gde'
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo FORMAT --type Utf8 --maxsize 4 --value 'obs'
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo CONTENT_ID --type Utf8 --maxsize 48 --value '$(CONTENT_ID)'
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo SYSTEM_VER --type Integer --maxsize 4 --value 1020
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo TITLE --type Utf8 --maxsize 128 --value '$(TITLE)'
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo TITLE_ID --type Utf8 --maxsize 12 --value '$(TITLE_ID)'
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) sfo_setentry $(PS4_STAGE)/sce_sys/param.sfo VERSION --type Utf8 --maxsize 8 --value '$(VERSION)'
	cd $(PS4_STAGE) && $(PS4_GP4) -out pkg.gp4 --content-id=$(CONTENT_ID) --files "eboot.bin sce_sys/about/right.sprx sce_sys/param.sfo sce_sys/icon0.png sce_sys/pic1.png sce_module/libc.prx sce_module/libSceFios2.prx assets/fonts/Tajawal-Regular.ttf assets/fonts/Tajawal-Medium.ttf assets/fonts/Tajawal-Bold.ttf assets/fonts/Tajawal-ExtraBold.ttf"
	cd $(PS4_STAGE) && DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) pkg_build pkg.gp4 .
	DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 $(PS4_PKGTOOL) pkg_validate $(PS4_STAGE)/$(CONTENT_ID).pkg
	@mkdir -p dist
	@cp -f $(PS4_STAGE)/$(CONTENT_ID).pkg dist/$(PKG_OUT)
	@echo "==> Built & validated PS4 package: dist/$(PKG_OUT)"

docker-pkg:
	docker run --rm --entrypoint /bin/bash -v "$(CURDIR):/work" -w /work xfangfang/pacbrew:latest -c "source /opt/pacbrew/ps4/openorbis/ps4vars.sh && make pkg"

clean:
	rm -rf build dist
