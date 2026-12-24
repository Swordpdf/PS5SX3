# PS5SX3 Installer (from the PS5SX2 Installer 1.3, Swordpdf/PS5SX2 ps5/installer, by swordpdf; GPL-3.0-or-later)
#   make ps5    -> build/ps5/PS5SX3-Installer.elf   (payload for the console's ELF loader; what the title ships)
#   make host   -> build/host/ps5sx3-installer      (Linux build for the tests; works under $PS5SX3_ROOT)
#   make test   -> the host build + tests/run-tests.sh
#
# Dependencies (see fetch-deps.sh, which downloads and checks them): Mbed TLS 3.6.7 and miniz 3.1.1 in $(DEPS); the
# PS5 payload SDK in $(PS5_PAYLOAD_SDK). The CA list is the one PS5SX3's session reports use
# (rpcs3/ps5/session_logger/lg_cacert.pem). MANIFEST_URL is the latest.json built into the PS5 ELF (the update Worker,
# tools/ps5/update-worker); host builds have none built in: the tests pass theirs in PS5SX3_TEST_MANIFEST_URL.

# The payload SDK the PS5 ELF is linked with (2026-12-24): PS5SX3's payload-ELF SDK, ps5-payload-dev v0.50 with crt1.o rebuilt
# from master dfcd88c and tools/ps5/payload-sdk/crt-iommu-on-demand.patch (tools/ps5/setup-toolchain.sh --only payload-sdk), whose
# start-up code knows firmware up to 14.42 and looks for the IOMMU only on first use (no PS5SX3 payload needs it). The title's
# SDK (v0.42 with the platform layer) stops at 13.60, where an unknown firmware makes the payload exit at once, so an exported
# PS5_PAYLOAD_SDK is not taken (`make PS5_PAYLOAD_SDK=...` on the command line still is), and the ELF is checked for PAYLOAD_FW.
PS5_PAYLOAD_ELF_SDK ?= $(HOME)/rps5/toolchain/ps5-payload-sdk-1442
PS5_PAYLOAD_SDK := $(PS5_PAYLOAD_ELF_SDK)
PAYLOAD_FW ?= 14.42
DEPS ?= $(HOME)/inst-test/build/deps
MANIFEST_URL ?= https://ps5sx3-updates.ps5sx2.workers.dev/latest.json
CACERT ?= ../../../rpcs3/ps5/session_logger/lg_cacert.pem

MBEDTLS := $(DEPS)/mbedtls-3.6.7
MINIZ := $(DEPS)/miniz-3.1.1

SRC_COMMON := src/util.c src/paths.c src/log.c src/fsx.c src/net.c src/tls.c src/http.c src/json.c \
              src/manifest.c src/zipx.c src/app.c src/install.c src/main.c
MBED_SRC := $(wildcard $(MBEDTLS)/library/*.c)

DEFS := -DMBEDTLS_USER_CONFIG_FILE='"mbedtls_user_config.h"'
INCS := -Isrc -Iconfig -I$(MBEDTLS)/include -I$(MINIZ)
MINIZ_DEFS := -DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ARCHIVE_WRITING_APIS -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES
WARN := -Wall -Wextra -Werror -Wno-unused-parameter

# ---------------- PS5 ----------------
PS5_CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
PS5_AR := $(PS5_PAYLOAD_SDK)/bin/prospero-ar
PS5_STRIP := $(PS5_PAYLOAD_SDK)/bin/prospero-strip
PS5_OUT := build/ps5
PS5_CFLAGS := -std=gnu11 -O2 -fPIC $(DEFS) $(INCS) -DMANIFEST_URL_DEFAULT='"$(MANIFEST_URL)"'

PS5_OBJ := $(patsubst src/%.c,$(PS5_OUT)/%.o,$(SRC_COMMON) src/plat_ps5.c) $(PS5_OUT)/cacert_data.o
PS5_MBED_OBJ := $(patsubst $(MBEDTLS)/library/%.c,$(PS5_OUT)/mbedtls/%.o,$(MBED_SRC))

ps5: $(PS5_OUT)/PS5SX3-Installer.elf

$(PS5_OUT)/%.o: src/%.c src/*.h config/mbedtls_user_config.h | $(PS5_OUT)
	$(PS5_CC) $(PS5_CFLAGS) $(WARN) -c -o $@ $<

# install.o (the only user of MANIFEST_URL_DEFAULT) is rebuilt whenever MANIFEST_URL changes
$(PS5_OUT)/manifest-url.txt: FORCE | $(PS5_OUT)
	@printf '%s\n' '$(MANIFEST_URL)' | cmp -s - $@ || printf '%s\n' '$(MANIFEST_URL)' > $@
$(PS5_OUT)/install.o: $(PS5_OUT)/manifest-url.txt

$(PS5_OUT)/cacert_data.o: $(PS5_OUT)/cacert_data.c
	$(PS5_CC) $(PS5_CFLAGS) -c -o $@ $<

$(PS5_OUT)/mbedtls/%.o: $(MBEDTLS)/library/%.c config/mbedtls_user_config.h | $(PS5_OUT)/mbedtls
	$(PS5_CC) $(PS5_CFLAGS) -I$(MBEDTLS)/library -c -o $@ $<

$(PS5_OUT)/miniz.o: $(MINIZ)/miniz.c | $(PS5_OUT)
	$(PS5_CC) $(PS5_CFLAGS) $(MINIZ_DEFS) -Wno-unused-function -c -o $@ $<

$(PS5_OUT)/libmbedtls_all.a: $(PS5_MBED_OBJ)
	rm -f $@ && $(PS5_AR) rcs $@ $^

# The unstripped ELF stays next to the one the title ships (for a crash's addresses); the shipped one is checked
# for the loader: an ELF64 that ends at its section table.
$(PS5_OUT)/PS5SX3-Installer.unstripped.elf: $(PS5_OBJ) $(PS5_OUT)/miniz.o $(PS5_OUT)/libmbedtls_all.a
	$(PS5_CC) -o $@ $(PS5_OBJ) $(PS5_OUT)/miniz.o $(PS5_OUT)/libmbedtls_all.a -lSceNet

$(PS5_OUT)/PS5SX3-Installer.elf: $(PS5_OUT)/PS5SX3-Installer.unstripped.elf tools/check-loader-elf.py
	$(PS5_STRIP) -o $@ $<
	python3 tools/check-loader-elf.py --fw $(PAYLOAD_FW) $@

# ---------------- host ----------------
HOST_CC ?= cc
HOST_OUT := build/host
HOST_SAN ?= -fsanitize=address,undefined -fno-omit-frame-pointer
HOST_CFLAGS := -std=gnu11 -O1 -g -D_GNU_SOURCE -DINSTALLER_HOST $(DEFS) $(INCS)

HOST_OBJ := $(patsubst src/%.c,$(HOST_OUT)/%.o,$(SRC_COMMON) src/plat_host.c) $(HOST_OUT)/cacert_data.o
HOST_MBED_OBJ := $(patsubst $(MBEDTLS)/library/%.c,$(HOST_OUT)/mbedtls/%.o,$(MBED_SRC))

host: $(HOST_OUT)/ps5sx3-installer

$(HOST_OUT)/%.o: src/%.c src/*.h config/mbedtls_user_config.h | $(HOST_OUT)
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_SAN) $(WARN) -c -o $@ $<

$(HOST_OUT)/cacert_data.o: $(HOST_OUT)/cacert_data.c
	$(HOST_CC) $(HOST_CFLAGS) -c -o $@ $<

$(HOST_OUT)/mbedtls/%.o: $(MBEDTLS)/library/%.c config/mbedtls_user_config.h | $(HOST_OUT)/mbedtls
	$(HOST_CC) $(HOST_CFLAGS) -I$(MBEDTLS)/library -c -o $@ $<

$(HOST_OUT)/miniz.o: $(MINIZ)/miniz.c | $(HOST_OUT)
	$(HOST_CC) $(HOST_CFLAGS) $(MINIZ_DEFS) $(HOST_SAN) -Wno-unused-function -c -o $@ $<

$(HOST_OUT)/libmbedtls_all.a: $(HOST_MBED_OBJ)
	rm -f $@ && ar rcs $@ $^

$(HOST_OUT)/ps5sx3-installer: $(HOST_OBJ) $(HOST_OUT)/miniz.o $(HOST_OUT)/libmbedtls_all.a
	$(HOST_CC) $(HOST_SAN) -o $@ $(HOST_OBJ) $(HOST_OUT)/miniz.o $(HOST_OUT)/libmbedtls_all.a

# ---------------- shared ----------------
%/cacert_data.c: $(CACERT) tools/embed.py | %
	python3 tools/embed.py $(CACERT) $@

$(PS5_OUT) $(PS5_OUT)/mbedtls $(HOST_OUT) $(HOST_OUT)/mbedtls:
	mkdir -p $@

test: host
	bash tests/run-tests.sh

clean:
	rm -rf build

.PHONY: ps5 host test clean FORCE
FORCE:
.SECONDARY:
# a target whose recipe fails (such as an ELF the loader check refuses) is removed, so the next make builds and checks it again
.DELETE_ON_ERROR:
