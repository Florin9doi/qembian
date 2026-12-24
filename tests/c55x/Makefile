# Host tests of the C55x core and the image scanner: make -C tests/c55x [check]
CC ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -O2
CORE = ../../src/c55x/c55x.c ../../src/c55x/c55x_ops.c ../../src/c55x/c55x_fused.c ../../src/c55x/c55x_hwe.c
HDR = $(wildcard ../../src/c55x/*.h ../../src/qemu-ngage/hw/arm/nokia770_dsp_*.h)
OUT ?= .
SEED ?= 1

all: $(OUT)/test_c55x $(OUT)/test_c55x_fast $(OUT)/test_bb5_dsp $(OUT)/c55x_scan

$(OUT)/test_c55x: test_c55x.c $(CORE) $(HDR)
	$(CC) $(CFLAGS) -I../../src/c55x -o $@ test_c55x.c $(CORE)

# includes c55x.c itself; C55X_NO_JIT: also the build for hosts without the recompiler
$(OUT)/test_c55x_fast: test_c55x_fast.c $(CORE) $(HDR)
	$(CC) $(CFLAGS) -std=gnu11 -I../../src/c55x -o $@ test_c55x_fast.c $(filter-out %/c55x.c,$(CORE))
	$(CC) $(CFLAGS) -std=gnu11 -DC55X_NO_JIT -I../../src/c55x -c -o /dev/null ../../src/c55x/c55x.c

$(OUT)/test_bb5_dsp: test_bb5_dsp.c $(HDR)
	$(CC) $(CFLAGS) -o $@ test_bb5_dsp.c

$(OUT)/c55x_scan: ../../tools/c55x/c55x_scan.c $(CORE) $(HDR)
	$(CC) $(CFLAGS) -o $@ ../../tools/c55x/c55x_scan.c $(CORE)

check: $(OUT)/test_c55x $(OUT)/test_c55x_fast $(OUT)/test_bb5_dsp
	$(OUT)/test_c55x
	$(OUT)/test_c55x_fast 20000 $(SEED)
	$(OUT)/test_bb5_dsp

# dis55 oracle (needs TI's C5500 CGT, never in the repo; skipped without it): every instruction length of the
# 770's DSP image, and every fused pair's halves, against TI's tools. The listing goes to $TMPDIR, not the tree.
C55X_CGT ?= $(HOME)/ti/c5500_4.4.1/c5500_4.4.1/bin
C55X_IMAGE ?= ../../build/n770x/x_rootfs/lib/dsp/avs_kernel.out
ORACLE_DIS ?= $(or $(TMPDIR),/tmp)/c55x-oracle-img.dis
oracle: $(OUT)/c55x_oracle $(OUT)/c55x_rowid
	@if [ ! -x "$(C55X_CGT)/dis55" ] || [ ! -f "$(C55X_IMAGE)" ]; then echo "oracle: skipped (no TI CGT or image)"; \
	else "$(C55X_CGT)/dis55" "$(C55X_IMAGE)" > "$(ORACLE_DIS)" && $(OUT)/c55x_oracle "$(ORACLE_DIS)" && \
	C55X_CGT="$(C55X_CGT)" python3 ../../tools/c55x/fused_check.py $(OUT)/c55x_rowid "$(ORACLE_DIS)"; fi

$(OUT)/c55x_oracle: ../../tools/c55x/c55x_oracle.c $(CORE) $(HDR)
	$(CC) $(CFLAGS) -I../../src/c55x -o $@ ../../tools/c55x/c55x_oracle.c $(CORE)

$(OUT)/c55x_run: ../../tools/c55x/c55x_run.c $(CORE) $(HDR)
	$(CC) $(CFLAGS) -I../../src/c55x -o $@ ../../tools/c55x/c55x_run.c $(CORE)

$(OUT)/c55x_rowid: ../../tools/c55x/c55x_rowid.c $(CORE) $(HDR)
	$(CC) $(CFLAGS) -I../../src/c55x -o $@ ../../tools/c55x/c55x_rowid.c $(CORE)

$(OUT)/c55x_vec: ../../tools/c55x/c55x_vec.c $(CORE) $(HDR)
	$(CC) $(CFLAGS) -I../../src/c55x -o $@ ../../tools/c55x/c55x_vec.c $(CORE)

# the worked examples of TI's SPRU374G on the core (needs the CGT and the manual's text, neither in the repo):
# make examples SPRU374_TXT=/path/spru374g.txt
examples: $(OUT)/c55x_vec
	@if [ ! -x "$(C55X_CGT)/masm55" ] || [ ! -f "$(SPRU374_TXT)" ]; then echo "examples: skipped (no TI CGT or manual)"; \
	else C55X_CGT="$(C55X_CGT)" python3 ../../tools/c55x/spru374_check.py "$(SPRU374_TXT)" $(OUT)/c55x_vec; fi

clean:
	rm -f $(OUT)/test_c55x $(OUT)/test_c55x_fast $(OUT)/test_bb5_dsp $(OUT)/c55x_scan
