# Portable authentication libraries; no host daemon or target POSIX layer.
include third_party/hostap/sources.mk
WIFI_MBEDTLS_SOURCES := $(wildcard third_party/wifi-mbedtls/library/*.c)
# The station (802.11 frames, scans, joins) and its WPA2/WPA3 authentication,
# shared by the boards with Wi-Fi.
WIFI_AUTH_SOURCES := kernel/wifi/wifi_port.c kernel/wifi/wifi_ec.c kernel/wifi/wifi_auth.c
WIFI_SOURCES := $(WIFI_AUTH_SOURCES) kernel/wifi/wifi_station.c kernel/wifi/wifi_device.c
WIFI_CRYPTO_FLAGS := -Iinclude -Ithird_party/wifi-mbedtls/include \
    -DMBEDTLS_CONFIG_FILE='"wifi/mbedtls_config.h"'
WIFI_AUTH_FLAGS := $(WIFI_CRYPTO_FLAGS) -Ithird_party/hostap/src -Ithird_party/hostap/src/utils \
    -include include/wifi/hostap_config.h \
    -ffunction-sections -fdata-sections -Wno-unused-parameter
build/redmi2-protected-arm32/third_party/hostap/%.o: third_party/hostap/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/hostap_config.h
	@mkdir -p $(dir $@)
	$(ARM32_CC) $(filter-out -Werror,$(REDMI2_PROTECTED_CFLAGS)) $(WIFI_AUTH_FLAGS) -Wno-unused-variable -Wno-unused-function -Wno-unused-but-set-variable -Wno-sign-compare -c $< -o $@
build/redmi2-protected-arm32/third_party/wifi-mbedtls/%.o: third_party/wifi-mbedtls/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/mbedtls_config.h
	@mkdir -p $(dir $@)
	$(ARM32_CC) $(REDMI2_PROTECTED_CFLAGS) $(WIFI_CRYPTO_FLAGS) -Iinclude/wifi/libc -ffunction-sections -fdata-sections -c $< -o $@
build/redmi2-protected-arm32/kernel/wifi/%.o: kernel/wifi/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/hostap_config.h include/wifi/mbedtls_config.h
	@mkdir -p $(dir $@)
	$(ARM32_CC) $(REDMI2_PROTECTED_CFLAGS) $(WIFI_AUTH_FLAGS) -c $< -o $@
# The same for the Galaxy Tab A7 Lite (tools/build.mk: GTA7LITE_FLAGS).
build/gta7lite-arm64/third_party/hostap/%.o: third_party/hostap/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/hostap_config.h | $(ARM64_TOOLS)
	@mkdir -p $(dir $@)
	$(ARM64_CC) $(filter-out -Werror,$(GTA7LITE_FLAGS)) $(WIFI_AUTH_FLAGS) -Wno-unused-variable -Wno-unused-function -Wno-unused-but-set-variable -Wno-sign-compare -c $< -o $@
build/gta7lite-arm64/third_party/wifi-mbedtls/%.o: third_party/wifi-mbedtls/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/mbedtls_config.h | $(ARM64_TOOLS)
	@mkdir -p $(dir $@)
	$(ARM64_CC) $(GTA7LITE_FLAGS) $(WIFI_CRYPTO_FLAGS) -Iinclude/wifi/libc -ffunction-sections -fdata-sections -c $< -o $@
build/gta7lite-arm64/kernel/wifi/%.o: kernel/wifi/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/hostap_config.h include/wifi/mbedtls_config.h | $(ARM64_TOOLS)
	@mkdir -p $(dir $@)
	$(ARM64_CC) $(GTA7LITE_FLAGS) $(WIFI_AUTH_FLAGS) -c $< -o $@
# The same for the Nexus 5 (tools/build.mk: NEXUS5_CFLAGS).
build/nexus5-arm32/third_party/hostap/%.o: third_party/hostap/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/hostap_config.h
	@mkdir -p $(dir $@)
	$(ARM32_CC) $(filter-out -Werror,$(NEXUS5_CFLAGS)) $(WIFI_AUTH_FLAGS) -Wno-unused-variable -Wno-unused-function -Wno-unused-but-set-variable -Wno-sign-compare -c $< -o $@
build/nexus5-arm32/third_party/wifi-mbedtls/%.o: third_party/wifi-mbedtls/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/mbedtls_config.h
	@mkdir -p $(dir $@)
	$(ARM32_CC) $(NEXUS5_CFLAGS) $(WIFI_CRYPTO_FLAGS) -Iinclude/wifi/libc -ffunction-sections -fdata-sections -c $< -o $@
build/nexus5-arm32/kernel/wifi/%.o: kernel/wifi/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/hostap_config.h include/wifi/mbedtls_config.h
	@mkdir -p $(dir $@)
	$(ARM32_CC) $(NEXUS5_CFLAGS) $(WIFI_AUTH_FLAGS) -c $< -o $@
# The x64 PC uses the same station for its USB radio.
build/pc-x64/third_party/hostap/%.o: third_party/hostap/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/hostap_config.h | $(X64_TOOLS)
	@mkdir -p $(dir $@)
	$(X64_CC) $(filter-out -Werror,$(PC_FLAGS)) $(WIFI_AUTH_FLAGS) -Wno-unused-variable -Wno-unused-function -Wno-unused-but-set-variable -Wno-sign-compare -c $< -o $@
build/pc-x64/third_party/wifi-mbedtls/%.o: third_party/wifi-mbedtls/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/mbedtls_config.h | $(X64_TOOLS)
	@mkdir -p $(dir $@)
	$(X64_CC) $(PC_FLAGS) $(WIFI_CRYPTO_FLAGS) -Iinclude/wifi/libc -ffunction-sections -fdata-sections -c $< -o $@
build/pc-x64/kernel/wifi/%.o: kernel/wifi/%.c Makefile tools/build.mk tools/wifi.mk include/wifi/hostap_config.h include/wifi/mbedtls_config.h | $(X64_TOOLS)
	@mkdir -p $(dir $@)
	$(X64_CC) $(PC_FLAGS) $(WIFI_AUTH_FLAGS) -c $< -o $@

# Linux x64 host, with USB test doubles in place of the xHCI controller.
PC_WIFI_TEST := $(patsubst %.c,build/pc-x64/%.o,boards/pc/rtl8821au.c \
    kernel/protection/wifi_profile.c kernel/wifi/wifi_ccmp.c \
    $(WIFI_SOURCES) $(HOSTAP_SOURCES) $(WIFI_MBEDTLS_SOURCES))
build/host/test-pc-wifi: tools/test_pc_wifi.c $(PC_WIFI_TEST)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Iinclude -Iboards/pc -Iarch/x64/include -no-pie -Wl,--gc-sections $^ -o $@
.PHONY: test-pc-wifi
test-pc-wifi: build/host/test-pc-wifi
	$<

# Exercise the actual details screen, worker and password encoding on synthetic profiles.
PC_WIFI_DETAILS := $(addprefix build/pc-x64/kernel/,graphics.o protection/desktop_wifi.o \
    protection/wifi_setup.o protection/sha256.o)
build/host/test-wifi-details: tools/test_wifi_details.c $(PC_WIFI_DETAILS) $(PC_WIFI_TEST)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Iinclude -Iarch/x64/include -no-pie -Wl,--gc-sections $^ -o $@
.PHONY: test-wifi-details
test-wifi-details: build/host/test-wifi-details
	$<
test-pc-wifi: test-wifi-details
