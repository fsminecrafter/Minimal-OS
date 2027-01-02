toolchain_home := $(if $(SUDO_USER),$(shell getent passwd $(SUDO_USER) | cut -d: -f6),$(HOME))
CC := $(toolchain_home)/cross/bin/x86_64-elf-gcc
LD := $(toolchain_home)/cross/bin/x86_64-elf-ld
BUILD_DATE := $(shell date '+%Y-%m-%d %H:%M:%S')
BUILD_DATE_CFLAG := '-DBUILD_DATE="$(BUILD_DATE)"'
# Interrupts taken in ring 0 push their frame onto the interrupted stack,
# which is exactly where the SysV red zone keeps a leaf function's locals.
KERNEL_CFLAGS := -ffreestanding -mno-red-zone
# Set only by tools/debug/https_test.sh: trust a test certificate instead of
# the real roots. Never ship a kernel built with it.
TLS13_CFLAGS :=

QEMU_NETDEV ?= user,id=net0
QEMU_TWO_MCAST ?= 230.0.0.1:12345
QEMU_AUDIO_DRIVER ?= none
# Sound card for 'make run': ac97 or hda (Intel HD Audio + hda-duplex codec).
QEMU_SOUND ?= ac97
qemu_sound_ac97 := -device AC97,audiodev=audio0
qemu_sound_hda := -device intel-hda -device hda-duplex,audiodev=audio0
QEMU_SOUND_DEVICE ?= $(qemu_sound_$(QEMU_SOUND))
HOSTCC ?= gcc
HOST_CFLAGS ?= -std=c11 -Wall -Wextra -Werror -I src/intf
MOSDESK_REPO ?= https://github.com/fsminecrafter/MOSdesk.git
# The MOSdesk submodule; override to build some other checkout.
MOSDESK_DIR ?= MOSdesk
mxplorer_run := build/resources/mxplorer/Mxplorer.run
mxplorer_sources := $(shell find $(MOSDESK_DIR)/Mxplorer -type f 2>/dev/null)
# Package builder: compresses on every core and skips unchanged packages.
MKPKG_JOBS ?= $(shell nproc 2>/dev/null || echo 1)
MKPKG := python3 tools/mkpkg/mkpkg.py -j$(MKPKG_JOBS)

.DEFAULT_GOAL := build-x86_64

# Include module configuration
-include config.mk

# Discover module source files dynamically and filter them by their generated config key.
module_config_key = MODULE_$(subst .,_,$(subst /,_,$(1)))
module_files_relative := $(shell find src/modules -type f \( -name '*.c' -o -name '*.asm' \) -printf '%P\n' | sort)
module_source_files := $(foreach file,$(module_files_relative),$(if $(filter 0,$($(call module_config_key,$(file)))),,src/modules/$(file)))
module_c_source_files := $(filter %.c,$(module_source_files))
module_c_object_files := $(patsubst src/modules/%.c, build/modules/%.o, $(module_c_source_files))

module_asm_source_files := $(filter %.asm,$(module_source_files))
module_asm_object_files := $(patsubst src/modules/%.asm, build/modules/%.o, $(module_asm_source_files))

impl_c_source_files := $(shell find src/impl -name '*.c')
impl_c_object_files := $(patsubst src/impl/%.c, build/impl/%.o, $(impl_c_source_files))

minimassl_kernel_sources := \
	Minimal-OS-SDK/libraries/minimaSSL/src/crypto.c \
	Minimal-OS-SDK/libraries/minimaSSL/src/sha.c \
	Minimal-OS-SDK/libraries/minimaSSL/src/aead.c \
	Minimal-OS-SDK/libraries/minimaSSL/src/cleanse.c \
	Minimal-OS-SDK/libraries/minimaSSL/src/drbg.c \
	Minimal-OS-SDK/libraries/minimaSSL/src/roots_data.c \
	Minimal-OS-SDK/libraries/minimaSSL/src/tls13_kdf.c \
	Minimal-OS-SDK/libraries/minimaSSL/src/x509.c \
	$(wildcard Minimal-OS-SDK/libraries/minimaSSL/src/bearssl/*.c)
minimassl_headers := $(shell find Minimal-OS-SDK/libraries/minimaSSL -name '*.h' 2>/dev/null)
minimassl_kernel_objects := $(patsubst Minimal-OS-SDK/libraries/minimaSSL/src/%.c, build/minimaSSL/%.o, $(minimassl_kernel_sources))
minimassl_slib := dist/x86_64/minimaSSL.slib
install1_source := src/resources/install1
install1_mpkg := build/resources/install1.mpkg
install1_object := build/resources/install1_mpkg.o
install2_base_source := src/resources/install2
install2_source := $(install2_base_source)
install2_mpkg := build/resources/install2.mpkg
install2_object := build/resources/install2_mpkg.o
dlr_source_files := $(shell find Minimal-OS-SDK/programs/dlr -type f \( -name '*.c' -o -name '*.h' \) 2>/dev/null)
dlr_run := $(install2_source)/dlr.run
dlrconnect_run := $(install2_source)/dlrconnect.run
# FarcadeGL demo (SDK programs/fglcube), installed as 0:/programs/fglcube.run
fglcube_run := $(install2_base_source)/fglcube.run
fglcube_sources := $(wildcard Minimal-OS-SDK/programs/fglcube/*.c) \
	Minimal-OS-SDK/include/farcadegl.h Minimal-OS-SDK/include/fgpu_abi.h
# Self-test for the C-library syscalls (futex, TLS, clocks, stat/rename,
# chdir, spawn/wait): SDK programs/os0test, installed as 0:/programs/os0test.run.
os0test_run := $(install2_base_source)/os0test.run
os0test_sources := $(wildcard Minimal-OS-SDK/programs/os0test/*.c) \
	Minimal-OS-SDK/include/thread.h Minimal-OS-SDK/include/process.h Minimal-OS-SDK/include/syscall.h
# Deliver Manager, the window for Deliver (SDK programs/delivermanager),
# installed as 0:/programs/DeliverManager.run. It is built from the same
# Deliver code as dlr.run.
delivermanager_run := $(install2_base_source)/DeliverManager.run
delivermanager_sources := $(shell find Minimal-OS-SDK/programs/delivermanager -type f 2>/dev/null) \
	$(dlr_source_files) Minimal-OS-SDK/include/easyui.h Minimal-OS-SDK/include/easyui_text.h
# The SDK's shared libraries (Minimal-OS-SDK/libraries), installed as
# 0:/programs/libraries/*.slib. Programs load them when they need them (slib.h).
libraries_made := $(addprefix $(install2_base_source)/libraries/,$(addsuffix .slib,image archive json http config))
libraries_sources := $(shell find Minimal-OS-SDK/libraries -name '*.[ch]' ! -path '*/tests/*' ! -path '*/minimaSSL/*' 2>/dev/null) \
	$(wildcard Minimal-OS-SDK/include/slib/*.h) Minimal-OS-SDK/include/slib.h Minimal-OS-SDK/include/minimalos.h \
	Minimal-OS-SDK/build.sh Minimal-OS-SDK/slib.ld Minimal-OS-SDK/slibcrt.c Minimal-OS-SDK/libraries/build.sh
install3_base_source := src/resources/install3
install3_source := $(install3_base_source)
install3_mpkg := build/resources/install3.mpkg
install3_object := build/resources/install3_mpkg.o

ifeq ($(MOSDESK),1)
install2_source := build/resources/mosdesk-install/install2
install3_source := build/resources/mosdesk-install/install3
mosdesk_install_dep := mosdesk-stage
endif

# The packages are rebuilt when switching between plain and MOSDESK=1 builds.
build_mode := $(if $(filter 1,$(MOSDESK)),mosdesk,plain)
mode_stamp := build/resources/mode-$(build_mode).stamp
$(mode_stamp):
	mkdir -p $(dir $@)
	rm -f build/resources/mode-*.stamp
	touch $@

# Everything in install2 is built, so a fresh clone has no such directory.
$(install2_base_source):
	mkdir -p $@

install2_files := $(shell find $(install2_source) -type f 2>/dev/null)
install3_files := $(shell find $(install3_source) -type f 2>/dev/null)
install2_tree_deps := $(install2_source) $(install2_files)
install3_tree_deps := $(install3_source) $(install3_files)

# In MOSdesk mode the install trees are created by mosdesk-stage, so they
# cannot be listed as prerequisites (make -j would look for them too early).
ifeq ($(MOSDESK),1)
install2_tree_deps :=
install3_tree_deps :=
endif

impl_asm_source_files := $(filter-out src/impl/boot/ap_trampoline.asm, $(shell find src/impl -name '*.asm'))
impl_asm_object_files := $(patsubst src/impl/%.asm, build/impl/%.o, $(impl_asm_source_files))

ap_trampoline_bin := build/impl/boot/ap_trampoline.bin
ap_trampoline_object := build/impl/boot/ap_trampoline.o

source_object_files := $(module_c_object_files) $(module_asm_object_files) \
	$(impl_c_object_files) $(impl_asm_object_files) $(ap_trampoline_object) \
	$(minimassl_kernel_objects) $(install1_object) $(install2_object) $(install3_object)

audio_player_enabled := $(if $(filter 0,$(MODULE_Audio_audio_c)),,1)
audio_wav_files := $(if $(audio_player_enabled),$(shell find src/resources -name '*.wav'),)
audio_obj_files_src := $(if $(audio_player_enabled),$(shell find src/resources -name '*.o'),)
audio_obj_files_build := $(patsubst src/resources/%.wav, build/resources/%.o, $(audio_wav_files))
audio_object_files := $(audio_obj_files_build) $(audio_obj_files_src)
header_files := $(shell find src/intf -name '*.h')

.PHONY: FORCE
FORCE:

build/modules/%.o: src/modules/%.c $(header_files)
	mkdir -p $(dir $@)
	$(CC) $(BUILD_DATE_CFLAG) -c -I src/intf $(KERNEL_CFLAGS) $< -o $@

# The NVIDIA backend compiles FGPU's built-in programs with the SDK's
# FGSL compiler.
build/modules/GPU/fgpu_backend_nv.o: src/modules/GPU/fgpu_backend_nv.c $(header_files) \
	Minimal-OS-SDK/include/fglsl.h
	mkdir -p $(dir $@)
	$(CC) $(BUILD_DATE_CFLAG) -c -I src/intf -idirafter Minimal-OS-SDK/include \
		$(KERNEL_CFLAGS) $< -o $@

# The JIT self-check compiles FGSL sources in the kernel too.
build/modules/GPU/fgpu_jit_selfcheck.o: src/modules/GPU/fgpu_jit_selfcheck.c $(header_files) \
	Minimal-OS-SDK/include/fglsl.h
	mkdir -p $(dir $@)
	$(CC) $(BUILD_DATE_CFLAG) -c -I src/intf -idirafter Minimal-OS-SDK/include \
		$(KERNEL_CFLAGS) $< -o $@

build/modules/Media/vid_decode.o: src/modules/Media/vid_decode.c $(header_files) \
	Minimal-OS-SDK/include/mosmedia.h Minimal-OS-SDK/include/mosmedia_motion.h
	mkdir -p $(dir $@)
	$(CC) $(BUILD_DATE_CFLAG) -c -I src/intf -I Minimal-OS-SDK/include \
		$(KERNEL_CFLAGS) $< -o $@

build/modules/%.o: src/modules/%.asm
	mkdir -p $(dir $@)
	nasm -f elf64 $< -o $@

build/impl/%.o: src/impl/%.c $(header_files)
	mkdir -p $(dir $@)
	$(CC) $(BUILD_DATE_CFLAG) $(TLS13_CFLAGS) -c -I src/intf -I Minimal-OS-SDK/libraries/minimaSSL/include $(KERNEL_CFLAGS) $< -o $@

build/impl/kernel/main.o: FORCE

# Folders are searched as text, with interrupts off.
build/impl/filesystem/minimafs.o: KERNEL_CFLAGS += -O2 -mgeneral-regs-only

# -O2: public-key arithmetic is slow without it, and syscalls run it with
# interrupts off.
build/minimaSSL/%.o: Minimal-OS-SDK/libraries/minimaSSL/src/%.c $(header_files) $(minimassl_headers)
	mkdir -p $(dir $@)
	$(CC) -c -I src/intf \
		-I Minimal-OS-SDK/libraries/minimaSSL/include \
		-I Minimal-OS-SDK/libraries/minimaSSL/src \
		$(KERNEL_CFLAGS) -O2 -mgeneral-regs-only -fno-builtin $< -o $@

build/impl/%.o: src/impl/%.asm src/impl/simd_save.inc
	mkdir -p $(dir $@)
	nasm -f elf64 -I src/impl/ $< -o $@

$(ap_trampoline_bin): src/impl/boot/ap_trampoline.asm
	mkdir -p $(dir $@)
	nasm -f bin $< -o $@

$(ap_trampoline_object): $(ap_trampoline_bin)
	objcopy -I binary -O elf64-x86-64 -B i386 \
		--redefine-sym _binary_build_impl_boot_ap_trampoline_bin_start=_binary_ap_trampoline_bin_start \
		--redefine-sym _binary_build_impl_boot_ap_trampoline_bin_end=_binary_ap_trampoline_bin_end \
		$< $@

build/resources/%.o: src/resources/%.wav tools/audioconverter/wavtoadi.py
	mkdir -p $(dir $@)
	python3 tools/audioconverter/wavtoadi.py --format IADPCM --object-file $< $@

.PHONY: minimaSSL-slib
minimaSSL-slib: $(wildcard Minimal-OS-SDK/libraries/minimaSSL/src/*.c) $(minimassl_kernel_sources)
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/build.sh --slib Minimal-OS-SDK/libraries/minimaSSL
	mkdir -p $(dir $(minimassl_slib))
	cp Minimal-OS-SDK/minimaSSL.slib $(minimassl_slib)

$(install1_source)/minimaSSL.slib: minimaSSL-slib
	mkdir -p $(install1_source)
	cp $(minimassl_slib) $@

$(install1_mpkg): $(install1_source)/minimaSSL.slib tools/mkpkg/mkpkg.py
	mkdir -p $(dir $@)
	$(MKPKG) $(install1_source) $@ --store

$(install1_object): $(install1_mpkg)
	mkdir -p $(dir $@)
	objcopy -I binary -O elf64-x86-64 -B i386 \
		--redefine-sym _binary_build_resources_install1_mpkg_start=_binary_install1_mpkg_start \
		--redefine-sym _binary_build_resources_install1_mpkg_end=_binary_install1_mpkg_end \
		$< $@

$(install2_mpkg): $(mode_stamp) $(mosdesk_install_dep) $(install2_tree_deps) $(dlr_run) $(dlrconnect_run) $(fglcube_run) $(os0test_run) $(delivermanager_run) $(libraries_made) tools/mkpkg/mkpkg.py
	mkdir -p $(dir $@)
	$(MKPKG) $(install2_source) $@ --store

$(dlr_run): $(dlr_source_files) Minimal-OS-SDK/build.sh Minimal-OS-SDK/crt0.c Minimal-OS-SDK/link.ld
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/build.sh Minimal-OS-SDK/programs/dlr

$(libraries_made) &: $(libraries_sources)
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/libraries/build.sh $(CURDIR)/$(install2_base_source)/libraries

$(fglcube_run): $(fglcube_sources) Minimal-OS-SDK/build.sh Minimal-OS-SDK/crt0.c Minimal-OS-SDK/link.ld
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/build.sh Minimal-OS-SDK/programs/fglcube --output $(CURDIR)/$@

$(os0test_run): $(os0test_sources) Minimal-OS-SDK/build.sh Minimal-OS-SDK/crt0.c Minimal-OS-SDK/link.ld
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/build.sh Minimal-OS-SDK/programs/os0test --output $(CURDIR)/$@

$(delivermanager_run): $(delivermanager_sources) Minimal-OS-SDK/build.sh Minimal-OS-SDK/crt0.c Minimal-OS-SDK/link.ld
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/build.sh Minimal-OS-SDK/programs/delivermanager --output $(CURDIR)/$@

$(dlrconnect_run): $(dlr_source_files) Minimal-OS-SDK/build.sh Minimal-OS-SDK/crt0.c Minimal-OS-SDK/link.ld
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/build.sh --worker Minimal-OS-SDK/programs/dlr

$(install2_object): $(install2_mpkg)
	mkdir -p $(dir $@)
	objcopy -I binary -O elf64-x86-64 -B i386 \
		--redefine-sym _binary_build_resources_install2_mpkg_start=_binary_install2_mpkg_start \
		--redefine-sym _binary_build_resources_install2_mpkg_end=_binary_install2_mpkg_end \
		$< $@

$(install3_mpkg): $(mode_stamp) $(mosdesk_install_dep) $(install3_tree_deps) tools/mkpkg/mkpkg.py
	mkdir -p $(dir $@)
	$(MKPKG) $(install3_source) $@ --store

$(install3_object): $(install3_mpkg)
	mkdir -p $(dir $@)
	objcopy -I binary -O elf64-x86-64 -B i386 \
		--redefine-sym _binary_build_resources_install3_mpkg_start=_binary_install3_mpkg_start \
		--redefine-sym _binary_build_resources_install3_mpkg_end=_binary_install3_mpkg_end \
		$< $@

# Install payload: GRUB's boot images for the 'install' command. GRUB loads
# it as the boot module "mosinst" (and the kernel file as "moskernel"). GRUB's BIOS core
# looks for its files on partition 1 of the boot disk; GRUB for UEFI uses
# the partition it was started from (the EFI System Partition).
GRUB_PC_DIR ?= /usr/lib/grub/i386-pc
GRUB_EFI_DIR ?= /usr/lib/grub/x86_64-efi
GRUB_INSTALL_MODULES := part_gpt part_msdos fat normal multiboot2 configfile \
	all_video boot echo test gfxterm gfxterm_background gfxmenu png font smbios regexp
installer_dir := build/installer
installer_mpkg := targets/x86_64/iso/boot/mosinst.mpkg

.PHONY: installer-payload
installer-payload:
	rm -rf $(installer_dir)
	mkdir -p $(installer_dir)
	# The kernel itself is not in here: GRUB loads boot/kernel.bin a second
	# time as the "moskernel" module, so it is not stored twice.
	cp $(GRUB_PC_DIR)/boot.img $(installer_dir)/boot.img
	cp targets/x86_64/iso/boot/grub/theme/* $(installer_dir)/
	grub-mkimage -d $(GRUB_PC_DIR) -O i386-pc -o $(installer_dir)/core.img \
		-p '(,1)/boot/grub' biosdisk $(GRUB_INSTALL_MODULES)
	@if [ -d "$(GRUB_EFI_DIR)" ]; then \
		grub-mkimage -d $(GRUB_EFI_DIR) -O x86_64-efi -o $(installer_dir)/bootx64.efi \
			-p /boot/grub $(GRUB_INSTALL_MODULES); \
	else \
		echo "installer: $(GRUB_EFI_DIR) missing (install grub-efi-amd64-bin);" \
			"installed disks and the ISO will boot with BIOS only" >&2; \
	fi
	$(MKPKG) $(installer_dir) $(installer_mpkg) --store

# GPU firmware (tools/gpu/setup-gpu.sh, 'make gpu-setup'): when firmware/
# holds files, they go on the ISO as boot/mosfirmware.mpkg. GRUB loads it as
# the "mosfirmware" module only if it is there, and the kernel unpacks it into
# 0:/firmware whenever it sets up a system volume (RamFS, format, install).
GPU_FIRMWARE_DIR ?= firmware
firmware_mpkg := targets/x86_64/iso/boot/mosfirmware.mpkg

.PHONY: firmware-payload
firmware-payload:
	@if [ -n "$$(find $(GPU_FIRMWARE_DIR) -type f 2>/dev/null | head -n 1)" ]; then \
		$(MKPKG) $(GPU_FIRMWARE_DIR) $(firmware_mpkg) --store && \
		echo "firmware: $(GPU_FIRMWARE_DIR)/ packed into the ISO as boot/mosfirmware.mpkg"; \
	else \
		rm -f $(firmware_mpkg); \
	fi

# make gpu-setup                     RTX 2060
# make gpu-setup GPU="GTX 1660 Ti"   another card (or a chip: GPU=tu116)
# make gpu-setup GPU=--detect        the NVIDIA card in this PC
# make gpu-remove                    build without firmware again
GPU ?= RTX 2060
.PHONY: gpu-setup gpu-remove
gpu-setup:
	tools/gpu/setup-gpu.sh --out $(GPU_FIRMWARE_DIR) $(GPU)

gpu-remove:
	tools/gpu/setup-gpu.sh --out $(GPU_FIRMWARE_DIR) --remove

# What developers get on the ISO: the boot module "mostools", which setup
# unpacks at the root of the drive.
#   TOOLS=1   (the default) the C and C++ compiler, 0:/gcc. The SDK's
#             toolchain/build.sh makes it from source, once: 15 to 40 minutes.
#             After that it comes from TOOLCHAIN_CACHE. TOOLS=0 leaves it out.
#   SDK=1     the SDK as well, 0:/sdk, with msdk, which builds .run apps.
#   JAVA=1    Java 25 (java, javac, jar), 0:/java, and what Linux programs
#             need, 0:/linux. tools/java/build.sh downloads it once, 146 MB.
# TOOLS_ADD puts more on the drive: TOOLS_ADD="work/a.c=path/to/a.c".
TOOLS ?= 1
SDK ?= 0
JAVA ?= 0
TOOLS_ADD ?=
JAVA_CACHE ?= $(HOME)/.cache/minimal-os/java
TOOLCHAIN_CACHE ?= $(HOME)/.cache/minimal-os/toolchain
gcc_on = $(filter 1,$(TOOLS) $(SDK))
tools_on = $(filter 1,$(TOOLS) $(SDK) $(JAVA))
tools_names = $(if $(gcc_on),compiler) $(if $(filter 1,$(SDK)),SDK) $(if $(filter 1,$(JAVA)),Java)
tools_mpkg := build/tools/mostools.mpkg
msdk_program := build/tools/msdk
sdk_parts := include docs examples crt0.c slibcrt.c link.ld slib.ld README.md LICENSE
sdk_add = $(foreach part,$(sdk_parts),sdk/$(part)=Minimal-OS-SDK/$(part)) gcc/bin/msdk=$(msdk_program)
# The package stays in build/ and is put on the ISO by name.
tools_graft = $(if $(tools_on),boot/mostools.mpkg.gz=$(tools_mpkg).gz)

# OpenGL, GLFW and ALSA for Linux programs: ours, next to Linux's own libraries.
linux_libs := build/linuxlibs/libGL.so.1 build/linuxlibs/libglfw.so.3 build/linuxlibs/libasound.so.2
build/linuxlibs/libglfw.so.3 build/linuxlibs/libasound.so.2: build/linuxlibs/libGL.so.1
build/linuxlibs/libGL.so.1: linuxlibs/build.sh $(wildcard linuxlibs/*/*.[ch]) src/intf/x86_64/fgpu_abi.h src/intf/x86_64/syscall.h
	linuxlibs/build.sh build/linuxlibs

# Project Zomboid from your own Steam account, on a drive of its own (PZ_DISK):
#   make pz PZ_USER=name       steamcmd asks for the password. tools/pz/get.sh says more.
#   make run-pz                the desktop with Java in QEMU, with that drive (1:/ once it is mounted)
# 'make clean' leaves the drive: saved games are on it.
PZ_USER ?=
PZ_DISK ?= pz.img
.PHONY: pz run-pz
pz:
	@tools/pz/get.sh "$(PZ_USER)" "$(PZ_DISK)"
run-pz:
	@test -e "$(PZ_DISK)" || { echo "There is no $(PZ_DISK) yet: make pz PZ_USER=your-steam-name"; exit 1; }
	$(MAKE) JAVA=1 MOSDESK=1 QEMU_SMP=4 QEMU_MEM=7G \
		QEMU_MORE="-drive id=pz,file=$(PZ_DISK),if=none,format=raw -device ide-hd,drive=pz,bus=ahci.2" run

.PHONY: toolchain tools-payload
toolchain:
	@Minimal-OS-SDK/toolchain/build.sh "$(TOOLCHAIN_CACHE)"

tools-payload: $(if $(filter 1,$(JAVA)),$(linux_libs))
	@if [ -z "$(tools_on)" ]; then exit 0; fi; set -e; \
	root=; java=; \
	if [ -n "$(gcc_on)" ]; then root=$$(Minimal-OS-SDK/toolchain/build.sh "$(TOOLCHAIN_CACHE)"); fi; \
	if [ "$(JAVA)" = 1 ]; then \
		java=$$(tools/java/build.sh "$(JAVA_CACHE)"); \
		if [ -z "$$root" ]; then root=$$java; java=; fi; \
	fi; \
	mkdir -p $(dir $(tools_mpkg)); \
	if [ "$(SDK)" = 1 ]; then \
		"$$root/../cross/bin/x86_64-minimalos-linux-musl-gcc" --sysroot="$$root/../sysroot" -O2 -s -Wall -o $(msdk_program) Minimal-OS-SDK/programs/msdk/msdk.c; \
	fi; \
	$(MKPKG) "$$root" $(tools_mpkg) --store $(addprefix --add ,$(if $(filter 1,$(SDK)),$(sdk_add)) $(TOOLS_ADD)) \
		$${java:+--add java=$$java/java --add linux=$$java/linux} \
		$(if $(filter 1,$(JAVA)),$(foreach lib,$(linux_libs),--add linux/lib/x86_64-linux-gnu/$(notdir $(lib))=$(lib))); \
	if ! [ $(tools_mpkg).gz -nt $(tools_mpkg) ]; then \
		gzip -9 -n -c $(tools_mpkg) > $(tools_mpkg).part; mv $(tools_mpkg).part $(tools_mpkg).gz; \
	fi; \
	echo "tools: $(strip $(tools_names)) on the ISO as boot/mostools.mpkg.gz"

.PHONY: build-x86_64
build-x86_64: minimaSSL-slib $(source_object_files) $(audio_object_files)
	mkdir -p dist/x86_64
	$(LD) -o dist/x86_64/kernel.bin -T targets/x86_64/linker.ld $(source_object_files) $(audio_object_files)
	cp dist/x86_64/kernel.bin targets/x86_64/iso/boot/kernel.bin
	$(MAKE) --no-print-directory installer-payload
	$(MAKE) --no-print-directory firmware-payload
	$(MAKE) --no-print-directory games-payload
	$(MAKE) --no-print-directory tools-payload
	# grub-mkrescue makes a BIOS + UEFI hybrid image when both GRUB
	# platforms are installed (grub-pc-bin, grub-efi-amd64-bin, mtools).
	grub-mkrescue -o dist/x86_64/kernel.iso targets/x86_64/iso $(tools_graft)

.PHONY: clean
clean:
	rm -rf build dist Minimal-OS-SDK/build
	find . -type f -name '*.run' -delete
	rm -f Minimal-OS-SDK/minimaSSL.slib src/resources/install1/minimaSSL.slib
	rm -rf src/resources/install2/libraries

.PHONY: audio
audio: $(audio_obj_files_build) $(audio_obj_files_src)

src/resources/%.o: src/resources/%.wav
	python3 tools/audioconverter/wavtoheader.py $< $@

# 'run' also attaches an empty second disk (sparse file, takes no space
# until written) for the installer, and gives the virtual GPU 64 MiB VRAM.
INSTALL_DISK ?= install-target.img
INSTALL_DISK_SIZE ?= 8G
QEMU_MORE ?=
QEMU_VGA ?= -vga none -device VGA,vgamem_mb=64
# Must come after '-device ahci,id=ahci' on the command line (it uses bus ahci.1).
QEMU_INSTALL_DISK = -drive id=disk1,file=$(INSTALL_DISK),if=none,format=raw -device ide-hd,drive=disk1,bus=ahci.1
OVMF_CODE ?= /usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS ?= /usr/share/OVMF/OVMF_VARS_4M.fd

$(INSTALL_DISK):
	truncate -s $(INSTALL_DISK_SIZE) $@

# H5: the guest CPU. The default qemu64 has no SSE4.1/AVX2, so the shader JIT would stay
# off. With KVM (usable /dev/kvm, also WSL2) the host CPU is passed through; under TCG
# 'max' exposes SSE4.1 and AVX2. Override with QEMU_CPU= / QEMU_ACCEL= (e.g. QEMU_CPU="-cpu qemu64").
ifeq ($(shell test -r /dev/kvm -a -w /dev/kvm && echo yes),yes)
QEMU_ACCEL ?= -accel kvm
QEMU_CPU ?= -cpu host
else
QEMU_ACCEL ?=
QEMU_CPU ?= -cpu max
endif
QEMU_SMP ?= 2
QEMU_MEM ?= 1024M

.PHONY: run
run: build-x86_64 $(INSTALL_DISK)
	qemu-system-x86_64 $(QEMU_ACCEL) $(QEMU_CPU) -smp $(QEMU_SMP) -cdrom dist/x86_64/kernel.iso -m $(QEMU_MEM) $(QEMU_VGA) -boot d -d guest_errors,int,cpu_reset,unimp -D qemu.log -serial stdio -device piix3-usb-uhci,id=uhci -device usb-kbd,bus=uhci.0,port=1 -device usb-mouse,bus=uhci.0,port=2 -audiodev $(QEMU_AUDIO_DRIVER),id=speaker -machine pcspk-audiodev=speaker  -audiodev $(QEMU_AUDIO_DRIVER),id=audio0 $(QEMU_SOUND_DEVICE) -device ahci,id=ahci -drive id=disk0,file=sata256.img,if=none,format=raw -device ide-hd,drive=disk0,bus=ahci.0 $(QEMU_INSTALL_DISK) $(QEMU_MORE) -netdev $(QEMU_NETDEV) -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

# The Farcade Engine dev loop: 8 CPUs (the CPU backend renders on every core) and 8 GiB.
.PHONY: run-engine
run-engine:
	$(MAKE) QEMU_SMP=8 QEMU_MEM=8G run

.PHONY: mosdesk-build mosdesk-stage mosdesk-dlr run-mosdesk
# MOSDESK_USE_LOCAL=1 builds the checkouts as they are (no submodule
# fetching), e.g. when MOSdesk and the SDK have unpushed changes. Otherwise
# synchronize the pinned SDK so its headers match the kernel ABI.
MOSDESK_USE_LOCAL ?= 0

mosdesk-build:
	mkdir -p $(dir $(MOSDESK_DIR))
	@if [ "$(MOSDESK_USE_LOCAL)" = 1 ]; then exit 0; fi; \
	git submodule update --init --recursive Minimal-OS-SDK
	@if [ "$(MOSDESK_USE_LOCAL)" = 1 ] || [ -e "$(MOSDESK_DIR)/.git" ]; then exit 0; fi; \
	if ! git submodule update --init "$(MOSDESK_DIR)"; then \
		echo "mosdesk-build: pinned MOSdesk commit is not on the remote; using its latest default branch" >&2; \
		git submodule update --init --remote "$(MOSDESK_DIR)"; \
	fi
	@if [ "$(MOSDESK_USE_LOCAL)" = 1 ]; then exit 0; fi; \
	for sub in $$(git -C "$(MOSDESK_DIR)" config -f .gitmodules --get-regexp 'submodule\..*\.path' | awk '{print $$2}'); do \
		[ -e "$(MOSDESK_DIR)/$$sub/.git" ] && continue; \
		if ! git -C "$(MOSDESK_DIR)" submodule update --init "$$sub"; then \
			echo "mosdesk-build: pinned $$sub is not on the remote; using its latest default branch" >&2; \
			git -C "$(MOSDESK_DIR)" submodule update --init --remote "$$sub"; \
		fi; \
	done
	# MOSdesk is built with this checkout's SDK: its apps talk to this
	# kernel, so they must use the same syscall headers.
	CC=$(CC) LD=$(LD) MKPKG_TOOL=$(CURDIR)/tools/mkpkg/mkpkg.py MKPKG_JOBS=$(MKPKG_JOBS) \
		MOSDESK_SDK_DIR=$(CURDIR)/Minimal-OS-SDK $(MOSDESK_DIR)/mosdesk/build.sh

$(mxplorer_run): mosdesk-build $(mxplorer_sources) Minimal-OS-SDK/build.sh
	mkdir -p $(dir $@)
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/build.sh --output $(CURDIR)/$@ $(MOSDESK_DIR)/Mxplorer

# What goes on the desktop ISO: MXPLORER=0 leaves out the web browser,
# EXTRAS=0 leaves out the apps listed in EXTRA_APPS.
MXPLORER ?= 1
EXTRAS ?= 1
EXTRA_APPS ?= golf code snake cube paint calc clock

mosdesk-stage: mosdesk-dlr $(mxplorer_run) $(dlr_run) $(dlrconnect_run) $(fglcube_run) $(os0test_run) $(delivermanager_run) $(libraries_made)
	rm -rf build/resources/mosdesk-install
	mkdir -p build/resources/mosdesk-install/install2/mosWM \
		build/resources/mosdesk-install/install2/Mxplorer \
		build/resources/mosdesk-install/install3
	cp -a $(install2_base_source)/. build/resources/mosdesk-install/install2/
	cp -a $(install3_base_source)/. build/resources/mosdesk-install/install3/
	# The MOSdesk package is rooted at 0:/; install2 is unpacked into 0:/programs.
	cp -a $(MOSDESK_DIR)/mosdesk/dist/mosdesk/programs/. build/resources/mosdesk-install/install2/
	cp $(mxplorer_run) build/resources/mosdesk-install/install2/Mxplorer.run
	cp -a $(MOSDESK_DIR)/Mxplorer/Resources build/resources/mosdesk-install/install2/Mxplorer/
	cp -a $(MOSDESK_DIR)/mosWM/dist/mosWM/programs/mosWM/. build/resources/mosdesk-install/install2/mosWM/
	cp $(MOSDESK_DIR)/mosWM/dist/mosWM/services/mosWM.service build/resources/mosdesk-install/install3/mosWM.service
	@if [ "$(MXPLORER)" = 0 ]; then \
		rm -rf build/resources/mosdesk-install/install2/Mxplorer.run \
			build/resources/mosdesk-install/install2/Mxplorer; \
	fi
	@if [ "$(EXTRAS)" = 0 ]; then \
		for app in $(EXTRA_APPS); do \
			rm -f build/resources/mosdesk-install/install2/mos_$$app.run; \
		done; \
	fi

run-mosdesk:
	$(MAKE) MOSDESK=1 run

# ---------------------------------------------------------------- Doom
# Doom (1993) for MOSdesk: id Software's GPL engine (doomgeneric) on
# FarcadeGL, from Minimal-OS-SDK/programs/doom.
#   make mosdesk-doom          the desktop ISO with Doom, like 'make mosdesk'
#   make run-mosdesk-doom      the same in QEMU
#   make mosdesk-doom DOOM_WAD=/path/to/DOOM.WAD   your own game data
# The game data is Freedoom: Phase 1 (free, BSD licence), downloaded once
# and checked against its SHA-256. id's own WADs are not free to share, so
# they are only used when you point DOOM_WAD at your copy (doom.wad,
# doomu.wad, doom1.wad or doom2.wad). Doom.run and Doom/ go on the ISO as
# the "mosgames" boot module, which setup unpacks into 0:/programs; the
# launcher lists Doom there. Plain 'make mosdesk' leaves Doom out.
DOOM ?= 0
DOOM_WAD ?=
DOOM_DIR := Minimal-OS-SDK/programs/doom
doom_sources = $(shell find $(DOOM_DIR) -type f \( -name '*.c' -o -name '*.h' -o -path '*/Resources/*' \) ! -path '*/tests/*' 2>/dev/null)
doom_run := build/games/Doom.run
games_mpkg := targets/x86_64/iso/boot/mosgames.mpkg
FREEDOOM_VERSION := 0.13.0
FREEDOOM_ZIP := build/downloads/freedoom-$(FREEDOOM_VERSION).zip
FREEDOOM_URL := https://github.com/freedoom/freedoom/releases/download/v$(FREEDOOM_VERSION)/freedoom-$(FREEDOOM_VERSION).zip
FREEDOOM_SHA256 := 3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59

$(doom_run): $(doom_sources) Minimal-OS-SDK/build.sh Minimal-OS-SDK/crt0.c Minimal-OS-SDK/link.ld
	mkdir -p $(dir $@)
	CC=$(CC) LD=$(LD) Minimal-OS-SDK/build.sh --output $(CURDIR)/$@ $(DOOM_DIR)

$(FREEDOOM_ZIP):
	mkdir -p $(dir $@)
	curl -fL --retry 3 -o $@.part $(FREEDOOM_URL)
	echo "$(FREEDOOM_SHA256)  $@.part" | sha256sum -c -
	mv $@.part $@

.PHONY: doom-sdk doom-stage games-payload mosdesk-doom run-mosdesk-doom
# build/games/stage holds exactly what goes into the module.
doom-stage: $(doom_run) $(if $(DOOM_WAD),,$(FREEDOOM_ZIP))
	rm -rf build/games/stage
	mkdir -p build/games/stage/Doom
	cp $(doom_run) build/games/stage/Doom.run
	cp $(DOOM_DIR)/README.md build/games/stage/Doom/README.md
	cp $(DOOM_DIR)/COPYING build/games/stage/Doom/COPYING
	@if [ -n "$(DOOM_WAD)" ]; then \
		[ -f "$(DOOM_WAD)" ] || { echo "DOOM_WAD: $(DOOM_WAD) not found" >&2; exit 1; }; \
		name=$$(basename "$(DOOM_WAD)" | tr 'A-Z' 'a-z'); \
		cp "$(DOOM_WAD)" "build/games/stage/Doom/$$name"; \
		echo "doom: game data $(DOOM_WAD) as Doom/$$name"; \
	else \
		python3 tools/media/extract_freedoom.py $(FREEDOOM_ZIP) $(FREEDOOM_VERSION) build/games/stage/Doom; \
		echo "doom: game data Freedoom $(FREEDOOM_VERSION) (Doom/freedoom1.wad)"; \
	fi

# Called by build-x86_64: packs the stage with DOOM=1 or FE=1, removes the
# module otherwise (so 'make mosdesk' after 'make mosdesk-doom' has no Doom).
games-payload:
	@if [ "$(DOOM)" = 1 ] || [ "$(FE)" = 1 ]; then \
		$(MKPKG) build/games/stage $(games_mpkg) --store && \
		echo "games: build/games/stage/ packed into the ISO as boot/mosgames.mpkg"; \
	else \
		rm -f $(games_mpkg); \
	fi

# Doom is built from the SDK submodule: fetch it first if it is not
# checked out (as mosdesk-build does), then stage in a fresh make that
# sees its files.
doom-sdk:
	@if [ "$(MOSDESK_USE_LOCAL)" = 1 ]; then exit 0; fi; \
	git submodule update --init --recursive Minimal-OS-SDK

mosdesk-doom: doom-sdk
	$(MAKE) doom-stage
	$(MAKE) MOSDESK=1 DOOM=1 build-x86_64

run-mosdesk-doom: doom-sdk
	$(MAKE) doom-stage
	$(MAKE) MOSDESK=1 DOOM=1 run

# ---------------------------------------------------------------- Farcade Engine
# The Farcade Engine editor for MOSdesk, built from the Farcade-Engine repo.
#   make mosdesk-fe            the desktop ISO with the editor, like 'make mosdesk'
#   make run-mosdesk-fe        the same in QEMU
#   make mosdesk-fe DOOM=1     with Doom as well
#   make mosdesk-fe FARCADE_REF=<branch, tag or commit>
#   make mosdesk-fe FARCADE_DIR=/path/to/checkout FARCADE_USE_LOCAL=1
# The engine is cloned into $(FARCADE_DIR) (with its SDK submodule) and
# built with its own 'make os' and this tree's cross compiler. The editor
# (FarcadeEditor.run, plus FarcadeEditor/ with its README and licence) and
# the game player its exports use (feplayer.run) go into the same
# "mosgames" boot module as Doom, which setup unpacks into 0:/programs. Under MOSdesk the editor opens as a window; started without
# the desktop it takes the whole screen.
#   make mosdesk-fe TESTMAP=lite   with a test map: the engine's example world (Are Valley) as a project in
#                                  0:/projects. lite: 4 x 4 km, ~100 MB to download; full: 8 x 8 km, ~1.5 GB
# The map's free assets are downloaded once into $(TESTMAP_CACHE), which 'make clean' leaves alone.
FE ?= 0
TESTMAP ?=
TESTMAP_CACHE ?= $(HOME)/.cache/minimal-os-testmap
FARCADE_REPO ?= https://github.com/fsminecrafter/Farcade-Engine.git
FARCADE_REF ?= main
FARCADE_DIR ?= build/farcade-engine
FARCADE_USE_LOCAL ?= 0
fe_editor_run = $(FARCADE_DIR)/build/os/bin/farcade-editor.run
fe_player_run = $(FARCADE_DIR)/build/os/bin/feplayer.run

.PHONY: fe-fetch fe-build fe-stage fe-testmap-stage fe-games-stage mosdesk-fe run-mosdesk-fe
fe-fetch:
	@if [ "$(FARCADE_USE_LOCAL)" = 1 ]; then \
		[ -d "$(FARCADE_DIR)" ] || { echo "fe-fetch: FARCADE_DIR=$(FARCADE_DIR) does not exist" >&2; exit 1; }; \
		exit 0; \
	fi; \
	if [ ! -e "$(FARCADE_DIR)/.git" ]; then \
		mkdir -p "$(dir $(FARCADE_DIR))" && git clone "$(FARCADE_REPO)" "$(FARCADE_DIR)" || exit 1; \
	fi; \
	git -C "$(FARCADE_DIR)" fetch origin "$(FARCADE_REF)" && \
	git -C "$(FARCADE_DIR)" checkout --detach FETCH_HEAD && \
	git -C "$(FARCADE_DIR)" submodule update --init --recursive && \
	echo "fe-fetch: Farcade Engine at $$(git -C "$(FARCADE_DIR)" rev-parse --short HEAD) ($(FARCADE_REF))"

# The engine's own build, with this tree's cross tools (g++ and ar next to $(CC)).
fe-build: fe-fetch
	$(MAKE) -C "$(FARCADE_DIR)" os OS_CC=$(CC) OS_CXX=$(patsubst %-gcc,%-g++,$(CC)) OS_LD=$(LD) \
		OS_AR=$(patsubst %-gcc,%-ar,$(CC))

# Adds the editor to build/games/stage.
fe-stage: fe-build
	mkdir -p build/games/stage/FarcadeEditor
	cp "$(fe_editor_run)" build/games/stage/FarcadeEditor.run
	# The game player: File > Export game copies it from 0:/programs/feplayer.run.
	if [ -f "$(fe_player_run)" ]; then cp "$(fe_player_run)" build/games/stage/feplayer.run; fi
	cp "$(FARCADE_DIR)/README.md" build/games/stage/FarcadeEditor/README.md
	cp "$(FARCADE_DIR)/LICENSE" build/games/stage/FarcadeEditor/LICENSE
	@echo "fe: FarcadeEditor.run ($$(stat -c %s "$(fe_editor_run)") bytes) staged for 0:/programs"

# The example world, made by the engine's own tools for this PC (docs/example-world.md there). It is made
# again only when the engine's commit changed (always with FARCADE_USE_LOCAL=1).
testmap_name = are-valley$(if $(filter lite,$(TESTMAP)),-lite)
testmap_dir = build/games/testmap/$(testmap_name)
fe-testmap-stage:
	@case "$(TESTMAP)" in lite|full) ;; *) echo "TESTMAP=$(TESTMAP): use lite or full" >&2; exit 1 ;; esac
	@[ -f "$(FARCADE_DIR)/tools/worldgen/build.py" ] || { \
		echo "TESTMAP: this Farcade Engine ($(FARCADE_REF)) has no example world" >&2; exit 1; }
	@rev=$$(git -C "$(FARCADE_DIR)" rev-parse HEAD 2>/dev/null); \
	if [ "$(FARCADE_USE_LOCAL)" != 1 ] && [ -n "$$rev" ] && [ "$$(cat $(testmap_dir).rev 2>/dev/null)" = "$$rev" ]; then \
		echo "testmap: $(testmap_name) is up to date"; exit 0; \
	fi; \
	rm -rf $(testmap_dir) $(testmap_dir).rev && mkdir -p $(testmap_dir) && \
	$(MAKE) -C "$(FARCADE_DIR)" build/host/bin/fe-worldgen build/host/bin/mofconv && \
	python3 "$(FARCADE_DIR)/tools/worldgen/build.py" $(if $(filter lite,$(TESTMAP)),--lite) \
		--cache "$(TESTMAP_CACHE)" --out "$(CURDIR)/$(testmap_dir)" && \
	echo "$$rev" > $(testmap_dir).rev
	mkdir -p build/games/stage/projects
	cp -a $(testmap_dir) build/games/stage/projects/
	@echo "testmap: $$(du -sm $(testmap_dir) | cut -f1) MB staged for 0:/projects/$(testmap_name)"

# The stage from scratch: Doom first when DOOM=1 (doom-stage starts the
# stage afresh), then the editor.
fe-games-stage: doom-sdk
	@if [ "$(DOOM)" = 1 ]; then $(MAKE) doom-stage; else rm -rf build/games/stage; fi
	$(MAKE) fe-stage
	$(if $(filter-out none,$(TESTMAP)),$(MAKE) fe-testmap-stage)

mosdesk-fe: fe-games-stage
	$(MAKE) MOSDESK=1 FE=1 DOOM=$(DOOM) build-x86_64

# The map is on the ISO, on the RAM disk (RamFS boot) and loaded in the editor: more memory unless you set it.
testmap_mem = $(if $(filter file,$(origin QEMU_MEM)),$(if $(filter lite,$(TESTMAP)),QEMU_MEM=4G,$(if $(filter full,$(TESTMAP)),QEMU_MEM=8G)))
run-mosdesk-fe: fe-games-stage
	$(MAKE) MOSDESK=1 FE=1 DOOM=$(DOOM) $(testmap_mem) run

# Serves the built ISO over the LAN so another PC can PXE boot it.
# Needs root for the DHCP/TFTP ports; see docs/netboot.md.
.PHONY: netboot
netboot:
	sudo tools/netboot/netboot.sh serve

# Builds the ISO with the desktop (for a real PC) without starting QEMU.
.PHONY: mosdesk
mosdesk:
	$(MAKE) MOSDESK=1 build-x86_64

# The whole desktop (mosdesk + mosWM + mosWM.service) as one Deliver
# package, laid out like dlr's store (0:/var/dlrd/packages):
#   $(MOSDESK_DLR_DIR)/$(MOSDESK_DLR_NAME)/        files + .pkg manifest
#   $(MOSDESK_DLR_DIR)/$(MOSDESK_DLR_NAME).mpkg    the archive clients download
# Copy both into 0:/var/dlrd/packages and `dlr serve` offers it; clients
# get it with `dlr install MOSdesk` (it installs below 0:/).
MOSDESK_DLR_NAME ?= MOSdesk
MOSDESK_DLR_DIR ?= dist/x86_64/dlr/packages
mosdesk_dlr_pkg := $(MOSDESK_DLR_DIR)/$(MOSDESK_DLR_NAME)
mosdesk_dlr_version = $(shell sed -n 's/^version=//p' $(MOSDESK_DIR)/mosdesk/mosdesk.pkg | head -n 1)

mosdesk-dlr: mosdesk-build $(mxplorer_run)
	rm -rf $(mosdesk_dlr_pkg) $(mosdesk_dlr_pkg).mpkg
	mkdir -p $(mosdesk_dlr_pkg)/programs/Mxplorer $(mosdesk_dlr_pkg)/services
	cp -a $(MOSDESK_DIR)/mosdesk/dist/mosdesk/programs/. $(mosdesk_dlr_pkg)/programs/
	cp $(mxplorer_run) $(mosdesk_dlr_pkg)/programs/Mxplorer.run
	cp -a $(MOSDESK_DIR)/Mxplorer/Resources $(mosdesk_dlr_pkg)/programs/Mxplorer/
	cp -a $(MOSDESK_DIR)/mosWM/dist/mosWM/programs/. $(mosdesk_dlr_pkg)/programs/
	cp -a $(MOSDESK_DIR)/mosWM/dist/mosWM/services/. $(mosdesk_dlr_pkg)/services/
	printf '%s\n' '[Info]' 'name=$(MOSDESK_DLR_NAME)' 'version=$(mosdesk_dlr_version)' \
		'description=MOSdesk desktop: mosWM window manager, Settings and built-in apps' \
		'arch=x86_64' 'operatingsystem=MINIMALOS' '' \
		'# No copy= list: programs/ and services/ install below 0:/' \
		'[Install.minimalos]' 'target=0:/' > $(mosdesk_dlr_pkg)/$(MOSDESK_DLR_NAME).pkg
	# --store like mosWM.mpkg: the wallpapers are already compressed.
	$(MKPKG) $(mosdesk_dlr_pkg) $(mosdesk_dlr_pkg).mpkg --store
	@echo "mosdesk-dlr: Deliver package ready: $(mosdesk_dlr_pkg)/ + $(MOSDESK_DLR_NAME).mpkg"

# ---------------------------------------------------------------- all, packages
#   make all        the desktop ISO with everything: MOSdesk, Doom and the Farcade editor
#                   (the same as 'make mosdesk-fe DOOM=1')
#   make packages   Deliver install packages in build/dlrpackages:
#                     MOSdesk/ + MOSdesk.mpkg, Doom/ + Doom.mpkg, Farcade/ + Farcade.mpkg
#                   Copy them into 0:/var/dlrd/packages and `dlr serve` offers them; clients
#                   install with `dlr install MOSdesk` (Doom, Farcade). Each installs below 0:/.
DLR_PACKAGES_DIR ?= build/dlrpackages

.PHONY: all packages doom-dlr fe-dlr
all:
	$(MAKE) mosdesk-fe DOOM=1

packages:
	$(MAKE) mosdesk-dlr MOSDESK_DLR_DIR=$(DLR_PACKAGES_DIR)
	$(MAKE) doom-dlr fe-dlr DLR_PACKAGES_DIR=$(DLR_PACKAGES_DIR)
	@echo "packages: $(DLR_PACKAGES_DIR)/{MOSdesk,Doom,Farcade}.mpkg (and their folders)"

doom_dlr_pkg = $(DLR_PACKAGES_DIR)/Doom
doom-dlr: doom-sdk
	$(MAKE) $(doom_run) $(if $(DOOM_WAD),,$(FREEDOOM_ZIP))
	rm -rf "$(doom_dlr_pkg)" "$(doom_dlr_pkg).mpkg"
	mkdir -p $(doom_dlr_pkg)/programs/Doom
	cp $(doom_run) $(doom_dlr_pkg)/programs/Doom.run
	cp $(DOOM_DIR)/README.md $(doom_dlr_pkg)/programs/Doom/README.md
	cp $(DOOM_DIR)/COPYING $(doom_dlr_pkg)/programs/Doom/COPYING
	@if [ -n "$(DOOM_WAD)" ]; then \
		[ -f "$(DOOM_WAD)" ] || { echo "DOOM_WAD: $(DOOM_WAD) not found" >&2; exit 1; }; \
		cp "$(DOOM_WAD)" "$(doom_dlr_pkg)/programs/Doom/$$(basename "$(DOOM_WAD)" | tr 'A-Z' 'a-z')"; \
	else \
		python3 tools/media/extract_freedoom.py $(FREEDOOM_ZIP) $(FREEDOOM_VERSION) $(doom_dlr_pkg)/programs/Doom; \
	fi
	printf '%s\n' '[Info]' 'name=Doom' 'version=$(FREEDOOM_VERSION)' \
		'description=Doom for Minimal-OS, with Freedoom game data unless DOOM_WAD was given' \
		'arch=x86_64' 'operatingsystem=MINIMALOS' '' \
		'# programs/Doom.run and programs/Doom/ install below 0:/' \
		'[Install.minimalos]' 'target=0:/' > $(doom_dlr_pkg)/Doom.pkg
	# Stored, not compressed: mkpkg's LZSS (pure Python, one core per file) takes minutes on the 28 MB WAD
	# and saves about half of it; the ISO's games module is stored too.
	$(MKPKG) $(doom_dlr_pkg) $(doom_dlr_pkg).mpkg --store
	@echo "doom-dlr: Deliver package ready: $(doom_dlr_pkg)/ + Doom.mpkg"

fe_dlr_pkg = $(DLR_PACKAGES_DIR)/Farcade
fe-dlr: fe-build
	rm -rf "$(fe_dlr_pkg)" "$(fe_dlr_pkg).mpkg"
	mkdir -p $(fe_dlr_pkg)/programs/FarcadeEditor
	cp "$(fe_editor_run)" $(fe_dlr_pkg)/programs/FarcadeEditor.run
	if [ -f "$(fe_player_run)" ]; then cp "$(fe_player_run)" $(fe_dlr_pkg)/programs/feplayer.run; fi
	cp "$(FARCADE_DIR)/README.md" $(fe_dlr_pkg)/programs/FarcadeEditor/README.md
	cp "$(FARCADE_DIR)/LICENSE" $(fe_dlr_pkg)/programs/FarcadeEditor/LICENSE
	printf '%s\n' '[Info]' 'name=Farcade' "version=0.1.0+$$(git -C "$(FARCADE_DIR)" rev-parse --short HEAD 2>/dev/null || echo local)" \
		'description=Farcade Engine: the editor and the game player (feplayer)' \
		'arch=x86_64' 'operatingsystem=MINIMALOS' '' \
		'# programs/FarcadeEditor.run, feplayer.run and FarcadeEditor/ install below 0:/' \
		'[Install.minimalos]' 'target=0:/' > $(fe_dlr_pkg)/Farcade.pkg
	$(MKPKG) $(fe_dlr_pkg) $(fe_dlr_pkg).mpkg
	@echo "fe-dlr: Deliver package ready: $(fe_dlr_pkg)/ + Farcade.mpkg"

# Boots the disk the installer wrote ($(INSTALL_DISK)) without the CD.
# Boots the ISO in QEMU/KVM showing the guest a Hyper-V interface
# (enlightenments, SynIC, VMBus), the Linux stand-in for a Hyper-V test VM.
# Logs COM1 to build/hyperv/serial.log; see tools/hyperv/README.md.
.PHONY: run-hyperv
run-hyperv: build-x86_64
	tools/hyperv/mosvm.sh run --gui $(HYPERV_ARGS)

.PHONY: run-installed run-installed-uefi
run-installed:
	qemu-system-x86_64 -smp 2 -m 1024M $(QEMU_VGA) -boot c -serial stdio \
		-device piix3-usb-uhci,id=uhci -device usb-kbd,bus=uhci.0,port=1 -device usb-mouse,bus=uhci.0,port=2 \
		-device ahci,id=ahci -drive id=disk0,file=$(INSTALL_DISK),if=none,format=raw -device ide-hd,drive=disk0,bus=ahci.0 \
		-netdev $(QEMU_NETDEV) -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

# Same with UEFI firmware (needs the ovmf package).
run-installed-uefi:
	cp $(OVMF_VARS) build/ovmf-vars.fd
	qemu-system-x86_64 -machine q35 -smp 2 -m 1024M $(QEMU_VGA) -serial stdio \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) -drive if=pflash,format=raw,file=build/ovmf-vars.fd \
		-drive id=disk0,file=$(INSTALL_DISK),if=none,format=raw -device ide-hd,drive=disk0,bus=ide.0 \
		-netdev $(QEMU_NETDEV) -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

.PHONY: run-two
run-two: build-x86_64
	@test -f sata256.img || { echo "run-two: missing sata256.img" >&2; exit 1; }
	@test -f sata256-2.img || cp sata256.img sata256-2.img
	@echo "run-two: starting two MOS guests on multicast LAN $(QEMU_TWO_MCAST)"
	@echo "run-two: addresses are automatic: 192.168.100.2 and 192.168.100.3"
	@trap 'kill $$qemu1 $$qemu2 2>/dev/null || true; wait $$qemu1 $$qemu2 2>/dev/null || true' INT TERM EXIT; \
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -d guest_errors,int,cpu_reset,unimp -D qemu-one.log -serial tcp:127.0.0.1:5566,server=on,wait=off -usb -device usb-kbd -device usb-mouse -audiodev $(QEMU_AUDIO_DRIVER),id=speaker1 -machine pcspk-audiodev=speaker1 -device ahci,id=ahci1 -drive id=disk0,file=sata256.img,if=none,format=raw -device ide-hd,drive=disk0,bus=ahci1.0 -netdev socket,id=net-one,mcast=$(QEMU_TWO_MCAST) -device rtl8139,netdev=net-one,mac=52:54:00:12:34:56 & qemu1=$$!; \
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -d guest_errors,int,cpu_reset,unimp -D qemu-two.log -serial tcp:127.0.0.1:5567,server=on,wait=off -usb -device usb-kbd -device usb-mouse -audiodev $(QEMU_AUDIO_DRIVER),id=speaker2 -machine pcspk-audiodev=speaker2 -device ahci,id=ahci2 -drive id=disk1,file=sata256-2.img,if=none,format=raw -device ide-hd,drive=disk1,bus=ahci2.0 -netdev socket,id=net-two,mcast=$(QEMU_TWO_MCAST) -device rtl8139,netdev=net-two,mac=52:54:00:12:34:57 & qemu2=$$!; \
	wait $$qemu1 $$qemu2

.PHONY: run-audio
run-audio: build-x86_64
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -d guest_errors,int,cpu_reset,unimp -D qemu.log  -usb -device usb-kbd -device usb-mouse -serial stdio -audiodev wav,id=speaker,path=speaker.wav -machine pcspk-audiodev=speaker -audiodev wav,id=audio0,path=ac97.wav -device AC97,audiodev=audio0,audiodev=audio0 -device ahci,id=ahci -drive id=disk0,file=sata256.img,if=none,format=raw -device ide-hd,drive=disk0,bus=ahci.0 -netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

.PHONY: run-sdl
run-sdl: build-x86_64
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -serial stdio -audiodev sdl,id=speaker -machine pcspk-audiodev=speaker -usb -device usb-kbd -device usb-mouse -audiodev sdl,id=audio0 -device AC97,audiodev=audio0 -device ahci,id=ahci -drive id=disk0,file=sata256.img,if=none,format=raw -device ide-hd,drive=disk0,bus=ahci.0 -netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

.PHONY: run-alsa
run-alsa: build-x86_64
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -serial stdio -audiodev alsa,id=speaker -machine pcspk-audiodev=speaker -usb -device usb-kbd -device usb-mouse -audiodev alsa,id=audio0 -device AC97,audiodev=audio0 -device ahci,id=ahci -drive id=disk0,file=sata256.img,if=none,format=raw -device ide-hd,drive=disk0,bus=ahci.0 -netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

.PHONY: run-ps2
run-ps2: build-x86_64
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -serial stdio -audiodev pa,id=speaker -machine pcspk-audiodev=speaker -netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

.PHONY: run-int
run-int: build-x86_64
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -serial stdio -d int -audiodev pa,id=speaker -machine pcspk-audiodev=speaker -usb -device usb-kbd -device usb-mouse -netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

.PHONY: run-de
run-de: build-x86_64
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -d guest_errors,int,cpu_reset,unimp -D qemu.log --no-reboot -serial stdio -audiodev pa,id=speaker -machine pcspk-audiodev=speaker -usb -device usb-kbd -device usb-mouse -netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

.PHONY: run-dex
run-dex: build-x86_64
	qemu-system-x86_64 -smp 2 -cdrom dist/x86_64/kernel.iso -m 1024M -boot d -d guest_errors,int,cpu_reset,unimp -D qemu.log --no-reboot -serial stdio -S -s -usb -device usb-kbd -device usb-mouse -netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device rtl8139,netdev=net0,mac=52:54:00:12:34:56

.PHONY: ci-test
ci-test:
	bash tools/debug/ci_test.sh

.PHONY: ci-os0
ci-os0:
	bash tools/debug/ci_os0.sh

# Linux programs (docs/linux-programs.md); CI_LINUX=--java tests Java too.
.PHONY: ci-linux
ci-linux:
	python3 tools/debug/ci_linux.py $(CI_LINUX)

.PHONY: test-host
test-host: build/tests/host/gfx_blit_tests build/tests/host/fgpu_raster_tests build/tests/host/fgsl_tests \
		build/tests/host/fgpu_bin_tests build/tests/host/fgpu_mip_tests build/tests/host/fgpu_ir_tests build/tests/host/fgpu_jit_tests build/tests/host/fgpu_wide_tests build/tests/host/nv_hw_tests build/tests/host/nv_sass_tests \
		build/tests/host/video_gpu_tests build/tests/host/audio_stream_tests build/tests/host/hid_mouse_tests \
		build/tests/host/media_tests build/tests/host/media_parallel_tests build/tests/host/vimg_tests build/tests/host/vimg_tests_asan \
		build/tools/mosmedia build/tests/host/os0_tests build/tests/host/bootcfg_tests build/tests/host/minimafs_tests \
		build/tests/host/edid_tests build/tests/host/nv_disp_tests
	bash tests/host/tls13_tests.sh
	Minimal-OS-SDK/libraries/tests/build.sh
	./build/tests/host/gfx_blit_tests
	./build/tests/host/fgpu_raster_tests
	./build/tests/host/fgpu_bin_tests
	./build/tests/host/fgpu_mip_tests
	./build/tests/host/fgsl_tests
	./build/tests/host/fgpu_ir_tests
	./build/tests/host/fgpu_jit_tests
	./build/tests/host/fgpu_wide_tests
	./build/tests/host/nv_hw_tests
	./build/tests/host/nv_disp_tests
	./build/tests/host/nv_sass_tests
	./build/tests/host/video_gpu_tests
	./build/tests/host/audio_stream_tests
	./build/tests/host/media_tests
	./build/tests/host/media_parallel_tests
	./build/tests/host/vimg_tests build/tools/mosmedia
	./build/tests/host/vimg_tests_asan
	./build/tests/host/hid_mouse_tests
	./build/tests/host/os0_tests
	./build/tests/host/bootcfg_tests
	./build/tests/host/edid_tests
	./build/tests/host/minimafs_tests
	bash tests/host/mkdisk_tests.sh build/tests/host/minimafs_tests
	bash tests/host/gl/run.sh
	bash tests/host/pz_tests.sh

build/tests/host/audio_stream_tests: tests/host/audio_stream_tests.c src/modules/Audio/audio_streams.c $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -o $@

build/tests/host/bootcfg_tests: tests/host/bootcfg_tests.c src/impl/install/bootcfg.c src/impl/storage/fat32.c $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -o $@

build/tests/host/edid_tests: tests/host/edid_tests.c src/modules/GPU/edid.c $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) -std=gnu11 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-builtin -iquote src/intf $(filter %.c,$^) -o $@

build/tests/host/minimafs_tests: tests/host/minimafs_tests.c src/impl/filesystem/minimafs.c $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) -std=gnu11 -g -O1 -fsanitize=address,undefined -DMINIMAFS_HOST_TEST -fno-builtin -iquote src/intf $(filter %.c,$^) -lpthread -o $@

build/tests/host/hid_mouse_tests: tests/host/hid_mouse_tests.c src/modules/USB/hid_mouse.c src/intf/mouse/hid_mouse.h
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -o $@

build/tests/host/fgpu_raster_tests: tests/host/fgpu_raster_tests.c src/modules/GPU/fgpu_raster.c src/modules/GPU/fgpu_shader.c
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

# Binned vs immediate rasterizer: differential fuzz, watertightness, budget and failure tests.
build/tests/host/fgpu_bin_tests: tests/host/fgpu_bin_tests.c src/modules/GPU/fgpu_raster.c src/modules/GPU/fgpu_shader.c Minimal-OS-SDK/include/fglsl.h
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -lpthread -o $@

# Rasterizer benchmark (immediate vs binned, 1 and N threads); not part of test-host.
.PHONY: bench-fgpu
bench-fgpu: build/tests/host/fgpu_bench
	./build/tests/host/fgpu_bench

build/tests/host/fgpu_bench: tests/host/fgpu_bench.c src/modules/GPU/fgpu_raster.c src/modules/GPU/fgpu_shader.c Minimal-OS-SDK/include/fglsl.h
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -O2 -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -lpthread -Wl,--wrap=fgpu_shader_run_batch -o $@

# FGSL compiler (SDK) + shader checker/machine + rasterizer, end to end.
build/tests/host/fgsl_tests: tests/host/fgsl_tests.c src/modules/GPU/fgpu_raster.c src/modules/GPU/fgpu_shader.c Minimal-OS-SDK/include/fglsl.h Minimal-OS-SDK/include/fgpu_abi.h
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -o $@

build/tests/host/fgpu_ir_tests: tests/host/fgpu_ir_tests.c src/modules/GPU/fgpu_ir.c src/modules/GPU/fgpu_shader.c Minimal-OS-SDK/include/fglsl.h Minimal-OS-SDK/include/fgpu_abi.h $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -o $@

# The shader JIT (x86-64 SSE4.1 / AVX2) against the interpreter, bit for bit.
JIT_SRC := src/modules/GPU/fgpu_jit_x64.c src/modules/GPU/fgpu_ir.c src/modules/GPU/fgpu_shader.c
# Mip chains, level selection, 2x2 quad lod in the rasterizer (interpreter and JIT), 16 texture units.
build/tests/host/fgpu_mip_tests: tests/host/fgpu_mip_tests.c src/modules/GPU/fgpu_raster.c src/modules/GPU/fgpu_shader.c $(JIT_SRC) Minimal-OS-SDK/include/fglsl.h $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -O1 -DFGPU_ENABLE_JIT -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -lpthread -o $@

build/tests/host/fgpu_wide_tests: tests/host/fgpu_wide_tests.c src/modules/GPU/fgpu_raster.c src/modules/GPU/fgpu_shader.c $(JIT_SRC) Minimal-OS-SDK/include/fglsl.h $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -O2 -DFGPU_ENABLE_JIT -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -lpthread -o $@

build/tests/host/fgpu_jit_tests: tests/host/fgpu_jit_tests.c $(JIT_SRC) Minimal-OS-SDK/include/fglsl.h Minimal-OS-SDK/include/fgpu_abi.h $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -O1 -DFGPU_ENABLE_JIT -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -o $@

build/tests/host/fgpu_jit_bench: tests/host/fgpu_jit_bench.c $(JIT_SRC) Minimal-OS-SDK/include/fglsl.h $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -O2 -DFGPU_ENABLE_JIT -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -o $@

# Interpreter vs SSE4.1 vs AVX2 JIT, single thread (not part of test-host).
.PHONY: bench-fgpu-jit
bench-fgpu-jit: build/tests/host/fgpu_jit_bench
	./build/tests/host/fgpu_jit_bench

# Longer differential fuzzing of the JIT: make fuzz-fgpu-jit FUZZ_SECONDS=300 FUZZ_SEED=1
FUZZ_SECONDS ?= 120
FUZZ_SEED ?= 1
.PHONY: fuzz-fgpu-jit
fuzz-fgpu-jit: build/tests/host/fgpu_jit_tests
	./build/tests/host/fgpu_jit_tests --soak $(FUZZ_SECONDS) --seed $(FUZZ_SEED)

# Shader machine code for Turing + 3D pushbuffers, checked against the
# CPU shader machine with a small simulator.
build/tests/host/nv_sass_tests: tests/host/nv_sass_tests.c src/modules/GPU/nv_sass.c src/modules/GPU/nv_3d.c src/modules/GPU/nv_nvdec.c src/modules/GPU/nv_fw.c src/modules/GPU/fgpu_ir.c src/modules/GPU/fgpu_shader.c Minimal-OS-SDK/include/fglsl.h $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -o $@

# The motion codec's colour conversion as a shader: exactly the CPU's pixels.
build/tests/host/video_gpu_tests: tests/host/video_gpu_tests.c src/modules/GPU/fgpu_raster.c src/modules/GPU/fgpu_shader.c src/modules/GPU/fgpu_ir.c src/modules/GPU/nv_sass.c Minimal-OS-SDK/include/fglsl.h Minimal-OS-SDK/include/mosmedia.h Minimal-OS-SDK/include/mosmedia_motion.h $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -idirafter Minimal-OS-SDK/include $(filter %.c,$^) -lm -o $@

build/tests/host/nv_disp_tests: tests/host/nv_disp_tests.c src/modules/GPU/nv_disp_fmt.c $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -o $@

build/tests/host/nv_hw_tests: tests/host/nv_hw_tests.c src/modules/GPU/nv_fw.c src/modules/GPU/nv_vbios.c src/modules/GPU/nv_rm_fmt.c $(header_files)
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -o $@

build/tests/host/media_tests: tests/host/media_tests.c Minimal-OS-SDK/include/mosmedia.h Minimal-OS-SDK/include/mosmedia_motion.h Minimal-OS-SDK/include/mosmedia_h264.h docs/examples/sample-h264.vid
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -idirafter Minimal-OS-SDK/include tests/host/media_tests.c -o $@

# Vector .img: coverage, strokes, gradients, damaged files, the SVG converter end to end.
# The second build runs the same checks under AddressSanitizer and UBSan.
build/tests/host/vimg_tests: tests/host/vimg_tests.c Minimal-OS-SDK/include/mosmedia.h Minimal-OS-SDK/include/mosmedia_motion.h Minimal-OS-SDK/include/mosmedia_h264.h
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -idirafter Minimal-OS-SDK/include tests/host/vimg_tests.c -o $@ -lm

build/tests/host/vimg_tests_asan: tests/host/vimg_tests.c Minimal-OS-SDK/include/mosmedia.h Minimal-OS-SDK/include/mosmedia_motion.h Minimal-OS-SDK/include/mosmedia_h264.h
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -O1 -g -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all -idirafter Minimal-OS-SDK/include tests/host/vimg_tests.c -o $@ -lm

# Vector rendering speed (not part of test-host): icon sizes and a big logo.
.PHONY: bench-vimg
bench-vimg: tests/host/vimg_bench.c Minimal-OS-SDK/include/mosmedia.h build/tools/mosmedia
	mkdir -p build/tests/host
	build/tools/mosmedia vimg docs/examples/sample-icon.svg build/tests/host/sample-icon.img 2>/dev/null
	build/tools/mosmedia vimg docs/examples/sample-logo.svg build/tests/host/sample-logo.img 2>/dev/null
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -idirafter Minimal-OS-SDK/include tests/host/vimg_bench.c -o build/tests/host/vimg_bench -lm
	./build/tests/host/vimg_bench

build/tests/host/media_parallel_tests: tests/host/media_parallel_tests.c \
		src/modules/Media/vid_decode.c Minimal-OS-SDK/include/mosmedia.h \
		Minimal-OS-SDK/include/mosmedia_motion.h Minimal-OS-SDK/include/media_abi.h \
		src/intf/x86_64/media_abi.h src/intf/x86_64/smp_par.h src/intf/x86_64/syscall.h
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -pthread -I src/intf -idirafter Minimal-OS-SDK/include \
		tests/host/media_parallel_tests.c src/modules/Media/vid_decode.c -o $@

# The H.264 decoder against ffmpeg's, on streams x264 encodes with many
# settings (needs ffmpeg with libx264; not part of test-host).
.PHONY: test-h264
test-h264:
	HOSTCC=$(HOSTCC) sh tools/media/h264_check.sh

build/tools/mosmedia: tools/media/mosmedia.c tools/media/mosmedia_svg.h Minimal-OS-SDK/include/mosmedia.h Minimal-OS-SDK/include/mosmedia_motion.h Minimal-OS-SDK/include/mosmedia_h264.h
	mkdir -p $(dir $@)
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -pthread -idirafter Minimal-OS-SDK/include tools/media/mosmedia.c -o $@ -lm

# The same converter for Windows (needs MinGW-w64; ffmpeg and ffprobe in PATH there).
MINGW_CC ?= x86_64-w64-mingw32-gcc
build/tools/mosmedia.exe: tools/media/mosmedia.c tools/media/mosmedia_svg.h Minimal-OS-SDK/include/mosmedia.h Minimal-OS-SDK/include/mosmedia_motion.h
	mkdir -p $(dir $@)
	$(MINGW_CC) -std=c11 -O2 -Wall -Wextra -static -idirafter Minimal-OS-SDK/include tools/media/mosmedia.c -o $@

build/tests/host/gfx_blit_tests: tests/host/gfx_blit_tests.c src/impl/handlers/gfx_blit.c
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $^ -o $@

# Scaled present (SSE2, non-temporal stores) on the host (not part of test-host).
.PHONY: bench-gfx-scale
bench-gfx-scale: build/tests/host/gfx_scale_bench
	./build/tests/host/gfx_scale_bench

build/tests/host/gfx_scale_bench: tests/host/gfx_scale_bench.c src/impl/handlers/gfx_blit.c src/intf/gfx_blit.h
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -O2 $(filter %.c,$^) -o $@

build/tests/host/os0_tests: tests/host/os0_tests.c src/impl/timeconv.c src/impl/filesystem/fspaths.c src/impl/loader/argblock.c
	mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $^ -o $@

.PHONY: ci-interact
ci-interact:
	bash tools/debug/ci_interact.sh

.PHONY: dlr-cli-test
dlr-cli-test:
	bash tools/debug/test_dlr_present.sh
