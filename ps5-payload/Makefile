# LocaLeShop-PS5 — Native PS5 Payload Makefile (ps5-payload-dev/sdk)
#
# Prerequisites:
#   export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
#
# Build:
#   make                                           -> builds generic daemon, browser launcher, & client ELFs
#   make LOCALESHOP_URL=http://192.168.1.100:8095/ -> optionally bake a default server URL
#   make deploy PS5_HOST=192.168.1.50

ifndef PS5_PAYLOAD_SDK
$(error PS5_PAYLOAD_SDK is not set. Point it to your ps5-payload-dev/sdk installation or use the Dockerfile.)
endif

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

# Leave empty for a generic build (server URL is automatically pushed & saved to /data/localeshop.cfg)
LOCALESHOP_URL ?=

BUILD_DIR := build
CFLAGS    := -O2 -Wall -Wextra -Iinclude -DLOCALESHOP_URL='"$(LOCALESHOP_URL)"'
LDFLAGS   := -pthread -lSceIpmi -lSceAppInstUtil -lSceUserService -lSceSystemService

ifdef ENABLE_SDL2
CFLAGS    += -DENABLE_SDL2 $(shell $(PS5_PAYLOAD_SDK)/bin/prospero-pkg-config --cflags sdl2)
CLIENT_LD := $(shell $(PS5_PAYLOAD_SDK)/bin/prospero-pkg-config --libs sdl2)
else
CLIENT_LD :=
endif

DAEMON_ELF  := $(BUILD_DIR)/localeshop-daemon.elf
BROWSER_ELF := $(BUILD_DIR)/localeshop-browser.elf
CLIENT_ELF  := $(BUILD_DIR)/localeshop-client.elf

.PHONY: all clean deploy deploy-browser

all: $(DAEMON_ELF) $(BROWSER_ELF) $(CLIENT_ELF)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(DAEMON_ELF): src/daemon.c src/appinst.c src/icon_embed.S include/appinst.h assets/icon0.png | $(BUILD_DIR)
	$(CC) $(CFLAGS) src/daemon.c src/appinst.c src/icon_embed.S -o $@ $(LDFLAGS)

$(BROWSER_ELF): src/browser.c src/daemon.c src/appinst.c src/icon_embed.S include/appinst.h assets/icon0.png | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DDAEMON_NO_MAIN src/browser.c src/daemon.c src/appinst.c src/icon_embed.S -o $@ $(LDFLAGS)

$(CLIENT_ELF): src/client.c src/appinst.c src/icon_embed.S include/appinst.h assets/icon0.png | $(BUILD_DIR)
	$(CC) $(CFLAGS) src/client.c src/appinst.c src/icon_embed.S -o $@ $(LDFLAGS) $(CLIENT_LD)

deploy: $(DAEMON_ELF)
	@test -n "$(PS5_HOST)" || (echo "Usage: make deploy PS5_HOST=192.168.1.50" && exit 1)
	nc -q 1 $(PS5_HOST) 9021 < $(DAEMON_ELF)

deploy-browser: $(BROWSER_ELF)
	@test -n "$(PS5_HOST)" || (echo "Usage: make deploy-browser PS5_HOST=192.168.1.50" && exit 1)
	nc -q 1 $(PS5_HOST) 9021 < $(BROWSER_ELF)

clean:
	rm -rf $(BUILD_DIR)
