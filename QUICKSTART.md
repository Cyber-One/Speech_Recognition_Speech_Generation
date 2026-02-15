# Speech_Generation Quick Start

## 1) Build

```bash
cd Speech_Generation
mkdir -p build
cd build
cmake ..
ninja
```

## 2) Flash to Pico

```bash
picotool load build/Speech_Generation.uf2 -fx
```

## 3) Wiring

### I2C (from Stage 3 master)

- GPIO 20 = SDA
- GPIO 21 = SCL
- Address = `0x65`

### DAC Output (8-bit parallel)

- GPIO 0..7 = DAC bits 0..7
- Connect through resistor DAC network (R-2R or weighted)

### Recommended R-2R wiring (beginner)

- Use `R = 10 kΩ`, `2R = 20 kΩ`
- GPIO7 is MSB, GPIO0 is LSB
- Ladder output goes to `DAC_OUT`
- Add RC filter before amplifier input

```txt
GPIO7 --R--+--2R--+--2R--+--2R--+--2R--+--2R--+--2R--+--2R--+--> DAC_OUT
GPIO6 --R--+      |      |      |      |      |      |      |
GPIO5 --R--+------+------+------+------+------+------+------+
GPIO4 --R--+------+------+------+------+------+------+------+
GPIO3 --R--+------+------+------+------+------+------+------+
GPIO2 --R--+------+------+------+------+------+------+------+
GPIO1 --R--+------+------+------+------+------+------+------+
GPIO0 --R--+------+------+------+------+------+------+------+

end of ladder: 2R to GND
```

Suggested analog stage:

- `DAC_OUT` → `1 kΩ` series resistor → amplifier input
- Amplifier input to GND with `10 nF` capacitor (simple low-pass)

## 4) Sanity Check Over Serial

At boot, USB serial should print:

```txt
Speech_Generation stage-4 starting...
I2C slave address: 0x65
```

## 5) Minimal I2C Test Sequence

1. Write `0x00` low byte with bit0 = 1 (`CTRL_AUDIO_ENABLE`)
2. Write input bytes via `0x02` + `0x03`
3. Trigger NN via `0x04 = 1`
4. Poll `0x01` for ready flags
5. Observe GPIO 0..7 toggling at audio rate

## 6) First Improvements to Try

- Train and load meaningful NN weights
- Add low-pass analog filter after DAC
- Replace additive synthesis with true block iFFT
- Add volume register and mute gate
