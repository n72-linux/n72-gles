# n72-gles: OpenGL ES 1.1 + EGL for the iPod touch 2G's MBX Lite.
#
#   make            cross-build (Alpine armhf: ARMv6, VFP, hard float, musl) on the Mac with the
#                   cross gcc (. ../n72-alpine/toolchain/env.sh): build/libGLESv1_CM.a,
#                   build/libEGL.a, the shared build/libn72gles.so.1 (installed as
#                   libEGL.so.1 and libGLESv1_CM.so.1) and the demos in bin/
#   make N72_CC=clang
#                   the same with Homebrew clang + lld ($(CROSS)clang); the profile in
#                   pgo/n72gles.profdata is clang's, so this is the profiled build for now
#   make install DESTDIR=dir PREFIX=/usr
#                   headers, libraries (+ .so links: libEGL, libGLESv1_CM, libgbm)
#                   and egl.pc / glesv1_cm.pc / gbm.pc
#   make host       host build with the software backend: build/host/*, demos in build/host/bin
#   make test       host unit tests (software backend + recorded TA streams)
#
# Cross flags follow n72-ui/build.sh. The kernel's uapi header (drm/apple_mbx_drm.h)
# comes from the kernel build's `make headers` output (KHDR), with
# ../linux/include/uapi as a fallback (-idirafter).

WORK      ?= $(abspath ..)
UAPI      ?= $(WORK)/linux/include/uapi
# the Mac's kernel build (n72-alpine/toolchain/kernel.sh headers) when it is there
KHDR      ?= $(firstword $(wildcard $(WORK)/build/linux/usr/include $(WORK)/build/linux-alpine/usr/include))
CROSS     ?= armv6-alpine-linux-musleabihf-
N72_CC    ?= gcc
# Output directories: build/ and bin/ for gcc, build-clang/ and bin-clang/
# for N72_CC=clang, so that one compiler's objects never end up in the
# other's library (n72-ui/build.sh takes the directory of its own compiler).
ifeq ($(N72_CC),clang)
B         ?= build-clang
BIN       ?= bin-clang
else
B         ?= build
BIN       ?= bin
endif
# the cross compilers by their full paths when the environment
# (n72-alpine/toolchain/env.sh) was not sourced (macOS's make 3.81 does not
# look commands up in a PATH set here)
ifeq ($(shell command -v $(CROSS)gcc 2>/dev/null),)
TCDIR     := $(lastword $(sort $(wildcard $(WORK)/toolchain/gcc-*/bin)))
TCBIN     := $(if $(TCDIR),$(TCDIR)/,)
CLANGBIN  := $(WORK)/n72-alpine/toolchain/bin/
endif
CC_ARM     = $(if $(filter clang,$(N72_CC)),$(CLANGBIN),$(TCBIN))$(CROSS)$(N72_CC)
# what $(CC_ARM) really is (a "...-gcc" given through CROSS may be a clang wrapper)
CC_KIND   := $(if $(findstring clang,$(shell $(CC_ARM) --version 2>/dev/null)),clang,gcc)
AR_ARM     = $(TCBIN)$(CROSS)ar
STRIP_ARM  = $(TCBIN)$(CROSS)strip
HOSTCC    ?= cc

# OPT: the optimisation level of the target build. LTO=1: the shared library's C files are
# optimised together at link time (results of both on the device: pgo/README).
# GCC 16 inherits Alpine's -fstack-protector-strong; -O2 -fno-stack-protector without LTO
# measured -17.0%/-14.6% on ARM1176 sprites (-O3 and LTO thrash the 16 KiB I-cache).
OPT       ?= -O2
DBGFLAGS   = $(if $(N72_GLES_DEBUG),-DN72_GLES_DEBUG)
ARMFLAGS   = $(OPT) -fno-stack-protector -mcpu=arm1176jzf-s -mfpu=vfpv2 -mfloat-abi=hard -ffunction-sections -fdata-sections \
             -Wall -Wextra -Wno-unused-parameter -std=gnu11 -Iinclude -Isrc $(if $(KHDR),-idirafter $(KHDR)) $(if $(UAPI),-idirafter $(UAPI)) $(DBGFLAGS)
# -ffp-contract=off: the ARM1176's VFPv2 has no fused multiply-add, so the host rounds as the iPod does
HOSTFLAGS  = -O2 -g -ffp-contract=off -Wall -Wextra -Wno-unused-parameter -std=gnu11 -Iinclude -Isrc -Ihost \
             $(if $(KHDR),-idirafter $(KHDR)) $(if $(UAPI),-idirafter $(UAPI)) -D__user= -DN72_HOST $(DBGFLAGS)

# Profile-guided build of the shared library (see pgo/README). The ARM1176
# has 16 KiB of instruction cache and a line fill costs it a few hundred
# cycles while the GPU is busy on the same bus; a profile lets the compiler
# move what a frame never runs out of the hot functions (hot/cold splitting)
# and lets the linker put the hot ones together.
#   make PGO_GEN=1 [PGO_RT=/path/libclang_rt.profile-armhf.a]   instrumented build
#   make                                                       uses $(PGO_USE) if it is there
# clang: PGO_USE is a .profdata file. gcc: PGO_USE is a directory of .gcda
# files written by an instrumented library under $(PGO_DIR).
ifeq ($(CC_KIND),clang)
PGO_USE   ?= pgo/n72gles.profdata
ifdef PGO_GEN
PICFLAGS   = -fprofile-generate -DN72_PGO_GEN
PGO_LINK   = -Wl,-u,__llvm_profile_runtime $(PGO_RT)
else ifneq ($(wildcard $(PGO_USE)),)
PICFLAGS   = -fprofile-use=$(PGO_USE) -mllvm -hot-cold-split=true \
             -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin
PGO_LINK   = -Wl,-z,keep-text-section-prefix
PGO_SPLIT  = -Wl,-mllvm,-hot-cold-split=true	# with LTO the split happens at link time
endif
else
PGO_USE   ?= pgo/gcc
PGO_DIR   ?= /tmp/n72gles-pgo
# gcc names a .gcda after the object's path: relative to $(B) here, so that
# the instrumented build (in another $(B)) and the profiled one agree on
# pic#NAME.gcda. A missing file and a function changed since the profile are
# warnings in the build's output: read them.
PGO_NAMES  = -fprofile-prefix-path=$(abspath $(B))
ifdef PGO_GEN
PICFLAGS   = -fprofile-generate=$(PGO_DIR) $(PGO_NAMES) -fprofile-update=prefer-atomic -DN72_PGO_GEN
PGO_LINK   = -fprofile-generate=$(PGO_DIR)
else ifneq ($(wildcard $(PGO_USE)/*.gcda),)
PICFLAGS   = -fprofile-use=$(abspath $(PGO_USE)) $(PGO_NAMES) -fprofile-correction -Wno-error=coverage-mismatch
endif
endif
ifdef LTO
LTOFLAGS   = -flto
LTO_LINK   = -flto $(OPT) $(PGO_SPLIT)
endif

GL_SRCS    = src/gl_state.c src/gl_matrix.c src/gl_light.c src/gl_array.c src/gl_draw.c src/gl_vgp.c src/gl_texture.c src/gl_fbo.c
BE_MBX     = src/be_mbx.c src/be_mbx_tnl.c src/mbxmem.c
BE_SW      = src/be_sw.c
EGL_SRCS   = src/egl.c
ARM_SRCS   = $(GL_SRCS) $(BE_MBX) $(EGL_SRCS) src/egl_plat_mbx.c src/present_flip.c src/present_kms.c src/gbm.c
HOST_SRCS  = $(GL_SRCS) $(BE_SW) src/be_mbx.c src/be_mbx_tnl.c host/mbxmem_host.c $(EGL_SRCS) src/egl_plat_host.c src/present_mem.c src/gbm.c

DEMOS      = es1tri es1big es1cube es1gears es1pixmap es1blendz es1gbm
ARM_ASM    = src/tex_blocks_arm.S
ARM_OBJS   = $(patsubst src/%.c,$(B)/arm/%.o,$(ARM_SRCS)) $(patsubst src/%.S,$(B)/arm/%.o,$(ARM_ASM))
PIC_OBJS   = $(patsubst src/%.c,$(B)/pic/%.o,$(ARM_SRCS)) $(patsubst src/%.S,$(B)/pic/%.o,$(ARM_ASM))
SOVER      = 1
PREFIX    ?= /usr
HOST_OBJS  = $(patsubst %.c,$(B)/host/%.o,$(HOST_SRCS))

all: $(B)/libGLESv1_CM.a $(B)/libEGL.a $(B)/libn72mbxmem.a $(B)/libn72gles.so.$(SOVER) $(addprefix $(BIN)/,$(DEMOS)) $(BIN)/es1gbm.so

$(B)/arm/%.o: src/%.c | $(B)/arm
	$(CC_ARM) $(ARMFLAGS) -MMD -MP -c $< -o $@

$(B)/arm/%.o: src/%.S | $(B)/arm
	$(CC_ARM) $(ARMFLAGS) -c $< -o $@

$(B)/arm:
	mkdir -p $@

$(B)/libGLESv1_CM.a: $(ARM_OBJS)
	rm -f $@
	$(AR_ARM) rcs $@ $^

$(B)/libEGL.a: $(B)/libGLESv1_CM.a
	cp $< $@

$(B)/libn72mbxmem.a: $(B)/arm/mbxmem.o
	rm -f $@
	$(AR_ARM) rcs $@ $^

# shared: one library, two standard names (EGL and GL share the context state)
$(B)/pic/%.o: src/%.c | $(B)/pic
	$(CC_ARM) $(ARMFLAGS) $(PICFLAGS) $(LTOFLAGS) -fPIC -MMD -MP -c $< -o $@

$(B)/pic/%.o: src/%.S | $(B)/pic
	$(CC_ARM) $(ARMFLAGS) -fPIC -c $< -o $@

$(B)/pic:
	mkdir -p $@

$(B)/libn72gles.so.$(SOVER): $(PIC_OBJS) src/exports.map
	$(CC_ARM) -shared -Wl,-soname,libn72gles.so.$(SOVER) -Wl,--version-script=src/exports.map \
		-Wl,-Bsymbolic-functions -Wl,--gc-sections $(PGO_LINK) $(LTO_LINK) -o $@ $(PIC_OBJS) -lm -lpthread
	cp $@ $@.syms	# unstripped, for symbolizing device profiles
	$(STRIP_ARM) --strip-unneeded $@

install: $(B)/libGLESv1_CM.a $(B)/libEGL.a $(B)/libn72mbxmem.a $(B)/libn72gles.so.$(SOVER)
	install -d $(DESTDIR)$(PREFIX)/lib/pkgconfig $(DESTDIR)$(PREFIX)/include
	cp -R include/EGL include/GLES include/KHR include/n72egl.h include/n72mbxmem.h include/gbm.h $(DESTDIR)$(PREFIX)/include/
	install -m 0755 $(B)/libn72gles.so.$(SOVER) $(DESTDIR)$(PREFIX)/lib/
	for n in libEGL libGLESv1_CM libgbm; do \
		ln -sf libn72gles.so.$(SOVER) $(DESTDIR)$(PREFIX)/lib/$$n.so.$(SOVER); \
		ln -sf $$n.so.$(SOVER) $(DESTDIR)$(PREFIX)/lib/$$n.so; \
	done
	install -m 0644 $(B)/libGLESv1_CM.a $(B)/libEGL.a $(B)/libn72mbxmem.a $(DESTDIR)$(PREFIX)/lib/
	for p in egl glesv1_cm gbm; do \
		sed 's|@PREFIX@|$(PREFIX)|' pkgconfig/$$p.pc.in > $(DESTDIR)$(PREFIX)/lib/pkgconfig/$$p.pc; \
	done

$(BIN)/%: demos/%.c $(B)/libGLESv1_CM.a
	mkdir -p $(BIN)
	$(CC_ARM) $(ARMFLAGS) -static -Wl,--gc-sections -o $@ $< $(B)/libGLESv1_CM.a -lm -lpthread
	$(STRIP_ARM) $@

# the same demo linked against the shared library (checks the installed ABI)
$(BIN)/es1gbm.so: demos/es1gbm.c $(B)/libn72gles.so.$(SOVER)
	mkdir -p $(BIN)
	$(CC_ARM) $(ARMFLAGS) -o $@ $< $(B)/libn72gles.so.$(SOVER) -lm
	$(STRIP_ARM) $@

# ------------------------------------------------------------- host build

host: $(B)/host/libGLESv1_CM_host.a $(addprefix $(B)/host/bin/,$(DEMOS)) $(B)/host/bin/n72gles_test

$(B)/host/%.o: %.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTFLAGS) -MMD -MP -c $< -o $@

$(B)/host/libGLESv1_CM_host.a: $(HOST_OBJS)
	rm -f $@
	ar rcs $@ $^

$(B)/host/bin/es1gbm:
	@true			# device only (GBM/KMS)

$(B)/host/bin/%: demos/%.c $(B)/host/libGLESv1_CM_host.a
	@mkdir -p $(B)/host/bin
	$(HOSTCC) $(HOSTFLAGS) -o $@ $< $(B)/host/libGLESv1_CM_host.a -lm -lpthread

$(B)/host/bin/n72gles_test: tests/test_main.c $(B)/host/libGLESv1_CM_host.a
	@mkdir -p $(B)/host/bin
	$(HOSTCC) $(HOSTFLAGS) -o $@ $< $(B)/host/libGLESv1_CM_host.a -lm -lpthread

test: $(B)/host/bin/n72gles_test
	./$(B)/host/bin/n72gles_test

clean:
	rm -rf $(B) $(BIN)

.PHONY: all host test clean install

# header dependencies (a changed struct must rebuild every user)
-include $(wildcard $(B)/arm/*.d $(B)/pic/*.d) $(shell find $(B)/host -name '*.d' 2>/dev/null)
