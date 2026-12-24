# Mbed TLS for https.c, one version for every app: fetched (pinned by its SHA-256), and built for a toolchain.
# In an app's Makefile, after its first target:
#
#   include lib/brickio/tools/mbedtls.mk
#   build/zig/libmbedtls.a: $(MBED_SRC)
#   	$(MAKE) -f $(MBED_MK) MBED_OUT=build/zig CC="$(ZIG) cc -target ..." AR="$(ZIG) ar"
#
# and compile https.c after $(MBED_SRC), with $(MBED_INC).
MBED_MK  := $(lastword $(MAKEFILE_LIST))
MBED_VER := 3.6.7
MBED_SHA := a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6
MBED_DIR ?= third_party/mbedtls
MBED_URL := https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$(MBED_VER)/mbedtls-$(MBED_VER).tar.bz2
MBED_INC := -I$(MBED_DIR)/include
MBED_SRC := $(MBED_DIR)/.v$(MBED_VER)

ifndef MBED_OUT
$(MBED_SRC):
	rm -rf $(MBED_DIR) && mkdir -p $(MBED_DIR)
	curl -sSL -o $(MBED_DIR).tar.bz2 $(MBED_URL) || wget -qO $(MBED_DIR).tar.bz2 $(MBED_URL)
	echo "$(MBED_SHA)  $(MBED_DIR).tar.bz2" | sha256sum -c --quiet || (rm -f $(MBED_DIR).tar.bz2; false)
	tar -xjf $(MBED_DIR).tar.bz2 -C $(MBED_DIR) --strip-components=1
	rm $(MBED_DIR).tar.bz2
	touch $@
else
# called again once the sources are there, so the wildcard sees them
MBED_CFLAGS ?= -O2
MBED_OBJ := $(patsubst $(MBED_DIR)/library/%.c,$(MBED_OUT)/mbedtls/%.o,$(wildcard $(MBED_DIR)/library/*.c))
$(MBED_OUT)/libmbedtls.a: $(MBED_OBJ)
	rm -f $@
	$(AR) rcs $@ $^
$(MBED_OUT)/mbedtls/%.o: $(MBED_DIR)/library/%.c
	@mkdir -p $(dir $@)
	$(CC) $(MBED_CFLAGS) $(MBED_INC) -I$(MBED_DIR)/library -c -o $@ $<
endif
