# Build the QNX 8.0 target programs with qcc.
# Source the SDP environment first:  source ~/qnx800/qnxsdp-env.sh
#
#   make                 # x86_64 (QEMU target)
#   make ARCH=aarch64le  # Raspberry Pi 4/5
#
ARCH   ?= x86_64
QCC    ?= qcc
VARIANT = gcc_nto$(ARCH)
OUT    ?= build/$(ARCH)

CFLAGS  = -V$(VARIANT) -std=gnu11 -O2 -Wall -Wextra -I../common
LDLIBS  = -lsocket -lm

COMMON  = ../common/vsgw_proto.c ../common/catalogue_gen.c
HDRS    = ../common/vsgw_proto.h ../common/vsgw_qnx.h

all: $(OUT)/vsgw-gateway $(OUT)/vsgw-sub $(OUT)/vsgw-load $(OUT)/run_demo.sh

$(OUT):
	mkdir -p $(OUT)

../common/catalogue_gen.c: ../spec/vehicle.json ../tools/gen_catalogue.py
	python3 ../tools/gen_catalogue.py

$(OUT)/vsgw-gateway: gateway/gateway.c $(COMMON) $(HDRS) | $(OUT)
	$(QCC) $(CFLAGS) -o $@ gateway/gateway.c $(COMMON) $(LDLIBS)

$(OUT)/vsgw-sub: sub/subscriber.c $(COMMON) $(HDRS) | $(OUT)
	$(QCC) $(CFLAGS) -o $@ sub/subscriber.c $(COMMON) $(LDLIBS)

$(OUT)/vsgw-load: load/load.c | $(OUT)
	$(QCC) $(CFLAGS) -o $@ load/load.c

$(OUT)/run_demo.sh: run_demo.sh | $(OUT)
	cp run_demo.sh $@

clean:
	rm -rf build

.PHONY: all clean
