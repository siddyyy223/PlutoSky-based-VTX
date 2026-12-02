# On-board PHY programs.
#   make            -> board build (vtx_tx_arm), linked against the factory firmware's libiio 0.25
#   make host       -> PC build for offline tests (vtx_tx_x86 --file ..., vtx_rxfile_x86)
#   make test       -> offline loopback test: vtx_tx -> file -> impairments -> vtx_rxfile
BR       ?= $(HOME)/plutosky-fw/plutosdr-fw/buildroot/output
ARM_CC   ?= $(BR)/host/bin/arm-linux-gnueabihf-gcc
ARM_STRIP?= $(BR)/host/bin/arm-linux-gnueabihf-strip
STAGING  ?= $(BR)/staging
ARMFLAGS  = -O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -ffast-math -Wall
HOSTFLAGS = -O3 -march=native -ffast-math -Wall

all: vtx_tx_arm

vtx_tx_arm: vtx_tx.c phy.c phy.h vtx_test.h
	$(ARM_CC) $(ARMFLAGS) -I$(STAGING)/usr/include -o $@ vtx_tx.c phy.c -L$(STAGING)/usr/lib -liio -lpthread -lm
	$(ARM_STRIP) $@

host: vtx_tx_x86 vtx_rxfile_x86

vtx_tx_x86: vtx_tx.c phy.c phy.h vtx_test.h
	gcc $(HOSTFLAGS) -DNO_IIO -o $@ vtx_tx.c phy.c -lpthread -lm

vtx_rxfile_x86: vtx_rxfile.c phy.c phy.h vtx_test.h
	gcc $(HOSTFLAGS) -o $@ vtx_rxfile.c phy.c -lm

test: host
	./vtx_tx_x86 --file /tmp/vtx_test.iq --nsym 2000000 --test 0
	./vtx_rxfile_x86 /tmp/vtx_test.iq --test
	./vtx_rxfile_x86 /tmp/vtx_test.iq --test --cfo 2e-4 --delay 0.3 --snr 20 --gain 0.0625

clean:
	rm -f vtx_tx_arm vtx_tx_x86 vtx_rxfile_x86

.PHONY: all host test clean
