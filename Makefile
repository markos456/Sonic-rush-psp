TARGET = DSRun
OBJS = main_psp.o dssys.o ds7.o dsmem.o dsio.o ds2d.o ds3d.o arm.o jit.o dsspu.o dsconfig.o dsui.o dslayout.o dsdiag.o dsext.o
CFLAGS = -O3 -G8 -Wall -ffast-math -DDS_NO_DEBUG_HOOKS -MMD -MP
# v6.48: build variants for A/B speed tests on the PSP: make HOT=-O2  /  make HOT=-Os  (applies to the interpreter objects only)
HOT =
arm.o dssys.o ds7.o: CFLAGS += $(HOT)
LIBS = -lpspgu -lpsppower -lpspaudio -lpsprtc -lm
EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = DS Runner v6.48

# Keep host-only checks usable on machines without PSPSDK installed.
ifneq ($(filter hosttest gputest extpaltest affinetest idletest texcachetest uitest layouttest diagtest inputtest exttest v648tests clean-host,$(MAKECMDGOALS)),)
else
PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
endif

# host-side test build (no PSP SDK required) — used by `make hosttest`
HOST_CC ?= gcc
HOST_CFLAGS = -O2 -DDS3D_DIAGNOSTICS -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-misleading-indentation

hosttest: sys_test.c dssys.c ds7.c dsmem.c dsio.c ds2d.c ds3d.c arm.c jit.c dsspu.c
	$(HOST_CC) $(HOST_CFLAGS) -o sys_test_host \
	sys_test.c dssys.c ds7.c dsmem.c dsio.c ds2d.c ds3d.c arm.c jit.c dsspu.c -lm
	@echo "Built sys_test_host. Run: ./sys_test_host rom.nds 600 out.ppm"

gputest: gpu3d_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c
	$(HOST_CC) $(HOST_CFLAGS) -o gpu3d_test \
	  gpu3d_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c -lm
	./gpu3d_test

texcachetest: texcache_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c
	$(HOST_CC) $(HOST_CFLAGS) -o texcache_test \
	  texcache_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c -lm
	./texcache_test a /tmp/texcache_on.bin
	$(HOST_CC) $(HOST_CFLAGS) -DDS3D_DISABLE_TEXTURE_CACHE -o texcache_test_nc \
	  texcache_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c -lm
	./texcache_test_nc a /tmp/texcache_off.bin
	cmp /tmp/texcache_on.bin /tmp/texcache_off.bin

extpaltest: ds2d_extpal_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c
	$(HOST_CC) $(HOST_CFLAGS) -o ds2d_extpal_test \
	  ds2d_extpal_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c -lm
	./ds2d_extpal_test

# v6.46: OBJ rotation/scale parameters (the "dots instead of moving
# textures" regression — wrong OAM group offset)
affinetest: ds2d_affine_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c
	$(HOST_CC) $(HOST_CFLAGS) -o ds2d_affine_test \
	  ds2d_affine_test.c dsmem.c dsio.c ds2d.c ds3d.c jit.c arm.c -lm
	./ds2d_affine_test

idletest: idle_test.c dssys.c ds7.c dsmem.c dsio.c ds2d.c ds3d.c arm.c jit.c dsspu.c
	$(HOST_CC) $(HOST_CFLAGS) -o idle_test \
	  idle_test.c dssys.c ds7.c dsmem.c dsio.c ds2d.c ds3d.c arm.c jit.c dsspu.c -lm
	./idle_test

# v6.48: Control Center modules (config.ini, Quick Menu, layout maths, freeze diagnostics)
uitest: ui_test.c dsui.c dsconfig.c
	$(HOST_CC) -O2 -Wall -Wno-parentheses -o ui_test ui_test.c dsui.c dsconfig.c
	./ui_test
layouttest: layout_test.c dslayout.c dsconfig.c
	$(HOST_CC) -O2 -Wall -Wno-misleading-indentation -o layout_test layout_test.c dslayout.c dsconfig.c -lm
	./layout_test
diagtest: diag_test.c dsdiag.c
	$(HOST_CC) -O2 -Wall -o diag_test diag_test.c dsdiag.c
	./diag_test
inputtest: input_test.c dsconfig.c
	$(HOST_CC) -O2 -Wall -o input_test input_test.c dsconfig.c
	./input_test
exttest: dsext_test.c dsext.c
	$(HOST_CC) -O2 -Wall -o dsext_test dsext_test.c dsext.c
	./dsext_test
v648tests: uitest layouttest diagtest inputtest exttest

clean-host:
	rm -f ui_test layout_test diag_test input_test dsext_test sys_test_host gpu3d_test ds2d_extpal_test ds2d_affine_test idle_test texcache_test texcache_test_nc

# v6.39: header dependency files — a changed .h now forces a rebuild of
# every object that includes it (prevents stale-struct mismatches)
-include $(wildcard *.d)

.PHONY: hosttest gputest extpaltest affinetest idletest texcachetest uitest layouttest diagtest inputtest exttest v648tests clean-host
