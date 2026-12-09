# bleadv - conventional NimBLE advertiser binary for the Settings > Bluetooth
# diagnostics page (tablet_setting_ble.c launches it in background, quit via
# /tmp/bleadv_stop or killall).
#
# Shape of a standard NimBLE linux program: own main.c, link
# third_party/nimble (libnimble.a), plus the ATBM combo HCI ioctl transport
# (ble_hci_hif.c — ported from emu/atbm_ble/transport/ioctl, the only HCI
# channel the ATBM6162 controller exposes; wire format fixed by the driver).
#

CROSS_COMPILE ?= riscv64-anyka-linux-musl-
CC      := $(CROSS_COMPILE)gcc
LD      := $(CROSS_COMPILE)gcc
STRIP   := $(CROSS_COMPILE)strip -s

# When hand-building, the product must be known: otherwise the default path
# degenerates to out//install/third_party.
ifneq ($(MAKECMDGOALS),clean)
  ifeq ($(strip $(PRODUCT)),)
    ifeq ($(strip $(THIRD_PARTY_INSTALL_DIR)),)
      $(error no product given — use make PRODUCT=<product>, or pass THIRD_PARTY_INSTALL_DIR=<...>/install/third_party)
    endif
  endif
endif

# bleadv lives in setting/bleadv (one level below emu/atbm_ble); the repo
# root is 6 levels up.
THIRD_PARTY_INSTALL_DIR ?= $(abspath $(CURDIR)/../../../../../../out/$(PRODUCT)/install/third_party)
NIMBLE_INSTALL := $(THIRD_PARTY_INSTALL_DIR)/nimble

ifneq ($(MAKECMDGOALS),clean)
  ifeq ($(wildcard $(NIMBLE_INSTALL)/lib/libnimble.a),)
    $(error $(NIMBLE_INSTALL)/lib/libnimble.a not found — build third_party/nimble first (build.sh builds it when CONFIG_THIRD_PARTY_NIMBLE is on))
  endif
endif

# Intermediates and the final binary both go to BUILD_DIR (passed by
# setting/app.mk when build.sh drives us); falls back to ./build when
# hand-building. No .o or binaries are kept in the source tree.
BUILD_DIR ?= build
OBJDIR    := $(BUILD_DIR)
OUT       := $(BUILD_DIR)/bleadv

SRC := main.c ble_hci_hif.c
OBJ := $(patsubst %.c,$(OBJDIR)/%.o,$(SRC))

NIMBLE_INC_DIRS := \
	ext/tinycrypt/include \
	nimble/include \
	nimble/host/include \
	nimble/host/services/include \
	nimble/host/services/ans/include \
	nimble/host/services/bas/include \
	nimble/host/services/gap/include \
	nimble/host/services/gatt/include \
	nimble/host/services/ias/include \
	nimble/host/services/lls/include \
	nimble/host/services/tps/include \
	nimble/host/services/dis/include \
	nimble/host/src \
	nimble/host/src/include \
	nimble/host/store/config/include \
	nimble/host/store/ram/include \
	nimble/host/util/include \
	nimble/transport/ram/include \
	nimble/transport/uart/include \
	porting/linux_app/include \
	porting/nimble/include

INCLUDES := -I. $(addprefix -I$(NIMBLE_INSTALL)/include/, $(NIMBLE_INC_DIRS))

CFLAGS := -g -D_GNU_SOURCE -Os -fPIC \
	-DCONFIG_LINUX_BLE_STACK_APP=1 \
	-DCONFIG_BLE_PTS_TEST_MOD=0

# --whole-archive: every .o of the stack must take part (the gap/gatt service
# objects would be pruned by on-demand archive extraction otherwise).
LIBS := -Wl,--whole-archive $(NIMBLE_INSTALL)/lib/libnimble.a -Wl,--no-whole-archive \
        -lstdc++ -lrt -lpthread

.PHONY: all clean

all: $(OUT)

$(OUT): $(OBJ)
	$(LD) -o $@ $(OBJ) $(LIBS)
	$(STRIP) -o $@ $@

$(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(INCLUDES) $(CFLAGS) -c $< -o $@

clean:
	$(RM) -rf $(OBJDIR)
