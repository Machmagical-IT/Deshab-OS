# Deshab-OS cross-platform build (F3: 疯不应绑 Windows)
#
# Linux/macOS (native or WSL):
#   make dev          # build kernels+apps+drivers, inject dev config, pack ISO/deshab-dev.img (panic=strict)
#   make release      # same, release config -> ISO/deshab-release.img (panic=strict)
#   make realtest     # real-machine test config, release options + panic=strict
#   make ne           # NE (No-panic Edition): release options + panic=fallback (FUCK 可改)
#   make both         # dev + release
#   make all          # dev + release + realtest + ne (SYSTEM restored to dev config)
#   make kernels apps drivers   # compile only
#
# Requirements: clang + ld.lld (LLVM), GNU make, python3 + Pillow (logo),
#   sudo/root + mkfs.vfat + mkfs.ext4 (pack step, via CODE/linux/pack_system_image.sh).
#
# Windows: keep using build.bat / build.ps1 (this Makefile's pack step needs POSIX paths).
#
# Overrides:
#   make CC=clang-15 LD=ld.lld-15 PYTHON=python3
#   make PACK="sudo bash"        # pack command prefix (default: sudo bash)

# GNU make predefines CC=cc (origin 'default'); '?=' won't override that, so a
# bare `make` would run GCC, which rejects clang's -target. Force the LLVM
# toolchain unless the user overrides CC/LD (env or command line).
ifeq ($(origin CC),default)
CC := clang
endif
ifeq ($(origin LD),default)
LD := ld.lld
endif
CC      ?= clang
LD      ?= ld.lld
PYTHON  ?= python3

# 桌面运行所需字体包（.dbf）与裸 RGBA 纹理输出目录（位于 FAT32 ESP 分区下）
FONT_TTF ?= $(SYSTEM)/ESP/system/font/simhei.ttf
MKFONT    = $(ROOT)/CODE/font/mkfont.py
FONT16    = $(SYSTEM)/ESP/system/font/simhei_16.dbf
FONT24    = $(SYSTEM)/ESP/system/font/simhei_24.dbf
TEX_DIR   = $(SYSTEM)/ESP/system/deshab64/desktop/textures
PACK    ?= sudo bash
EFI_LD  ?= lld-link

ROOT    := $(CURDIR)
SYSTEM  := $(ROOT)/SYSTEM
ISO     := $(ROOT)/ISO
BTMP    := $(ROOT)/.build_tmp

# Every variant writes the same SYSTEM tree. Serialize top-level goals (also
# for `make -j dev release`); recursive kernel/application builds can use -j.
.NOTPARALLEL:

# ---- sub-builds (each MAKEFILE outputs straight into SYSTEM/ESP/) ----
KERNELS := CODE/UTSM
APPS    := CODE/firstInit CODE/login CODE/mouse CODE/netman CODE/shell CODE/desktop CODE/cmd \
           $(addprefix CODE/tools/,editor fileman browser curl ping settings)

# ---- DKM drivers: src -> SYSTEM/ESP/driver/... ----
# -I 指向 UTSM 公共头：ath9k/wpa2_crypto 与 desktop/cmd 等模块引用 <utsm/...>。
UTSM_INC := $(ROOT)/CODE/UTSM/include
DRV_FLAGS := -target x86_64-unknown-none -std=c11 -ffreestanding -fno-builtin \
             -fno-stack-protector -fno-pic -fno-pie -mcmodel=kernel -mno-red-zone \
             -mno-sse -mno-sse2 -mno-mmx -msoft-float -m64 -Wall -Wextra \
             -I $(UTSM_INC) -O2

DRV_SRCS := CODE/DKM/console_fb/console_fb.c:SYSTEM/ESP/driver/console/console_fb.drv \
            CODE/DKM/timer/timer.c:SYSTEM/ESP/driver/platform/timer.drv \
            CODE/DKM/acpi/acpi.c:SYSTEM/ESP/driver/platform/acpi.drv \
            CODE/DKM/apic/apic.c:SYSTEM/ESP/driver/platform/apic.drv \
            CODE/DKM/pci/pci.c:SYSTEM/ESP/driver/bus/pci.drv \
            CODE/DKM/ahci/ahci.c:SYSTEM/ESP/driver/block/ahci.drv \
            CODE/DKM/nvme/nvme.c:SYSTEM/ESP/driver/block/nvme.drv \
            CODE/DKM/ehci/ehci.c:SYSTEM/ESP/driver/block/ehci.drv \
            CODE/DKM/xhci/xhci.c:SYSTEM/ESP/driver/block/xhci.drv \
            CODE/DKM/bootfs/bootfs.c:SYSTEM/ESP/driver/fs/bootfs.drv \
            CODE/DKM/vfs/vfs.c:SYSTEM/ESP/driver/fs/vfs.drv \
            CODE/DKM/fat32/fat32.c:SYSTEM/ESP/driver/fs/fat32.drv \
            CODE/DKM/ext4/ext4.c:SYSTEM/ESP/driver/fs/ext4.drv \
            CODE/DKM/devfs/devfs.c:SYSTEM/ESP/driver/fs/devfs.drv \
            CODE/DKM/e1000/e1000.c:SYSTEM/ESP/driver/net/e1000.drv \
            CODE/DKM/virtio_net/virtio_net.c:SYSTEM/ESP/driver/net/virtio_net.drv \
            CODE/DKM/mt7920/mt7920.c:SYSTEM/ESP/driver/net/mt7920.drv \
            CODE/DKM/wlan/wlan.c:SYSTEM/ESP/driver/net/wlan.drv \
            CODE/DKM/netman/netman.c:SYSTEM/ESP/driver/net/netman.drv \
            CODE/DKM/ps2kbd/ps2kbd.c:SYSTEM/ESP/driver/input/ps2kbd.drv \
            CODE/DKM/ps2mouse/ps2mouse.c:SYSTEM/ESP/driver/input/ps2mouse.drv \
            CODE/DKM/hda/hda.c:SYSTEM/ESP/driver/hda/hda.drv \
            CODE/DKM/shell/shell.c:SYSTEM/ESP/driver/session/shell.drv \
            CODE/cmd/main.c:SYSTEM/ESP/driver/session/cmd.drv \
            CODE/DKM/heap/heap.c:SYSTEM/ESP/driver/heap/heap.drv \
            CODE/DKM/gzip/gzip.c:SYSTEM/ESP/driver/misc/gzip.drv \
            CODE/DKM/fw/fw.c:SYSTEM/ESP/driver/net/fw.drv \
            CODE/DKM/cron/cron.c:SYSTEM/ESP/driver/misc/cron.drv

# Multi-source drivers (ath9k/firstinit/desktop/zts) get explicit rules below.
DRV_OUTS := $(foreach s,$(DRV_SRCS),$(ROOT)/$(word 2,$(subst :, ,$(s))))
DRV_OUTS += $(ROOT)/SYSTEM/ESP/driver/net/ath9k.drv \
            $(ROOT)/SYSTEM/ESP/driver/session/login.drv \
            $(ROOT)/SYSTEM/ESP/driver/session/session.drv \
            $(ROOT)/SYSTEM/ESP/driver/session/firstinit.drv \
            $(ROOT)/SYSTEM/ESP/driver/session/desktop.drv \
            $(ROOT)/SYSTEM/ESP/driver/misc/zts.drv

VARIANTS := dev release realtest ne
INJECT_TARGETS := $(addprefix inject-,$(VARIANTS))
IMAGE_TARGETS := $(addprefix iso-,$(VARIANTS))
.PHONY: all both $(VARIANTS) kernels apps drivers efi driver-hashes \
        $(INJECT_TARGETS) $(IMAGE_TARGETS) clean
.PHONY: assets fonts textures mcpack

# iso-* 共享 SYSTEM/ 注入点，-j 下必须串行打包
all: kernels apps drivers efi
	@$(MAKE) --no-print-directory iso-dev
	@$(MAKE) --no-print-directory iso-release
	@$(MAKE) --no-print-directory iso-realtest
	@$(MAKE) --no-print-directory iso-ne
	@$(MAKE) --no-print-directory inject-dev

both: kernels apps drivers efi
	@$(MAKE) --no-print-directory iso-dev
	@$(MAKE) --no-print-directory iso-release
	@$(MAKE) --no-print-directory inject-dev

kernels:
	@for d in $(KERNELS); do echo "[build] $$d"; $(MAKE) -C $$d -f MAKEFILE CC="$(CC)" LD="$(LD)" || exit 1; done

efi:
	@mkdir -p "$(BTMP)" "$(SYSTEM)/ESP/EFI/BOOT"
	$(CC) -target x86_64-pc-windows-msvc -ffreestanding -fno-stack-protector -fshort-wchar -mno-red-zone -O2 -c CODE/boot/main.c -o "$(BTMP)/boot_main.obj"
	$(EFI_LD) /subsystem:efi_application /entry:efi_main /nodefaultlib "/out:$(SYSTEM)/ESP/EFI/BOOT/BOOTX64.EFI" "$(BTMP)/boot_main.obj"

dsk-logo:
	@if [ -f ohMyLogo.png ]; then \
	  if [ ohMyLogo.png -nt CODE/UTSM/kernel/panic_logo_data.inc ] || [ ! -f CODE/UTSM/kernel/panic_logo_data.inc ]; then \
	    echo "[build] Generating panic_logo_data.inc from ohMyLogo.png..."; \
	    $(PYTHON) CODE/UTSM/kernel/gen_panic_logo.py ohMyLogo.png CODE/UTSM/kernel/panic_logo_data.inc || echo "[build] WARN: panic logo gen failed, using existing"; \
	  fi; \
	fi

apps:
	@for d in $(APPS); do \
	  if [ -f $$d/MAKEFILE ]; then echo "[build] $$d"; $(MAKE) -C $$d -f MAKEFILE CC="$(CC)" LD="$(LD)" || exit 1; \
	  else echo "[build] WARN: no MAKEFILE in $$d, skipped"; fi; done

drivers: $(DRV_OUTS)

# Each DRV_SRCS entry is SRC:DST; generate one explicit rule per pair so the
# source directory need not match the output directory (e.g. console_fb/ ->
# console/, ahci/ -> block/). The old single '%' pattern assumed they matched.
define DRV_RULE
$(ROOT)/$(2): $(ROOT)/$(1)
	@mkdir -p $$(dir $$@) $(BTMP)
	@echo "[build] DKM driver: $$< -> $$@"
	$(CC) $(DRV_FLAGS) -c $$< -o $(BTMP)/$$(subst /,_,$(1)).o
	$(LD) -r -o $$@ $(BTMP)/$$(subst /,_,$(1)).o
endef

$(foreach e,$(DRV_SRCS),$(eval $(call DRV_RULE,$(word 1,$(subst :, ,$(e))),$(word 2,$(subst :, ,$(e))))))
$(ROOT)/SYSTEM/ESP/driver/session/shell.drv: CODE/shell/guest_args.h CODE/shell/windows_command.inc CODE/DKM/windows_bridge.h
$(BTMP)/desktop_appreg.o: CODE/DKM/windows_bridge.h

# ---- Multi-source drivers: compile each TU, then ld -r into one .drv ----
ATH9K_SRCS := CODE/DKM/ath9k/ath9k.c CODE/DKM/ath9k/wpa2_crypto.c
ATH9K_OBJS := $(addprefix $(BTMP)/ath9k_,$(notdir $(patsubst %.c,%.o,$(ATH9K_SRCS))))
$(ATH9K_OBJS): $(BTMP)/ath9k_%.o: $(ROOT)/CODE/DKM/ath9k/%.c
	@mkdir -p $(BTMP)
	$(CC) $(DRV_FLAGS) -c $< -o $@
$(ROOT)/SYSTEM/ESP/driver/net/ath9k.drv: $(ATH9K_OBJS)
	@mkdir -p $(dir $@)
	$(LD) -r -o $@ $(ATH9K_OBJS)

FIRSTINIT_SRCS := CODE/DKM/firstinit/firstinit.c
FIRSTINIT_OBJS := $(addprefix $(BTMP)/firstinit_,$(notdir $(patsubst %.c,%.o,$(FIRSTINIT_SRCS))))
$(FIRSTINIT_OBJS): $(BTMP)/firstinit_%.o: $(ROOT)/CODE/DKM/firstinit/%.c
	@mkdir -p $(BTMP)
	$(CC) $(DRV_FLAGS) -c $< -o $@
$(BTMP)/security_%.o: $(ROOT)/CODE/DKM/security/%.c
	@mkdir -p $(BTMP)
	$(CC) $(DRV_FLAGS) -c $< -o $@
$(BTMP)/session_login.o: $(ROOT)/CODE/DKM/login/login.c
$(BTMP)/session_session.o: $(ROOT)/CODE/DKM/session/session.c
$(BTMP)/session_login.o $(BTMP)/session_session.o:
	@mkdir -p $(BTMP)
	$(CC) $(DRV_FLAGS) -c $< -o $@
$(ROOT)/SYSTEM/ESP/driver/session/login.drv: $(BTMP)/session_login.o $(BTMP)/security_sec_core.o
$(ROOT)/SYSTEM/ESP/driver/session/session.drv: $(BTMP)/session_session.o $(BTMP)/security_sec_core.o
$(ROOT)/SYSTEM/ESP/driver/session/firstinit.drv: $(FIRSTINIT_OBJS) $(BTMP)/security_sec_core.o
$(addprefix $(ROOT)/SYSTEM/ESP/driver/session/,firstinit.drv login.drv session.drv):
	@mkdir -p $(dir $@)
	$(LD) -r -o $@ $^

DESKTOP_SRCS := CODE/desktop/appreg.c CODE/desktop/aqua_draw.c CODE/desktop/apps_builtin.c \
                CODE/desktop/ascii_font.c CODE/desktop/blit.c CODE/desktop/compositor.c \
                CODE/desktop/dock.c CODE/desktop/f32io.c CODE/desktop/files.c \
                CODE/desktop/glass.c CODE/desktop/guest_banner.c CODE/desktop/input.c \
                CODE/desktop/launcher.c CODE/desktop/launchpad.c CODE/desktop/lxc.c \
                CODE/desktop/main.c CODE/desktop/menubar.c CODE/desktop/motion.c \
                CODE/desktop/pages.c CODE/desktop/shell.c \
                CODE/desktop/taskbar.c CODE/desktop/textures.c CODE/desktop/wallpaper.c \
                CODE/desktop/wallpaper_data.c CODE/desktop/wm.c CODE/desktop/zhfont.c \
                CODE/desktop/voxel3d.c CODE/desktop/mcpack.c
DESKTOP_OBJS := $(addprefix $(BTMP)/desktop_,$(notdir $(patsubst %.c,%.o,$(DESKTOP_SRCS))))
$(DESKTOP_OBJS): $(BTMP)/desktop_%.o: $(ROOT)/CODE/desktop/%.c
	@mkdir -p $(BTMP)
	$(CC) $(DRV_FLAGS) -c $< -o $@
$(DESKTOP_OBJS): $(ROOT)/CODE/desktop/desktop.h $(ROOT)/CODE/desktop/voxel3d.h $(ROOT)/CODE/desktop/mcpack.h
$(ROOT)/SYSTEM/ESP/driver/session/desktop.drv: $(DESKTOP_OBJS)
	@mkdir -p $(dir $@)
	$(LD) -r -o $@ $(DESKTOP_OBJS)

ZTS_SRCS := CODE/DKM/zts/zts_api.c CODE/DKM/zts/zts_elf.c CODE/DKM/zts/zts_module.c \
            CODE/DKM/zts/zts_hotupdate.c CODE/DKM/zts/zts_store.c CODE/DKM/zts/zts_selftest.c \
            CODE/DKM/zts/zts_main.c CODE/DKM/zts/zts_sign.c CODE/DKM/zts/security_bus.c
ZTS_OBJS := $(addprefix $(BTMP)/zts_,$(notdir $(patsubst %.c,%.o,$(ZTS_SRCS))))
$(ZTS_OBJS): $(BTMP)/zts_%.o: $(ROOT)/CODE/DKM/zts/%.c
	@mkdir -p $(BTMP)
	$(CC) $(DRV_FLAGS) -c $< -o $@
$(ROOT)/SYSTEM/ESP/driver/misc/zts.drv: $(ZTS_OBJS) $(BTMP)/security_sec_core.o $(BTMP)/security_audit_ring.o
	@mkdir -p $(dir $@)
	$(LD) -r -o $@ $^

utsm:
	$(MAKE) -C CODE/UTSM -f MAKEFILE CC="$(CC)" LD="$(LD)"

dsk: dsk-logo
	$(MAKE) -C CODE/dsk -f MAKEFILE CC="$(CC)" LD="$(LD)"

# ---- config injection (mirrors build.ps1 Build-ImageVariant) ----
$(INJECT_TARGETS): inject-%:
	@mkdir -p "$(dir $(SYSTEM)/ESP/system/user/use/firstInit.txt)" "$(SYSTEM)/ESP/system/deshab64"
	@cp build/configs/$*/FUCK "$(SYSTEM)/ESP/system/deshab64/FUCK"
	@cp build/configs/$*/firstInit.txt "$(SYSTEM)/ESP/system/user/use/firstInit.txt"
	@echo "[build] Injected config variant=$* (FUCK + firstInit.txt)"

driver-hashes:
	$(PYTHON) "$(ROOT)/tools/build/driver_hashes.py" "$(SYSTEM)/ESP"

# ---- runtime font (.dbf) and RGBA textures (root Makefile previously never generated them) ----
assets: fonts textures

fonts: $(FONT16) $(FONT24)

$(FONT16): $(MKFONT) $(FONT_TTF)
	@mkdir -p $(dir $@)
	@test -f "$(FONT_TTF)" || { echo "[build] missing $(FONT_TTF); override FONT_TTF=/path/to/cjk.ttf" >&2; exit 1; }
	$(PYTHON) $(MKFONT) "$(FONT_TTF)" 16 "$@"

$(FONT24): $(MKFONT) $(FONT_TTF)
	@mkdir -p $(dir $@)
	@test -f "$(FONT_TTF)" || { echo "[build] missing $(FONT_TTF); override FONT_TTF=/path/to/cjk.ttf" >&2; exit 1; }
	$(PYTHON) $(MKFONT) "$(FONT_TTF)" 24 "$@"

textures: $(TEX_DIR)/back.rgba $(TEX_DIR)/startMenuLogo.rgba

$(TEX_DIR)/back.rgba: CODE/desktop/gen_textures.py
	$(PYTHON) $< --tex-dir "$(TEX_DIR)"

$(TEX_DIR)/startMenuLogo.rgba: $(TEX_DIR)/back.rgba
	@test -f "$@" || $(PYTHON) CODE/desktop/gen_textures.py --tex-dir "$(TEX_DIR)"

# 显式重新生成官方原版 MCPACK.BIN（默认用 git 内已提交的原版包，离线打包不会触发下载）
mcpack:
	$(PYTHON) CODE/desktop/gen_mcpack.py "$(TEX_DIR)/MCPACK.BIN"

# ---- pack: GPT p1 FAT32 ESP + p2 ext4 (CODE/linux/pack_system_image.sh) ----
$(IMAGE_TARGETS): iso-%: inject-% driver-hashes assets
	@mkdir -p $(ISO)
	$(PACK) $(ROOT)/CODE/linux/pack_system_image.sh $(SYSTEM) $(ISO)/deshab-$*.img
	@echo "[build] $* image done: $(ISO)/deshab-$*.img"

$(VARIANTS): kernels apps drivers efi assets
	@$(MAKE) --no-print-directory iso-$@

clean:
	@for d in $(KERNELS) $(APPS); do $(MAKE) -C $$d -f MAKEFILE clean >/dev/null 2>&1 || true; done
	@rm -rf $(BTMP)/*.o
	@echo "[build] clean done"
