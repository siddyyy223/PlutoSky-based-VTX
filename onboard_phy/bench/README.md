# On-board PHY benchmark

Can the PlutoSky's ARM (Zynq-7020, 2x Cortex-A9 @ 667 MHz) run a QPSK modem in
software, so the PC can be removed from the radio path?

`phy_bench.c` (plain) and `phy_bench_opt.c` (optimised) time the same PHY and check
it decodes: TX = Gray QPSK -> RRC (33 taps, alpha 0.35, 2 samples/symbol) -> int16
I/Q; RX = matched filter -> Gardner timing -> 2nd-order Costas -> decisions. The test
channel adds a carrier offset (2e-4 cycles/sample), a 0.3-sample timing offset and
25 dB SNR; the check requires (near) zero bit errors after lock.

Build for the board with the toolchain of the board's own firmware (plutosdr-fw v0.38
buildroot, Linaro GCC 7.3):

```
T=~/plutosky-fw/plutosdr-fw/buildroot/output/host/bin/arm-linux-gnueabihf
$T-gcc -O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -ffast-math -o phy_bench_opt_arm phy_bench_opt.c -lm
```

Copy to the board (`/tmp`, RAM) and run: `/tmp/phy_bench_opt_arm 1000000`.

## Results (2026-12-02, PlutoSky R2, factory firmware v0.38, `maxcpus=2`)

| one core, 0 bit errors in ~2M bits | plain | optimised |
|---|---|---|
| TX | 0.76 Msym/s | **3.15 Msym/s** (6.3 MS/s) |
| RX | 0.49 Msym/s | **1.12 Msym/s** (2.2 MS/s) |

Two copies at once each ran at full speed (both cores). The factory firmware boots
with **one** core (`maxcpus=1`); enable the second with `fw_setenv maxcpus 2` and a
reboot (undo: `fw_setenv maxcpus 1`).

What the optimised version changes: polyphase TX (skips the zero taps at 2 sps),
double-length circular buffers instead of `memmove`, contiguous filter windows that
GCC vectorises with NEON, and a phasor NCO in the Costas loop instead of `sin/cos`.

For reference, this PC (one core): plain TX 15.4 / RX 11.3, optimised TX 35.5 /
RX 25.6 Msym/s.

**Reading:** the TX side is not a bottleneck (6 Mbps QPSK on one core). A software
receiver on the board runs about 1 Msym/s on one core (2 Mbps QPSK), leaving the other
core for libiio (`local:`) and UDP. Moving the RX matched filter into the FPGA is the
targeted upgrade beyond that.
