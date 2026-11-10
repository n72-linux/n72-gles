# n72-gles: OpenGL ES 1.1 + EGL for the iPod touch 2G's MBX Lite.
#
#   make            cross-build (armel) in the n72-build container: build/libGLESv1_CM.a,
#                   build/libEGL.a and the demos in bin/
#   make host       host build with the software backend: build/host/*, demos in build/host/bin
#   make test       host unit tests (software backend + recorded TA streams)
#   make docker     run the cross build inside docker from the host
#
# Cross flags follow n72-ui/build.sh. The kernel's uapi headers (apple-mbx.h,
# drm/apple_mbx_drm.h) come from the kernel build's `make headers` output,
# ../linux-build-n72/usr/include (KHDR), with ../linux-s5l87xx/include/uapi
# as a fallback (-idirafter).

WORK      ?= $(abspath ..)
UAPI      ?= $(WORK)/linux-s5l87xx/include/uapi
KHDR      ?= $(WORK)/linux-build-n72/usr/include
CROSS     ?= arm-linux-gnueabi-
CC_ARM     = $(CROSS)gcc
AR_ARM     = $(CROSS)ar
STRIP_ARM  = $(CROSS)strip
HOSTCC    ?= cc

ARMFLAGS   = -O2 -mcpu=arm1176jzf-s -mfpu=vfp -mfloat-abi=softfp -ffunction-sections -fdata-sections \
             -Wall -Wextra -Wno-unused-parameter -std=gnu11 -Iinclude -Isrc -idirafter $(KHDR) -idirafter $(UAPI)
HOSTFLAGS  = -O2 -g -Wall -Wextra -Wno-unused-parameter -std=gnu11 -Iinclude -Isrc -Ihost \
             -idirafter $(UAPI) -DN72_HOST

GL_SRCS    = src/gl_state.c src/gl_matrix.c src/gl_light.c src/gl_array.c src/gl_draw.c src/gl_texture.c
BE_MBX     = src/be_mbx.c src/mbxmem.c
BE_SW      = src/be_sw.c
EGL_SRCS   = src/egl.c
ARM_SRCS   = $(GL_SRCS) $(BE_MBX) $(BE_SW) $(EGL_SRCS) src/egl_plat_mbx.c src/present_flip.c src/present_kms.c src/present_mem.c
HOST_SRCS  = $(GL_SRCS) $(BE_SW) src/be_mbx.c host/mbxmem_host.c $(EGL_SRCS) src/egl_plat_host.c src/present_mem.c

DEMOS      = es1tri es1cube es1gears es1pixmap es1blendz
ARM_OBJS   = $(patsubst src/%.c,build/arm/%.o,$(ARM_SRCS))
HOST_OBJS  = $(patsubst %.c,build/host/%.o,$(HOST_SRCS))

all: build/libGLESv1_CM.a $(addprefix bin/,$(DEMOS))

build/arm/%.o: src/%.c | build/arm
	$(CC_ARM) $(ARMFLAGS) -MMD -MP -c $< -o $@

build/arm:
	mkdir -p $@

build/libGLESv1_CM.a: $(ARM_OBJS)
	rm -f $@
	$(AR_ARM) rcs $@ $^

build/libEGL.a: build/libGLESv1_CM.a
	cp $< $@

bin/%: demos/%.c build/libGLESv1_CM.a
	mkdir -p bin
	$(CC_ARM) $(ARMFLAGS) -static -Wl,--gc-sections -o $@ $< build/libGLESv1_CM.a -lm -lpthread
	$(STRIP_ARM) $@

# ------------------------------------------------------------- host build

host: build/host/libGLESv1_CM_host.a $(addprefix build/host/bin/,$(DEMOS)) build/host/bin/n72gles_test

build/host/%.o: %.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOSTFLAGS) -MMD -MP -c $< -o $@

build/host/libGLESv1_CM_host.a: $(HOST_OBJS)
	rm -f $@
	ar rcs $@ $^

build/host/bin/%: demos/%.c build/host/libGLESv1_CM_host.a
	@mkdir -p build/host/bin
	$(HOSTCC) $(HOSTFLAGS) -o $@ $< build/host/libGLESv1_CM_host.a -lm

build/host/bin/n72gles_test: tests/test_main.c build/host/libGLESv1_CM_host.a
	@mkdir -p build/host/bin
	$(HOSTCC) $(HOSTFLAGS) -o $@ $< build/host/libGLESv1_CM_host.a -lm

test: build/host/bin/n72gles_test
	./build/host/bin/n72gles_test

docker:
	docker run --rm -v $(WORK):/work -w /work/n72-gles n72-build make

clean:
	rm -rf build bin

.PHONY: all host test docker clean

# header dependencies (a changed struct must rebuild every user)
-include $(wildcard build/arm/*.d) $(shell find build/host -name '*.d' 2>/dev/null)
