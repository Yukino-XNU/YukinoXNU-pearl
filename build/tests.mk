# Host regression fixtures, including concrete board and SoC fixtures.
HOST_CC ?= cc
out/tests/runtime_memory.o: application/runtime/memory.c application/include/lk/memory.h build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined \
		$(APP_INCLUDE_FLAGS) -Dmemcpy=lk_test_memcpy -Dmemset=lk_test_memset -c $< -o $@

out/tests/runtime_memory_test: build/tests/runtime_memory_test.c out/tests/runtime_memory.o build/lk.mk
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(filter %.c %.o,$^) -o $@

out/tests/cpu_test: build/tests/cpu_test.c application/cpu/dsu.c application/cpu/counter.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
		$(APP_INCLUDE_FLAGS) build/tests/cpu_test.c application/cpu/dsu.c application/cpu/counter.c -o $@

out/tests/hardware_test: build/tests/hardware_test.c application/runtime/hardware.c application/memory/emi.c application/cpu/dsu.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
		$(APP_INCLUDE_FLAGS) build/tests/hardware_test.c application/runtime/hardware.c application/memory/emi.c application/cpu/dsu.c -o $@

out/tests/fdt_test: build/tests/fdt_test.c application/fdt/fdt.c application/fdt/resources.c application/include/lk/fdt.h application/include/lk/types.h build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
		$(APP_INCLUDE_FLAGS) build/tests/fdt_test.c application/fdt/fdt.c application/fdt/resources.c -o $@

out/tests/watchdog_test: build/tests/watchdog_test.c platform/mediatek/MT6895/watchdog.c platform/mediatek/MT6895/include/platform/watchdog.h application/fdt/fdt.c application/fdt/resources.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
		$(APP_INCLUDE_FLAGS) -Iplatform/mediatek/MT6895/include build/tests/watchdog_test.c \
		application/fdt/fdt.c application/fdt/resources.c platform/mediatek/MT6895/watchdog.c -o $@

out/tests/log_test: build/tests/log_test.c application/log/log.c application/pstore/console.c application/include/lk/pstore.h application/include/lk/log.h application/include/lk/platform.h application/include/lk/types.h build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
		$(APP_INCLUDE_FLAGS) build/tests/log_test.c application/log/log.c application/pstore/console.c -o $@

out/tests/debug_log_test: build/tests/log_test.c application/log/log.c application/pstore/console.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -DLK_DEBUG -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
		$(APP_INCLUDE_FLAGS) build/tests/log_test.c application/log/log.c application/pstore/console.c -o $@

XNU_TEST_SOURCES := build/tests/xnu_test.c application/xnu/macho.c application/xnu/prepare.c application/xnu/platform.c application/xnu/payload.c \
                    application/xnu/trace.c \
                    application/xnu/adt.c application/xnu/boot_args.c application/memu/state.c application/memory/ranges.c \
                    application/simplefb/console.c application/simplefb/layout.c application/font/builtin.c
out/tests/xnu_test: $(XNU_TEST_SOURCES) $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(XNU_TEST_SOURCES) -o $@

XNU_ABI_TEST_SOURCES := build/tests/xnu_abi_test.c application/xnu/adt.c application/xnu/boot_args.c application/xnu/payload.c application/xnu/macho.c application/memory/ranges.c \
                        application/simplefb/console.c application/simplefb/layout.c application/font/builtin.c
out/tests/xnu_abi_test: $(XNU_ABI_TEST_SOURCES) $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(XNU_ABI_TEST_SOURCES) -o $@

out/tests/entropy_test: build/tests/entropy_test.c application/entropy/seed.c application/include/lk/entropy.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/random_test: build/tests/random_test.c application/entropy/random.c application/include/lk/entropy.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/keys_test: build/tests/keys_test.c application/memu/keys.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS)  $(filter %.c,$^) -o $@

out/tests/buttons_test: build/tests/buttons_test.c application/include/lk/buttons.h build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $< -o $@

out/tests/pmif_test: build/tests/pmif_test.c application/spmi/pmif.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS)  $(filter %.c,$^) -o $@

out/tests/gic_test: build/tests/gic_test.c application/gic/redistributor.c application/gic/affinity.c application/include/lk/gic.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/block_cache_test: build/tests/block_cache_test.c application/block/cache.c application/block/io.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/block_test: build/tests/block_test.c application/block/io.c application/block/gpt.c application/virtio/block.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -lz -o $@

out/tests/ufs_test: build/tests/ufs_test.c application/ufs/host.c application/ufs/scsi.c application/ufs/uic.c platform/mediatek/MT6895/ufs.c platform/mediatek/MT6895/xnu_storage.c $(wildcard application/include/lk/*.h) platform/mediatek/MT6895/include/platform/ufs.h build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) -Iplatform/mediatek/MT6895/include $(filter %.c,$^) -o $@

out/tests/block_cache_test: build/tests/block_cache_test.c application/block/cache.c application/block/io.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

test: out/tests/block_cache_test

out/tests/fb_blit_test: build/tests/fb_blit_test.c application/simplefb/blit.c $(wildcard application/include/lk/*.h) build/lk.mk
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/xnu_frame_refs_test: build/tests/xnu_frame_refs_test.cpp application/include/lk/xnu_frame_refs.h application/include/lk/xnu_surface_use.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -Wall -Wextra -Werror -O2 -g -pthread -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $< -o $@

out/tests/xnu_swap_test: build/tests/xnu_swap_test.c application/include/lk/xnu_swap.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $< -o $@

out/tests/xnu_user_memory_test: build/tests/xnu_user_memory_test.cpp build/tests/xnu_memory_headers/IOKit/IOMemoryDescriptor.h application/include/lk/xnu_user_memory.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -Ibuild/tests/xnu_memory_headers -Iapplication/include $< -o $@

out/tests/power_test: build/tests/power_test.c application/power/bq28z610.c application/power/mt6375.c application/i2c/mediatek.c application/include/lk/power.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/wifi_dma_test: build/tests/wifi_dma_test.c application/wifi/wfdma.c application/wifi/runtime.c application/wifi/nvram.c application/wifi/command.c application/wifi/firmware.c application/wifi/bundle.c application/include/lk/wifi_dma.h application/include/lk/wifi_runtime.h application/include/lk/wifi_nvram.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/wifi_runtime_test: build/tests/wifi_runtime_test.c application/wifi/rom.c application/wifi/command.c application/wifi/firmware.c application/wifi/bundle.c application/include/lk/wifi_runtime.h application/include/lk/wifi.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/wifi_power_test: build/tests/wifi_power_test.c application/gpio/mediatek.c application/wifi/power.c application/include/lk/wifi.h application/include/lk/gpio.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/wifi_test: build/tests/wifi_test.c application/wifi/firmware.c application/wifi/mt6639.c application/wifi/bundle.c application/include/lk/wifi.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

test: out/tests/buttons_test out/tests/keys_test out/tests/pmif_test out/tests/gic_test out/tests/random_test out/tests/entropy_test out/tests/xnu_abi_test out/tests/xnu_test out/tests/runtime_memory_test out/tests/hardware_test out/tests/cpu_test out/tests/fdt_test out/tests/watchdog_test out/tests/log_test out/tests/debug_log_test

test: out/tests/wifi_dma_test out/tests/wifi_runtime_test out/tests/wifi_power_test out/tests/wifi_test out/tests/power_test out/tests/xnu_swap_test out/tests/xnu_frame_refs_test out/tests/xnu_trace_test out/tests/block_test out/tests/ufs_test out/tests/fb_blit_test out/tests/xnu_user_memory_test
	./out/tests/wifi_dma_test
	./out/tests/wifi_unified_test
	./out/tests/wifi_ios_test
	./out/tests/wifi_nvram_test
	python3 build/tests/test_ext4.py
	./out/tests/wifi_runtime_test
	./out/tests/wifi_power_test
	./out/tests/wifi_test
	./out/tests/power_test
	./out/tests/xnu_keybag_state_test
	./out/tests/touch_test
	./out/tests/xnu_frame_refs_test
	./out/tests/xnu_swap_test
	./out/tests/xnu_user_memory_test
	./out/tests/block_cache_test
	./out/tests/fb_blit_test
	./out/tests/block_test
	./out/tests/ufs_test
	./out/tests/xnu_trace_test
	./out/tests/entropy_test
	./out/tests/random_test
	./out/tests/gic_test
	./out/tests/buttons_test
	./out/tests/keys_test
	./out/tests/pmif_test
	./out/tests/xnu_abi_test
	./out/tests/xnu_test
	./out/tests/runtime_memory_test
	./out/tests/hardware_test
	./out/tests/cpu_test
	./out/tests/fdt_test
	./out/tests/watchdog_test
	./out/tests/log_test
	./out/tests/debug_log_test
	python3 build/tests/test_boot.py
	python3 build/tests/test_boot_v2.py
	python3 build/tests/test_inspect_lk.py
	python3 build/tests/test_log.py
	python3 build/tests/test_image.py
	python3 build/tests/test_pstore_log.py
	python3 build/tests/test_xnu_payload.py
	python3 build/tests/test_xnu_linux.py
	python3 build/tests/test_build.py
	python3 build/tests/test_mininit.py
	python3 build/tests/test_ios_root.py

out/tests/touch_test: build/tests/touch_test.c application/touch/goodix.c application/spi/mediatek.c application/include/lk/goodix.h application/include/lk/spi.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -g $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

test: out/tests/touch_test

out/tests/xnu_keybag_state_test: build/tests/xnu_keybag_state_test.c application/include/lk/xnu_keybag_state.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -g $(APP_INCLUDE_FLAGS) $< -o $@

test: out/tests/xnu_keybag_state_test


out/tests/wifi_unified_test: build/tests/wifi_unified_test.c application/wifi/runtime.c application/include/lk/wifi_runtime.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

test: out/tests/wifi_unified_test

out/tests/ext4_test: build/tests/ext4_test.c application/ext4/read.c application/include/lk/ext4.h application/include/lk/endian.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/wifi_nvram_test: build/tests/wifi_nvram_test.c application/wifi/nvram.c application/include/lk/wifi_nvram.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

out/tests/pearl_nv_test: build/tests/pearl_nv_test.c application/wifi/pearl_nv.c application/wifi/nvram.c application/include/lk/pearl_nv.h application/include/lk/wifi_nvram.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

test: out/tests/ext4_test out/tests/wifi_nvram_test out/tests/pearl_nv_test

out/tests/wifi_ios_test: build/tests/wifi_ios_test.c application/wifi/ios.c application/include/lk/wifi_ios.h application/include/lk/wifi_scan.h
	@mkdir -p $(@D)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined $(APP_INCLUDE_FLAGS) $(filter %.c,$^) -o $@

test: out/tests/wifi_ios_test

.PHONY: test-pearl-wifi-station
test-pearl-wifi-station:
	python3 build/tests/test_pearl_wifi_station.py
	python3 build/tests/test_pearl_wifi_live_wire.py
	python3 build/tests/test_pearl_wfdma_live_tx.py
	python3 build/tests/test_pearl_wifi_scan_publish.py

.PHONY: test-pearl-bluetooth
test-pearl-bluetooth:
	python3 build/prepare-pearl-bluetooth.py
	python3 build/tests/test_pearl_bluetooth.py
	python3 build/tests/test_pearl_conn_adie.py
