# make test : unit tests on the host (clang, Windows)
# make lib  : libhzposix.a for Horizon, inside the devkit image

SRC   := src/mman.c src/fd.c src/signal.c src/dl.c src/thread.c src/ntsync.c
TESTS := mman mman_fallback mman_move mman_seal mman_lazy mman_tight mman_big media gpumem detach condwait fd signal dl thread ntsync process

HOSTCC     ?= clang
HOSTCFLAGS := -std=c11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Iinclude -Isrc -D_CRT_SECURE_NO_WARNINGS

.PHONY: test lib clean
test: $(TESTS:%=build/host/test_%.exe)
	@for t in $(TESTS); do echo "test_$$t"; ./build/host/test_$$t.exe || exit 1; done
	@./build/host/test_mman_move.exe refuse
	@echo "hzposix host tests: $(words $(TESTS))/$(words $(TESTS)) suites passed"

build/host/test_media.exe: ../src/horizon_media.c
build/host/test_gpumem.exe: ../src/horizon_media.c ../src/horizon_gpumem.c
build/host/test_detach.exe: ../src/horizon_detach.c
build/host/test_condwait.exe: ../src/horizon_condwait.c
build/host/test_%.exe: tests/test_%.c tests/test.h $(SRC) src/backend_host.c src/backend.h include/hzposix.h
	@mkdir -p build/host
	$(HOSTCC) $(HOSTCFLAGS) -o $@ $< $(SRC) src/backend_host.c -lws2_32

DEVKITPRO ?= /opt/devkitpro
LIBOUNCE  ?= $(DEVKITPRO)/libounce
-include $(LIBOUNCE)/switch2_cpu.mk
A64CC  := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc
A64AR  := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc-ar
A64FLAGS := $(SWITCH2_CPU) $(HZ_DEFINES) -mtp=soft -fPIE -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter -ffunction-sections \
            -D__SWITCH__ -D__SWITCH2__ -I$(LIBOUNCE)/include -Iinclude -Isrc
A64OBJ := $(patsubst src/%.c,build/horizon/%.o,$(SRC) src/backend_horizon.c)

lib: build/horizon/libhzposix.a
build/horizon/libhzposix.a: $(A64OBJ)
	rm -f $@
	$(A64AR) rcs $@ $^
build/horizon/%.o: src/%.c src/backend.h include/hzposix.h
	@mkdir -p build/horizon
	$(A64CC) $(A64FLAGS) -c -o $@ $<

clean:
	rm -rf build
