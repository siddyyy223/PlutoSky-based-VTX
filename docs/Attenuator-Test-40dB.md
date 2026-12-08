# 40 dB / 2 W Attenuator — Bench Test

Verification of the 40 dB, 2 W coaxial attenuator used for cabled TX→RX tests of
the PlutoSky boards (it keeps the Pluto RX input safe when TX is cabled directly
to RX).

**Date:** 2026-12-08
**Instrument:** Keysight FieldFox handheld 14 GHz analyzer (SA mode)
**DUT:** 40 dB fixed attenuator, 2 W rating

## Results

| Frequency | Source | Without pad | With pad | Attenuation |
|-----------|--------|-------------|----------|-------------|
| 10 MHz    | FieldFox Ref Out (10 MHz reference) | +4.5 dBm | −35 dBm  | **39.5 dB** |
| 2.401 GHz | PlutoSky TX, DDS tone               | −0.41 dBm | ≈ −41 dBm (reading recorded only as "−41.x") | **≈ 40.6–41.6 dB** |

**Verdict:** the attenuator is working and close to nominal. Attenuation rises by
about 1 dB from 10 MHz to 2.4 GHz, which is normal for an SMA pad.

**Use 41 dB for the pad in 2.4 GHz link budgets / cabled-test level calculations.**

Not yet measured: return loss (S11/S22), full-band S21 sweep, and the 2 W power
rating (see *Follow-up*).

## Method

Substitution measurement: same cable and adapter for both readings, only the pad
is inserted/removed. Attenuation = P(without) − P(with).

Only one N-to-SMA adapter was available, so the FieldFox Port 1 → Port 2 VNA
measurement was not possible; the adapter stayed on the SA RF In.

### 10 MHz

```
FieldFox Ref Out ──cable── [40 dB pad] ── adapter ── FieldFox SA RF In
```

SA: centre 10 MHz, span 1 MHz, marker → peak.

### 2.4 GHz

Ref Out is 10 MHz only, so a PlutoSky board was used as a CW source:

```
PlutoSky TX ──SMA cable── [40 dB pad] ── N–SMA adapter ── FieldFox SA RF In
```

Pluto set-up (DDS tone, 1 MHz offset → tone at 2.401 GHz):

```bash
U=ip:192.168.2.1
iio_attr -u $U -c ad9361-phy altvoltage1 frequency 2400000000
iio_attr -u $U -c ad9361-phy altvoltage1 powerdown 0
iio_attr -u $U -c -o ad9361-phy voltage0 hardwaregain -10
iio_attr -u $U -c cf-ad9361-dds-core-lpc altvoltage0 frequency 1000000
iio_attr -u $U -c cf-ad9361-dds-core-lpc altvoltage0 scale 0.5
```

SA: centre 2.401 GHz, span 5 MHz, RBW 10 kHz, marker → peak on the 2.401 GHz
tone (ignore LO leakage at 2.400 GHz and the image at 2.399 GHz).

Afterwards TX was muted again:

```bash
iio_attr -u $U -c ad9361-phy altvoltage1 powerdown 1
iio_attr -u $U -c -o ad9361-phy voltage0 hardwaregain -89.75
iio_attr -u $U -c cf-ad9361-dds-core-lpc altvoltage0 scale 0
```

## Notes

- The PlutoSky TX output (a few dBm) and the 10 MHz Ref Out are both far below
  the FieldFox input damage level (~+20 dBm), so the reference reading without
  the pad is safe.
- Ref Out cannot be used above 10 MHz — its harmonics are too weak to measure
  at 2.4 GHz.

## Follow-up

1. **Full-band S21 + return loss:** get a second N(m)–SMA(f) adapter, then NA
   mode, Port 1 → Port 2, thru (response) cal, insert pad, read S21/S12 and
   S11/S22 across the band. Expect S21 ≈ −40 dB ± datasheet tolerance,
   S11/S22 better than −15 dB.
2. **Record the exact 2.4 GHz reading** (the −41.x digit) on the next run.
3. **2 W rating (optional):** source + PA (≥ 33 dBm) → pad → extra ≥ 20 dB pad →
   FieldFox SA; run 10–30 min and check for drift. Never let the full PA output
   reach the FieldFox if the DUT pad fails.
