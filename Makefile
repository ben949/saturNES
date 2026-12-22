# saturNES Makefile (Sega Saturn / Yaul + Saroo).
# Usage:
#   source ~/.yaul.env
#   make -j$(nproc)
# Put .nes ROMs in roms/ (next to this Makefile).

ifeq ($(strip $(YAUL_INSTALL_ROOT)),)
  $(error Undefined YAUL_INSTALL_ROOT (install root directory))
endif

include $(YAUL_INSTALL_ROOT)/share/build.pre.mk

SH_PROGRAM:= saturNES
SH_SRCS:= \
	main.c \
	ui.c \
	save.c \
	video.c \
	src/nes.c \
	src/ppu.c \
	src/cpu6502.c \
	src/cpu6502_jit.c \
	src/apu.c \
	cpu6502_sh2.sx

SH_CFLAGS+= -O2 -fomit-frame-pointer -I. -Isrc -fno-strict-aliasing -DPPU_PAGE_4BPP -DJIT_FRAME_BUDGET=24 -DPPU_NO_SW_RENDER $(EXTRA_CFLAGS)

IP_VERSION:= V0.600
IP_RELEASE_DATE:= 20261206
IP_AREAS:= JTUBKAEL
IP_PERIPHERALS:= JAMKST
IP_TITLE:= SATURNES
IP_MASTER_STACK_ADDR:= 0x06004000
IP_SLAVE_STACK_ADDR:= 0x06001E00
IP_1ST_READ_ADDR:= 0x06004000
IP_1ST_READ_SIZE:= 0

# The disc: saturNES/saturNES.bin + .cue (MODE1/2352, what SAROO reads).
# The ISO 9660 image is piped straight from xorrisofs into tools/mkbincue.c,
# so no .iso is ever written. The disc is only rebuilt when the program, the
# game pack or the boot header changed.
IMAGE_DIR:= cd
DISC_DIR:= saturNES
DISC:= $(DISC_DIR)/saturNES
XORRISOFS:= $(if $(MAKE_ISO_XORRISOFS),$(MAKE_ISO_XORRISOFS),xorrisofs)
HOST_CC?= cc
MKBINCUE:= build/mkbincue
PAK_STAMP:= build/.roms.stamp
ISO_OPTS:= --norock -sysid "SEGA SEGASATURN" -volid "" -volset "" \
	-publisher "SEGA ENTERPRISES, LTD." -preparer "SEGA ENTERPRISES, LTD." \
	-appid "SEGA ENTERPRISES, LTD." -iso-level 1 -input-charset iso8859-1 \
	-no-bak -m ".*" -abstract "ABS.TXT" -biblio "BIB.TXT" -copyright "CPY.TXT" \
	-generic-boot $(SH_BUILD_PATH)/IP.BIN $(XORRISO_OPTIONS)

OUTPUT_FILES:= $(DISC).bin
CLEAN_OUTPUT_FILES:= $(DISC).bin $(DISC).cue $(IMAGE_DIR)/A.BIN $(MKBINCUE) \
	$(SH_BUILD_PATH)/IP.BIN $(SH_BUILD_PATH)/IP.BIN.map

include $(YAUL_INSTALL_ROOT)/share/ip.bin.mk
include $(YAUL_INSTALL_ROOT)/share/build.post.bin.mk

$(SH_BUILD_PATH)/IP.BIN: $(YAUL_INSTALL_ROOT)/share/yaul/ip/ip.sx $(SH_BUILD_PATH)/$(SH_PROGRAM).bin
	$(ECHO)$(YAUL_INSTALL_ROOT)/share/wrap-error $(YAUL_INSTALL_ROOT)/bin/make-ip \
	    "$(SH_BUILD_PATH)/$(SH_PROGRAM).bin" \
	    "$(IP_VERSION)" \
	    $(IP_RELEASE_DATE) \
	    "$(IP_AREAS)" \
	    "$(IP_PERIPHERALS)" \
	    '"$(IP_TITLE)"' \
	    $(IP_MASTER_STACK_ADDR) \
	    $(IP_SLAVE_STACK_ADDR) \
	    $(IP_1ST_READ_ADDR) \
	    $(IP_1ST_READ_SIZE)

$(MKBINCUE): tools/mkbincue.c
	@mkdir -p build
	$(ECHO)$(HOST_CC) -O2 -o $@ $<

$(IMAGE_DIR)/A.BIN: $(SH_BUILD_PATH)/$(SH_PROGRAM).bin
	@mkdir -p $(IMAGE_DIR)
	$(ECHO)cp $< $@

$(IMAGE_DIR)/ABS.TXT $(IMAGE_DIR)/BIB.TXT $(IMAGE_DIR)/CPY.TXT:
	@mkdir -p $(IMAGE_DIR)
	$(ECHO)printf -- "empty\n" > $@

# GAMES.PAK: every .nes in roms/. mkpack runs each time (it is quick), but
# the pack (and so the disc) is only replaced when its contents changed.
$(PAK_STAMP): FORCE
	@mkdir -p build $(IMAGE_DIR)
	@python3 tools/mkpack.py build/GAMES.PAK.new roms/*.nes
	@if ! cmp -s build/GAMES.PAK.new $(IMAGE_DIR)/GAMES.PAK 2>/dev/null; then \
		mv build/GAMES.PAK.new $(IMAGE_DIR)/GAMES.PAK; \
		touch $@; \
	else \
		rm -f build/GAMES.PAK.new; \
		[ -f $@ ] || touch $@; \
	fi

$(DISC).bin: $(IMAGE_DIR)/A.BIN $(SH_BUILD_PATH)/IP.BIN $(PAK_STAMP) $(MKBINCUE) \
		$(IMAGE_DIR)/ABS.TXT $(IMAGE_DIR)/BIB.TXT $(IMAGE_DIR)/CPY.TXT
	@printf -- "$(V_BEGIN_YELLOW)$@ (disc)$(V_END)\n"
	@mkdir -p $(DISC_DIR)
	@rm -f build/xorriso.failed $(DISC).bin $(DISC).cue
	$(ECHO){ $(XORRISOFS) $(ISO_OPTS) -o - $(IMAGE_DIR) 2>build/xorriso.log \
		|| touch build/xorriso.failed; } | $(MKBINCUE) $(DISC)
	@if [ -f build/xorriso.failed ]; then \
		cat build/xorriso.log; rm -f $(DISC).bin $(DISC).cue; exit 1; \
	fi

.PHONY: FORCE disc
disc: $(DISC).bin
