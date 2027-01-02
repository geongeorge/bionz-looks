ZIG      ?= zig
PYTHON   ?= python3
ARM_TGT  := arm-linux-musleabi
ARM_CPU  := mpcorenovfp
CFLAGS   := -Os -ffreestanding -fno-builtin -Wall -Wextra -Werror \
            -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -Iinclude

BUILD_DIR := build

.PHONY: all rx100 clean test presets verify-elf

all: rx100 $(BUILD_DIR)/rx100_isp_test $(BUILD_DIR)/rx100_heal_test $(BUILD_DIR)/bionz_im_launcher $(BUILD_DIR)/bionz_looks.so verify-elf presets

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

# Link-time stub so lld emits DT_NEEDED libsonydl.so cleanly
$(BUILD_DIR)/libsonydl.so: src/libsonydl_stub.c | $(BUILD_DIR)
	$(ZIG) cc -target $(ARM_TGT) -mcpu=$(ARM_CPU) $(CFLAGS) -nostdlib -shared -fPIC \
	  -Wl,-soname,libsonydl.so -Wl,--build-id=none -o $@ $<

# Zero-libc static ARMv6 SoftVFP binary for Linux 2.6.29 (pmca-console serviceshell testing)
$(BUILD_DIR)/rx100_isp_test: src/rx100_isp_test.c src/isp_engine.h src/osd_hud.h src/rx100_input.h src/linux_eabi_sys.h include/blook_format.h include/cxd4132_isp.h | $(BUILD_DIR)
	$(ZIG) cc -target $(ARM_TGT) -mcpu=$(ARM_CPU) $(CFLAGS) -nostdlib -static -Wl,--build-id=none -o $@ src/rx100_isp_test.c

# Emulator-only: same source plus the `heal-test` driver. Never deployed.
$(BUILD_DIR)/rx100_heal_test: $(BUILD_DIR)/rx100_isp_test
	$(ZIG) cc -target $(ARM_TGT) -mcpu=$(ARM_CPU) $(CFLAGS) -DBIONZ_HEAL_TEST -nostdlib -static -Wl,--build-id=none -o $@ src/rx100_isp_test.c

# Original RX100 (DSC-RX100): same source, its own addresses. Experimental, see docs/RX100_TEST.md
M1_SRC := src/rx100_isp_test.c src/isp_engine.h src/osd_hud.h src/rx100_input.h src/linux_eabi_sys.h include/blook_format.h include/cxd4132_isp.h
rx100: $(BUILD_DIR)/rx100/rx100_isp_test $(BUILD_DIR)/rx100/rx100_heal_test

$(BUILD_DIR)/rx100/rx100_isp_test: $(M1_SRC)
	mkdir -p $(BUILD_DIR)/rx100
	$(ZIG) cc -target $(ARM_TGT) -mcpu=$(ARM_CPU) $(CFLAGS) -DBIONZ_RX100 -nostdlib -static -Wl,--build-id=none -o $@ src/rx100_isp_test.c

$(BUILD_DIR)/rx100/rx100_heal_test: $(M1_SRC)
	mkdir -p $(BUILD_DIR)/rx100
	$(ZIG) cc -target $(ARM_TGT) -mcpu=$(ARM_CPU) $(CFLAGS) -DBIONZ_RX100 -DBIONZ_HEAL_TEST -nostdlib -static -Wl,--build-id=none -o $@ src/rx100_isp_test.c

# Tiny static ARMv6 im.elf wrapper for cold-boot persistence (no LD_PRELOAD, SD kill switch)
$(BUILD_DIR)/bionz_im_launcher: src/bionz_im_launcher.c src/linux_eabi_sys.h | $(BUILD_DIR)
	$(ZIG) cc -target $(ARM_TGT) -mcpu=$(ARM_CPU) $(CFLAGS) -nostdlib -static -Wl,--build-id=none -o $@ src/bionz_im_launcher.c

# Zero-libc LD_PRELOAD shared object: 2 PT_LOAD (RX+RW), SysV DT_HASH, lazy binding, DT_NEEDED libsonydl.so
$(BUILD_DIR)/bionz_looks.so: src/bionz_looks.c src/sonyld_2seg.ld $(BUILD_DIR)/libsonydl.so src/isp_engine.h src/linux_eabi_sys.h include/blook_format.h include/cxd4132_isp.h | $(BUILD_DIR)
	$(ZIG) cc -target $(ARM_TGT) -mcpu=$(ARM_CPU) $(CFLAGS) -nostdlib -shared -fPIC \
	  -Wl,-z,norelro -Wl,-z,lazy -Wl,--hash-style=sysv -Wl,--build-id=none \
	  -Wl,-T,src/sonyld_2seg.ld -L$(BUILD_DIR) -lsonydl -o $@ src/bionz_looks.c

verify-elf: $(BUILD_DIR)/rx100_isp_test $(BUILD_DIR)/bionz_im_launcher $(BUILD_DIR)/bionz_looks.so
	$(PYTHON) tools/check_elf.py $(BUILD_DIR)/rx100_isp_test $(BUILD_DIR)/bionz_looks.so $(BUILD_DIR)/bionz_im_launcher

presets: | $(BUILD_DIR)
	$(PYTHON) tools/cube_to_blook.py recipes presets/recipes.json -o $(BUILD_DIR)/LOOKS

test:
	$(PYTHON) -m unittest discover -s tests -v
	BIONZ_TEST_CAMERA=rx100 $(PYTHON) -m unittest discover -s tests -p 'test_[uhr][neix]*.py' -v

clean:
	rm -rf $(BUILD_DIR)
