# Speech_Generation Register Map (I2C Slave `0x65`)

All register transactions follow the same style used in `Speech_Process_8bit_relu`:

1. Master writes register address byte
2. Master writes data bytes (for write ops) or reads data bytes (for read ops)

## Register Table

| Reg  | Size   | R/W | Description                                |
|------|--------|-----|--------------------------------------------|
| 0x00 | 16-bit | R/W | Control status                             |
| 0x01 | 16-bit | R/O | Runtime status flags                       |
| 0x02 | 16-bit | R/W | Input buffer address pointer (0..40)       |
| 0x03 | 8-bit  | R/W | Input data (auto-increment pointer)        |
| 0x04 | 8-bit  | W   | Trigger NN inference (`1` = run)           |
| 0x05 | 8-bit  | R/O | Last DAC sample output                     |
| 0x06 | 8-bit  | R/W | Spectral bin pointer (0..39)               |
| 0x07 | 8-bit  | R/W | Spectral bin data (auto-increment pointer) |
| 0x08 | 8-bit  | R/W | Output layer weight: neuron index          |
| 0x09 | 8-bit  | R/W | Output layer weight: hidden index          |
| 0x0A | 8-bit  | R/W | Output layer weight value (signed int8)    |
| 0x0B | 8-bit  | R/W | Hidden layer weight: neuron index          |
| 0x0C | 16-bit | R/W | Hidden layer weight: input index           |
| 0x0D | 8-bit  | R/W | Hidden layer weight value (signed int8)    |
| 0x0E | 16-bit | R/O | Firmware version (`0x0100`)                |
| 0x0F | 8-bit  | R/O | Device I2C address (`0x65`)                |

---

## `0x00` Control Status (R/W)

| Bit  | Name                 | Description                    |
|------|----------------------|--------------------------------|
| 0    | `CTRL_AUDIO_ENABLE`  | Enable synthesis + DAC output  |
| 1    | `CTRL_FREEZE_OUTPUT` | Freeze bin updates from Core 1 |
| 2-15 | Reserved             | Keep zero                      |

---

## `0x01` Runtime Status Flags (R/O)

| Bit  | Name                 | Description                     |
|------|----------------------|---------------------------------|
| 0    | `ST_NN_BUSY`         | Core 1 currently running NN     |
| 1    | `ST_NN_RESULT_READY` | New NN result available         |
| 2    | `ST_I2C_RX_ACTIVITY` | Input data was written over I2C |
| 3    | `ST_AUDIO_RUNNING`   | Audio loop currently enabled    |
| 4-15 | Reserved             |                                 |

---

## Input Buffer Access

- Set pointer via `0x02`
- Stream bytes via `0x03`
- Pointer auto-increments and wraps across 41-byte input buffer

## Spectral Bin Access

- Set pointer via `0x06`
- Stream bins via `0x07`
- Pointer auto-increments and wraps across 40 bins

---

## Typical Master Sequence

1. Write input features (`0x02`, `0x03`)
2. Trigger inference (`0x04` = `1`)
3. Poll `0x01` until `ST_NN_BUSY` clears and `ST_NN_RESULT_READY` sets
4. Optional: read bins (`0x06`, `0x07`) for diagnostics
5. Keep `CTRL_AUDIO_ENABLE` set in `0x00`
