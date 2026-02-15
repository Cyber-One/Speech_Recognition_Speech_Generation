# Speech_Generation Architecture (Beginner Friendly)

## Goal

Convert compact spectral/feature information back into an audio-like 16 kHz waveform on a Pico using:

- Core 1: reverse neural network
- Core 0: synthesis + I2C + DAC GPIO

## Data Flow

1. Stage 3 (`Speech_Recognition_Translator`) writes feature/control bytes over I2C.
2. Core 0 stores those bytes in a 41-byte input buffer.
3. Stage 3 triggers NN inference by writing register `0x04 = 1`.
4. Core 1 computes 40-bin magnitudes.
5. Core 0 converts one image line (40 bins) into a 256-sample audio block.
6. Core 0 outputs one 8-bit sample every 62.5 µs (16 kHz).
6. Sample is output on GPIO 0-7 as a parallel 8-bit DAC value.

## DAC Hardware Layer (R-2R Ladder)

The firmware outputs an 8-bit value on GPIO 0-7. To turn that into analog voltage, use an external resistor DAC.

Recommended beginner setup:

- R-2R ladder using `R = 10 kΩ`, `2R = 20 kΩ`
- `GPIO7` = most significant bit, `GPIO0` = least significant bit
- Ladder analog output -> simple RC low-pass filter -> audio amplifier

Why this matters:

- GPIO pins are digital (only HIGH/LOW)
- The ladder combines weighted bit voltages into one analog-like level
- The RC filter smooths high-frequency stepping noise before amplification

## Why Two Cores?

- I2C can be bursty and asynchronous.
- NN inference can be computationally heavy.
- Splitting responsibilities keeps timing predictable for audio output.

## I2C IRQ Implementation Notes

This stage uses a **direct hardware IRQ-based I2C slave path** (not a helper wrapper), matching the style used in `Speech_Process_8bit_relu`.

### What this means

- The RP2040 I2C peripheral is configured directly in slave mode (`MASTER_MODE=0`, `IC_SLAVE_DISABLE=0`).
- Interrupts are enabled for:
  - `RX_FULL` (master wrote bytes)
  - `RD_REQ` (master requested bytes)
  - `STOP_DET` (transaction finished)
- `I2C0_IRQ` is handled by a dedicated ISR in `speech_generation.c`.

### Why this is useful for learners

- You can see exactly how I2C transactions map to register reads/writes.
- It is easier to debug with logic analyzer traces because every event is explicit.
- It avoids SDK-version differences around optional helper APIs.

## Stage-2 vs Stage-4 IRQ Path (Comparison)

Both projects use the same low-level design pattern:

1. Configure SDA/SCL as I2C pins with pull-ups.
2. Put I2C block into slave mode via hardware registers.
3. Enable interrupt mask bits for RX/RD_REQ/STOP.
4. Handle protocol state in IRQ handler using a current-register pointer + byte offsets.

### Key differences

- `Speech_Process_8bit_relu`
  - Uses **two** I2C peripherals (`i2c1` input packet, `i2c0` register/control).
  - Runs NN forward/backprop for recognition.
- `Speech_Generation`
  - Uses **one** I2C peripheral (`i2c0` at address `0x65`) as a stage-3-controlled slave.
  - Runs reverse NN + spectral-to-wave synthesis and drives GPIO DAC output.

## Spectral Reconstruction Strategy

Current scaffold uses a per-line inverse-transform style renderer:

- Each 40-bin line is treated as a compact spectrum for one 16 ms frame.
- The firmware renders a 256-sample time-domain block from that spectrum.
- Audio output steps through the rendered block at 16 kHz.

This keeps timing aligned to the 40x100 image model while remaining lightweight on RP2040.

## How This Relates to FFT

Stage 1 produced 40 bins from a 256-point FFT in the 500-5500 Hz band.
This stage reconstructs a time-domain signal from those bins.

For advanced implementations, you can extend this to overlap-add windows and richer phase modeling.

## Suggested Learning Path

1. Confirm register reads/writes with an I2C scanner or test script.
2. Write fixed bin patterns and observe DAC output.
3. Trigger NN and confirm bins change.
4. Listen through filtered DAC + amplifier.
5. Replace random init with trained weights.
6. Add envelope/windowing and better anti-alias filtering.
