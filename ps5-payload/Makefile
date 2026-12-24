# LocaLeShop-PS5 — Native PS5 Payload Makefile (ps5-payload-dev/sdk)
#
# Prerequisites:
#   export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
#
# Build:
#   make                                           -> builds standalone all-in-one daemon, browser launcher, & client ELFs
#   make LOCALESHOP_URL=http://192.168.1.100:8095/ -> optionally bake a default remote server URL
#   make deploy PS5_HOST=192.168.1.50

ifndef PS5_PAYLOAD_SDK
$(error PS5_PAYLOAD_SDK is not set. Point it to your ps5-payload-dev/sdk installation or use the Dockerfile.)
endif

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

# Leave empty for a generic standalone build (Media tile defaults to http://127.0.0.1:12810/?tv=1)
LOCALESHOP_URL ?=

BUILD_DIR  := build
SMB2_DIR   := third_party/libsmb2
SMB2_OBJ   := $(BUILD_DIR)/libsmb2
SMB2_LIB   := $(BUILD_DIR)/libsmb2.a

CFLAGS     := -O2 -Wall -Wextra -Iinclude -I$(SMB2_DIR)/include -DLOCALESHOP_URL='"$(LOCALESHOP_URL)"'
SMB2_FLAGS := -O2 -DHAVE_CONFIG_H -Iinclude/libsmb2_config -I$(SMB2_DIR)/include -I$(SMB2_DIR)/include/smb2 -I$(SMB2_DIR)/lib
LDFLAGS    := -pthread -lSceIpmi -lSceAppInstUtil -lSceUserService -lSceSystemService

ifdef ENABLE_SDL2
CFLAGS    += -DENABLE_SDL2 $(shell $(PS5_PAYLOAD_SDK)/bin/prospero-pkg-config --cflags sdl2)
CLIENT_LD := $(shell $(PS5_PAYLOAD_SDK)/bin/prospero-pkg-config --libs sdl2)
else
CLIENT_LD :=
endif

SMB2_SRCS := \
	aes.c aes_reference.c aes128ccm.c alloc.c asn1-ber.c compat.c errors.c \
	hmac.c hmac-md5.c init.c krb5-wrapper.c libsmb2.c md4c.c md5.c ntlmssp.c \
	pdu.c quic.c smbdirect.c sha1.c sha224-256.c sha384-512.c \
	smb2-cmd-cancel.c smb2-cmd-close.c smb2-cmd-create.c smb2-cmd-echo.c \
	smb2-cmd-error.c smb2-cmd-flush.c smb2-cmd-ioctl.c smb2-cmd-lock.c \
	smb2-cmd-logoff.c smb2-cmd-negotiate.c smb2-cmd-notify-change.c \
	smb2-cmd-oplock-break.c smb2-cmd-query-directory.c smb2-cmd-query-info.c \
	smb2-cmd-read.c smb2-cmd-session-setup.c smb2-cmd-set-info.c \
	smb2-cmd-tree-connect.c smb2-cmd-tree-disconnect.c smb2-cmd-write.c \
	smb2-data-file-info.c smb2-data-filesystem-info.c \
	smb2-data-security-descriptor.c smb2-data-reparse-point.c \
	smb2-share-enum.c smb3-seal.c smb2-signing.c socket.c spnego-wrapper.c \
	sync.c timestamps.c unicode.c usha.c

SMB2_OBJS := $(patsubst %.c,$(SMB2_OBJ)/%.o,$(SMB2_SRCS))

CORE_SRCS := \
	src/appinst.c \
	src/pkg_parser.c \
	src/smb_client.c \
	src/discovery.c \
	src/catalog.c \
	src/icon_embed.S

CORE_HDRS := \
	include/appinst.h \
	include/pkg_parser.h \
	include/smb_client.h \
	include/discovery.h \
	include/catalog.h

WEB_ASSETS := \
	assets/icon0.png \
	../server/web/index.html \
	../server/web/app.js \
	../server/web/styles.css

DAEMON_ELF  := $(BUILD_DIR)/localeshop-daemon.elf
BROWSER_ELF := $(BUILD_DIR)/localeshop-browser.elf
CLIENT_ELF  := $(BUILD_DIR)/localeshop-client.elf

.PHONY: all extras libsmb2 test-host clean deploy deploy-browser

all: $(DAEMON_ELF)

extras: $(BROWSER_ELF) $(CLIENT_ELF)

libsmb2: $(SMB2_LIB)

test-host:
	@mkdir -p /tmp/ls_host_test/libsmb2
	@for f in $(SMB2_SRCS); do \
		clang -O2 -DHAVE_CONFIG_H -Iinclude/libsmb2_config -I$(SMB2_DIR)/include -I$(SMB2_DIR)/include/smb2 -I$(SMB2_DIR)/lib -c $(SMB2_DIR)/lib/$$f -o /tmp/ls_host_test/libsmb2/$${f%.c}.o; \
	done
	@ar rcs /tmp/ls_host_test/libsmb2.a /tmp/ls_host_test/libsmb2/*.o
	clang -O2 -Wall -Wextra -Iinclude -I$(SMB2_DIR)/include ../tests/test_c_core.c src/pkg_parser.c src/catalog.c src/discovery.c src/smb_client.c /tmp/ls_host_test/libsmb2.a -lpthread -o /tmp/ls_host_test/test_c_core
	/tmp/ls_host_test/test_c_core

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(SMB2_OBJ): | $(BUILD_DIR)
	mkdir -p $(SMB2_OBJ)

$(SMB2_OBJ)/%.o: $(SMB2_DIR)/lib/%.c include/libsmb2_config/config.h | $(SMB2_OBJ)
	$(CC) $(SMB2_FLAGS) -c $< -o $@

$(SMB2_LIB): $(SMB2_OBJS)
	$(AR) rcs $@ $(SMB2_OBJS)

$(DAEMON_ELF): src/daemon.c $(CORE_SRCS) $(CORE_HDRS) $(WEB_ASSETS) $(SMB2_LIB) | $(BUILD_DIR)
	$(CC) $(CFLAGS) src/daemon.c $(CORE_SRCS) $(SMB2_LIB) -o $@ $(LDFLAGS)

$(BROWSER_ELF): src/browser.c src/daemon.c $(CORE_SRCS) $(CORE_HDRS) $(WEB_ASSETS) $(SMB2_LIB) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DDAEMON_NO_MAIN src/browser.c src/daemon.c $(CORE_SRCS) $(SMB2_LIB) -o $@ $(LDFLAGS)

$(CLIENT_ELF): src/client.c src/appinst.c src/icon_embed.S include/appinst.h $(WEB_ASSETS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) src/client.c src/appinst.c src/icon_embed.S -o $@ $(LDFLAGS) $(CLIENT_LD)

deploy: $(DAEMON_ELF)
	@test -n "$(PS5_HOST)" || (echo "Usage: make deploy PS5_HOST=192.168.1.50" && exit 1)
	nc -q 1 $(PS5_HOST) 9021 < $(DAEMON_ELF)

deploy-browser: $(BROWSER_ELF)
	@test -n "$(PS5_HOST)" || (echo "Usage: make deploy-browser PS5_HOST=192.168.1.50" && exit 1)
	nc -q 1 $(PS5_HOST) 9021 < $(BROWSER_ELF)

clean:
	rm -rf $(BUILD_DIR)
