# relocgen in C: the sidecar generator of relocgen.py, for the console.
#
#   make          both of the below (run inside the devkit image, see horizon/README.md)
#   make host     build/host/relocgen: the CLI with the host gcc, for comparing with relocgen.py
#   make lib      build/switch2/librelocgen.a: relocgen + capstone (X86 only) for aarch64-none-elf
#   make clean
#
# capstone 5.0.7 lives in horizon/build/src/capstone (horizon/fetch.py), the core that the Python
# package capstone 5.0.7 bundles: the same decoder gives the same relocations.
#
# Host variables are spelled HOST*/A64* so the CC/CFLAGS that switch2vars.sh exports don't leak in.

CAPSTONE ?= ../build/src/capstone

SRC := relocgen.c pe.c
HDR := relocgen.h pe.h
CS_SRC := cs.c Mapping.c MCInst.c MCInstrDesc.c MCRegisterInfo.c SStream.c utils.c \
          arch/X86/X86Disassembler.c arch/X86/X86DisassemblerDecoder.c arch/X86/X86IntelInstPrinter.c \
          arch/X86/X86ATTInstPrinter.c arch/X86/X86InstPrinterCommon.c arch/X86/X86Mapping.c arch/X86/X86Module.c
# detail on (a runtime option), no diet, no X86 reduce: what the Python wheel builds, X86 only
CS_DEFS := -DCAPSTONE_HAS_X86 -DCAPSTONE_USE_SYS_DYN_MEM
CS_INC  := -I$(CAPSTONE)/include

HOSTCC     ?= gcc
HOSTAR     ?= ar
HOSTCFLAGS := -O2 -g -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter
HOSTCSFLAGS := -O2 -g -w

DEVKITPRO ?= /opt/devkitpro
LIBOUNCE  ?= $(DEVKITPRO)/libounce
-include $(LIBOUNCE)/switch2_cpu.mk
SWITCH2_CPU ?= -mcpu=cortex-a78c+crypto
A64CC  := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc
A64AR  := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc-ar
A64LD  := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-ld
A64OBJCOPY := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-objcopy
API := relocgen_sidecar relocgen_sidecar_file relocgen_sidecar_name relocgen_peak_bytes relocgen_last_count \
       relocgen_debug_oob relocgen_debug_live
# what the NRO link expects of a static lib (hzposix, app): A78C, soft TLS pointer, PIE, sections for --gc-sections
A64ARCH   := $(SWITCH2_CPU) -mtp=soft -fPIE
A64CFLAGS := $(A64ARCH) -O2 -g -std=gnu11 -ffunction-sections -fdata-sections -D__SWITCH__ -D__SWITCH2__ \
             -Wall -Wextra -Wno-unused-parameter
A64CSFLAGS := $(A64ARCH) -O2 -g -ffunction-sections -fdata-sections -w

HOST_CS_OBJ := $(patsubst %.c,build/host/cs/%.o,$(CS_SRC))
A64_CS_OBJ  := $(patsubst %.c,build/switch2/cs/%.o,$(CS_SRC))
A64_OBJ     := $(patsubst %.c,build/switch2/%.o,$(SRC))

.PHONY: all host lib clean
all: host lib
host: build/host/relocgen
lib: build/switch2/librelocgen.a

build/host/relocgen: relocgen_main.c $(SRC) $(HDR) build/host/libcapstone_x86.a
	$(HOSTCC) $(HOSTCFLAGS) $(CS_INC) -o $@ relocgen_main.c $(SRC) build/host/libcapstone_x86.a

build/host/libcapstone_x86.a: $(HOST_CS_OBJ)
	rm -f $@
	$(HOSTAR) rcs $@ $^

build/host/cs/%.o: $(CAPSTONE)/%.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTCSFLAGS) $(CS_DEFS) $(CS_INC) -I$(CAPSTONE) -c -o $@ $<

# One relocatable object with only the relocgen_* API global: capstone's generic names (insns, find_insn,
# printInt32, decodeInstruction...) and rg_* stay local, so nothing clashes in the NRO link. Sections are kept
# (ld -r), so --gc-sections still drops what is unused.
build/switch2/librelocgen.a: $(A64_OBJ) $(A64_CS_OBJ)
	rm -f $@
	$(A64LD) -r -o build/switch2/relocgen_all.o $^
	$(A64OBJCOPY) $(addprefix --keep-global-symbol=,$(API)) build/switch2/relocgen_all.o
	$(A64AR) rcs $@ build/switch2/relocgen_all.o

build/switch2/%.o: %.c $(HDR)
	@mkdir -p $(dir $@)
	$(A64CC) $(A64CFLAGS) $(CS_INC) -c -o $@ $<

build/switch2/cs/%.o: $(CAPSTONE)/%.c
	@mkdir -p $(dir $@)
	$(A64CC) $(A64CSFLAGS) $(CS_DEFS) $(CS_INC) -I$(CAPSTONE) -c -o $@ $<

clean:
	rm -rf build
