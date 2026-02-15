#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/i2c.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/resets.h"

// ============================================================
// Stage-4 Speech Generation (RP2040)
// Core 0: I2C slave + 40-bin spectral reconstruction + 8-bit GPIO DAC
// Core 1: Reverse NN (single-channel control/features -> 40 bins)
// ============================================================

// -------------------- I2C Configuration ---------------------
#define I2C_SLAVE_PORT         i2c0
#define I2C_SLAVE_SDA          20
#define I2C_SLAVE_SCL          21
#define I2C_SLAVE_ADDRESS      0x65

// -------------------- DAC GPIO Configuration ----------------
#define DAC_GPIO_FIRST         0
#define DAC_GPIO_COUNT         8

// -------------------- Audio/Spectral Configuration ----------
#define SAMPLE_RATE_HZ         16000
#define FFT_SIZE               256
#define NUM_FREQ_BINS          40
#define FREQ_MIN_HZ            500
#define FREQ_STEP_HZ           125
#define IMAGE_LINES            100
#define FFT_BIN_START          8
#define FFT_BIN_STEP           2

// -------------------- Reverse NN Configuration --------------
#define NN_INPUT_BYTES         41
#define NN_HIDDEN_NEURONS      50
#define NN_OUTPUT_BINS         NUM_FREQ_BINS

// -------------------- Register Map --------------------------
#define REG_CONTROL_STATUS     0x00  // R/W 16-bit
#define REG_STATUS_FLAGS       0x01  // R/O 16-bit
#define REG_INPUT_ADDR_PTR     0x02  // R/W 16-bit
#define REG_INPUT_DATA         0x03  // R/W 8-bit (auto-increment)
#define REG_RUN_NN             0x04  // W: write 1 to trigger NN
#define REG_LAST_SAMPLE        0x05  // R/O 8-bit
#define REG_BIN_ADDR_PTR       0x06  // R/W 8-bit (0..39)
#define REG_BIN_DATA           0x07  // R/W 8-bit (auto-increment)
#define REG_OUT_WEIGHT_NEURON  0x08  // R/W 8-bit
#define REG_OUT_WEIGHT_INDEX   0x09  // R/W 8-bit
#define REG_OUT_WEIGHT_VALUE   0x0A  // R/W 8-bit signed
#define REG_HID_WEIGHT_NEURON  0x0B  // R/W 8-bit
#define REG_HID_WEIGHT_INDEX   0x0C  // R/W 16-bit
#define REG_HID_WEIGHT_VALUE   0x0D  // R/W 8-bit signed
#define REG_FW_VERSION         0x0E  // R/O 16-bit
#define REG_DEVICE_ADDR        0x0F  // R/O 8-bit
#define REG_IMAGE_LINE_PTR     0x10  // R/W 16-bit (0..99)
#define REG_IMAGE_DATA         0x11  // R/W 8-bit (40-byte row, auto-increment)
#define REG_GEN_PHONEME        0x12  // R/W 8-bit
#define REG_GEN_COMMAND        0x13  // W: command bits
#define REG_TRAIN_FEEDBACK     0x14  // R/W 8-bit (0..255)
#define REG_TRAIN_TARGET       0x15  // R/W 8-bit phoneme ID
#define REG_PLAYBACK_LINE      0x16  // R/O 16-bit current line

// Control/status bits in REG_CONTROL_STATUS
#define CTRL_AUDIO_ENABLE      (1u << 0)
#define CTRL_FREEZE_OUTPUT     (1u << 1)
#define CTRL_RESERVED2         (1u << 2)
#define CTRL_RESERVED3         (1u << 3)
#define CTRL_WRITABLE_MASK     (CTRL_AUDIO_ENABLE | CTRL_FREEZE_OUTPUT)

// REG_GEN_COMMAND bits
#define CMD_GENERATE_IMAGE     (1u << 0)
#define CMD_BACKPROP_STEP      (1u << 1)
#define CMD_RESET_IMAGE_PTR    (1u << 2)

// Status flags in REG_STATUS_FLAGS
#define ST_NN_BUSY             (1u << 0)
#define ST_NN_RESULT_READY     (1u << 1)
#define ST_I2C_RX_ACTIVITY     (1u << 2)
#define ST_AUDIO_RUNNING       (1u << 3)

#define FW_VERSION_VALUE       0x0100  // v1.0

// -------------------- Shared State --------------------------
static volatile uint16_t control_status = CTRL_AUDIO_ENABLE;
static volatile uint16_t status_flags = 0;
static volatile uint16_t input_addr_ptr = 0;
static volatile uint8_t bin_addr_ptr = 0;
static volatile uint8_t last_sample_u8 = 128;

static volatile uint8_t i2c_selected_reg = 0;
static volatile bool i2c_reg_selected = false;
static volatile uint8_t i2c_write_index = 0;
static volatile uint8_t i2c_tx_buf[4];
static volatile uint8_t i2c_tx_len = 0;
static volatile uint8_t i2c_tx_index = 0;

static volatile uint16_t image_line_ptr = 0;
static volatile uint8_t image_bin_ptr = 0;
static volatile uint8_t gen_phoneme = 0x05;
static volatile uint8_t train_feedback = 0;
static volatile uint8_t train_target = 0x05;
static volatile uint16_t playback_line = 0;
static volatile uint16_t playback_sample = 0;
static volatile uint16_t rendered_line = 0xFFFFu;
static volatile bool generate_request_pending = false;
static volatile bool backprop_request_pending = false;

// Input feature buffer (single-channel control/features)
static volatile uint8_t nn_input_live[NN_INPUT_BYTES];

// NN output bins (0..255 magnitude)
static volatile uint8_t spectral_bins_live[NUM_FREQ_BINS];
static volatile uint8_t image_buffer[IMAGE_LINES][NUM_FREQ_BINS];
static volatile uint8_t line_audio[FFT_SIZE];
static int16_t phoneme_bias[0x2D][NUM_FREQ_BINS];

// Core handoff buffers
static volatile uint8_t nn_input_shadow[NN_INPUT_BYTES];
static volatile uint8_t nn_output_shadow[NUM_FREQ_BINS];
static volatile bool nn_request_pending = false;
static volatile bool nn_result_ready = false;

// NN weights
static int8_t w1[NN_HIDDEN_NEURONS][NN_INPUT_BYTES];
static int8_t b1[NN_HIDDEN_NEURONS];
static int8_t w2[NN_OUTPUT_BINS][NN_HIDDEN_NEURONS];
static int8_t b2[NN_OUTPUT_BINS];

// index registers for weight access
static volatile uint8_t out_weight_neuron = 0;
static volatile uint8_t out_weight_index = 0;
static volatile uint8_t hid_weight_neuron = 0;
static volatile uint16_t hid_weight_index = 0;

// per-bin oscillators for iFFT-like line renderer
static float ifft_step_cos[NUM_FREQ_BINS];
static float ifft_step_sin[NUM_FREQ_BINS];

// -------------------- Utility -------------------------------
static inline int8_t clamp_int8(int32_t value) {
    if (value > 127) return 127;
    if (value < -128) return -128;
    return (int8_t)value;
}

static inline uint8_t clamp_u8(int32_t value) {
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (uint8_t)value;
}

static inline uint16_t read_u16_le(volatile uint16_t value) {
    return value;
}

static inline void write_dac_u8(uint8_t sample) {
    last_sample_u8 = sample;
    for (uint8_t bit = 0; bit < DAC_GPIO_COUNT; bit++) {
        bool level = ((sample >> bit) & 0x01u) != 0;
        gpio_put(DAC_GPIO_FIRST + bit, level);
    }
}

// -------------------- Reverse NN ----------------------------
static uint32_t rng_state = 0x2468ACE1u;

static uint32_t rng_next(void) {
    rng_state = (1103515245u * rng_state) + 12345u;
    return rng_state;
}

static void nn_init(void) {
    for (int hidden = 0; hidden < NN_HIDDEN_NEURONS; hidden++) {
        b1[hidden] = 0;
        for (int input = 0; input < NN_INPUT_BYTES; input++) {
            w1[hidden][input] = (int8_t)(((rng_next() >> 24) & 0x0F) - 8);
        }
    }

    for (int output = 0; output < NN_OUTPUT_BINS; output++) {
        b2[output] = 0;
        for (int hidden = 0; hidden < NN_HIDDEN_NEURONS; hidden++) {
            w2[output][hidden] = (int8_t)(((rng_next() >> 24) & 0x0F) - 8);
        }
    }

    for (int index = 0; index < NN_INPUT_BYTES; index++) {
        nn_input_live[index] = 0;
    }

    for (int bin = 0; bin < NUM_FREQ_BINS; bin++) {
        spectral_bins_live[bin] = 0;
        int k = FFT_BIN_START + (bin * FFT_BIN_STEP);
        float delta = (2.0f * (float)M_PI * (float)k) / (float)FFT_SIZE;
        ifft_step_cos[bin] = cosf(delta);
        ifft_step_sin[bin] = sinf(delta);
    }

    for (int n = 0; n < FFT_SIZE; n++) {
        line_audio[n] = 128;
    }

    for (int line = 0; line < IMAGE_LINES; line++) {
        for (int bin = 0; bin < NUM_FREQ_BINS; bin++) {
            image_buffer[line][bin] = 0;
        }
    }

    for (int phoneme = 0; phoneme <= 0x2C; phoneme++) {
        for (int bin = 0; bin < NUM_FREQ_BINS; bin++) {
            phoneme_bias[phoneme][bin] = 0;
        }
    }
}

static void nn_forward(const volatile uint8_t *input, volatile uint8_t *output_bins) {
    uint8_t hidden_act[NN_HIDDEN_NEURONS];

    for (int hidden = 0; hidden < NN_HIDDEN_NEURONS; hidden++) {
        int32_t acc = b1[hidden];
        for (int input_index = 0; input_index < NN_INPUT_BYTES; input_index++) {
            acc += ((int32_t)input[input_index] * (int32_t)w1[hidden][input_index]) >> 7;
        }
        hidden_act[hidden] = (acc <= 0) ? 0 : clamp_u8(acc);
    }

    for (int output = 0; output < NN_OUTPUT_BINS; output++) {
        int32_t acc = b2[output];
        for (int hidden = 0; hidden < NN_HIDDEN_NEURONS; hidden++) {
            acc += ((int32_t)hidden_act[hidden] * (int32_t)w2[output][hidden]) >> 7;
        }
        output_bins[output] = (acc <= 0) ? 0 : clamp_u8(acc);
    }
}

static void generate_image_for_phoneme(uint8_t phoneme_id) {
    int center = (int)(phoneme_id - 0x05);
    if (center < 0) center = 0;
    center %= NUM_FREQ_BINS;

    for (int line = 0; line < IMAGE_LINES; line++) {
        float env = sinf(((float)(line + 1) * (float)M_PI) / (float)(IMAGE_LINES + 1));
        if (env < 0.0f) env = 0.0f;
        float time_mod = 0.7f + 0.3f * sinf((2.0f * (float)M_PI * (float)line / 24.0f) + ((float)phoneme_id * 0.11f));

        for (int bin = 0; bin < NUM_FREQ_BINS; bin++) {
            int dist = abs(bin - center);
            int profile = 255 - (dist * 18);
            if (profile < 0) profile = 0;

            float value = (float)profile * env * time_mod;
            value += (float)phoneme_bias[phoneme_id <= 0x2C ? phoneme_id : 0x2C][bin];
            image_buffer[line][bin] = clamp_u8((int32_t)value);
        }
    }

    playback_line = 0;
    playback_sample = 0;
    rendered_line = 0xFFFFu;
}

static void backprop_step_for_phoneme(uint8_t phoneme_id, uint8_t feedback) {
    if (phoneme_id < 0x05 || phoneme_id > 0x2C) return;

    int error = 204 - (int)feedback;
    if (error <= 0) return;

    int center = (int)(phoneme_id - 0x05);
    center %= NUM_FREQ_BINS;

    for (int bin = 0; bin < NUM_FREQ_BINS; bin++) {
        int dist = abs(bin - center);
        int step = (error / 16) - dist;
        if (step > 6) step = 6;
        if (step < -4) step = -4;

        int32_t next = (int32_t)phoneme_bias[phoneme_id][bin] + step;
        if (next > 127) next = 127;
        if (next < -128) next = -128;
        phoneme_bias[phoneme_id][bin] = (int16_t)next;
    }
}

// -------------------- Spectral Reconstruction ---------------
static void render_line_audio_from_image(uint16_t line_index) {
    const volatile uint8_t *bins = image_buffer[line_index % IMAGE_LINES];
    float osc_cos[NUM_FREQ_BINS];
    float osc_sin[NUM_FREQ_BINS];

    for (int bin = 0; bin < NUM_FREQ_BINS; bin++) {
        osc_cos[bin] = 1.0f;
        osc_sin[bin] = 0.0f;
    }

    for (int sample = 0; sample < FFT_SIZE; sample++) {
        float accumulator = 0.0f;

        for (int bin = 0; bin < NUM_FREQ_BINS; bin++) {
            float amplitude = ((float)bins[bin]) / 255.0f;
            accumulator += amplitude * osc_cos[bin];

            float c = osc_cos[bin];
            float s = osc_sin[bin];
            osc_cos[bin] = (c * ifft_step_cos[bin]) - (s * ifft_step_sin[bin]);
            osc_sin[bin] = (s * ifft_step_cos[bin]) + (c * ifft_step_sin[bin]);
        }

        float normalized = accumulator / (float)NUM_FREQ_BINS;
        int32_t out = (int32_t)(128.0f + (normalized * 255.0f));
        line_audio[sample] = clamp_u8(out);
    }

    rendered_line = (uint16_t)(line_index % IMAGE_LINES);
}

// -------------------- I2C Register Handling -----------------
static void prepare_tx_buffer_for_reg(uint8_t reg) {
    i2c_tx_index = 0;
    i2c_tx_len = 0;

    switch (reg) {
        case REG_CONTROL_STATUS: {
            uint16_t value = read_u16_le(control_status);
            i2c_tx_buf[0] = (uint8_t)(value & 0xFFu);
            i2c_tx_buf[1] = (uint8_t)((value >> 8) & 0xFFu);
            i2c_tx_len = 2;
            break;
        }
        case REG_STATUS_FLAGS: {
            uint16_t value = read_u16_le(status_flags);
            i2c_tx_buf[0] = (uint8_t)(value & 0xFFu);
            i2c_tx_buf[1] = (uint8_t)((value >> 8) & 0xFFu);
            i2c_tx_len = 2;
            break;
        }
        case REG_INPUT_ADDR_PTR: {
            uint16_t value = input_addr_ptr;
            i2c_tx_buf[0] = (uint8_t)(value & 0xFFu);
            i2c_tx_buf[1] = (uint8_t)((value >> 8) & 0xFFu);
            i2c_tx_len = 2;
            break;
        }
        case REG_INPUT_DATA: {
            i2c_tx_buf[0] = nn_input_live[input_addr_ptr % NN_INPUT_BYTES];
            i2c_tx_len = 1;
            break;
        }
        case REG_LAST_SAMPLE: {
            i2c_tx_buf[0] = last_sample_u8;
            i2c_tx_len = 1;
            break;
        }
        case REG_BIN_ADDR_PTR: {
            i2c_tx_buf[0] = bin_addr_ptr;
            i2c_tx_len = 1;
            break;
        }
        case REG_BIN_DATA: {
            i2c_tx_buf[0] = spectral_bins_live[bin_addr_ptr % NUM_FREQ_BINS];
            i2c_tx_len = 1;
            break;
        }
        case REG_OUT_WEIGHT_NEURON: {
            i2c_tx_buf[0] = out_weight_neuron;
            i2c_tx_len = 1;
            break;
        }
        case REG_OUT_WEIGHT_INDEX: {
            i2c_tx_buf[0] = out_weight_index;
            i2c_tx_len = 1;
            break;
        }
        case REG_OUT_WEIGHT_VALUE: {
            i2c_tx_buf[0] = (uint8_t)w2[out_weight_neuron % NN_OUTPUT_BINS][out_weight_index % NN_HIDDEN_NEURONS];
            i2c_tx_len = 1;
            break;
        }
        case REG_HID_WEIGHT_NEURON: {
            i2c_tx_buf[0] = hid_weight_neuron;
            i2c_tx_len = 1;
            break;
        }
        case REG_HID_WEIGHT_INDEX: {
            i2c_tx_buf[0] = (uint8_t)(hid_weight_index & 0xFFu);
            i2c_tx_buf[1] = (uint8_t)((hid_weight_index >> 8) & 0xFFu);
            i2c_tx_len = 2;
            break;
        }
        case REG_HID_WEIGHT_VALUE: {
            i2c_tx_buf[0] = (uint8_t)w1[hid_weight_neuron % NN_HIDDEN_NEURONS][hid_weight_index % NN_INPUT_BYTES];
            i2c_tx_len = 1;
            break;
        }
        case REG_FW_VERSION: {
            i2c_tx_buf[0] = (uint8_t)(FW_VERSION_VALUE & 0xFFu);
            i2c_tx_buf[1] = (uint8_t)((FW_VERSION_VALUE >> 8) & 0xFFu);
            i2c_tx_len = 2;
            break;
        }
        case REG_DEVICE_ADDR: {
            i2c_tx_buf[0] = I2C_SLAVE_ADDRESS;
            i2c_tx_len = 1;
            break;
        }
        case REG_IMAGE_LINE_PTR: {
            i2c_tx_buf[0] = (uint8_t)(image_line_ptr & 0xFFu);
            i2c_tx_buf[1] = (uint8_t)((image_line_ptr >> 8) & 0xFFu);
            i2c_tx_len = 2;
            break;
        }
        case REG_IMAGE_DATA: {
            uint16_t line = image_line_ptr % IMAGE_LINES;
            i2c_tx_buf[0] = image_buffer[line][image_bin_ptr % NUM_FREQ_BINS];
            i2c_tx_len = 1;
            break;
        }
        case REG_GEN_PHONEME: {
            i2c_tx_buf[0] = gen_phoneme;
            i2c_tx_len = 1;
            break;
        }
        case REG_TRAIN_FEEDBACK: {
            i2c_tx_buf[0] = train_feedback;
            i2c_tx_len = 1;
            break;
        }
        case REG_TRAIN_TARGET: {
            i2c_tx_buf[0] = train_target;
            i2c_tx_len = 1;
            break;
        }
        case REG_PLAYBACK_LINE: {
            i2c_tx_buf[0] = (uint8_t)(playback_line & 0xFFu);
            i2c_tx_buf[1] = (uint8_t)((playback_line >> 8) & 0xFFu);
            i2c_tx_len = 2;
            break;
        }
        default: {
            i2c_tx_buf[0] = 0;
            i2c_tx_len = 1;
            break;
        }
    }
}

static void write_reg_byte(uint8_t reg, uint8_t value, uint8_t write_index) {
    switch (reg) {
        case REG_CONTROL_STATUS: {
            uint16_t working = control_status;
            if (write_index == 0) {
                working = (working & 0xFF00u) | value;
            } else if (write_index == 1) {
                working = (working & 0x00FFu) | ((uint16_t)value << 8);
                uint16_t writable_bits = (uint16_t)(working & CTRL_WRITABLE_MASK);
                control_status = (control_status & ~CTRL_WRITABLE_MASK) | writable_bits;
            }
            break;
        }
        case REG_INPUT_ADDR_PTR: {
            if (write_index == 0) {
                input_addr_ptr = (input_addr_ptr & 0xFF00u) | value;
            } else if (write_index == 1) {
                input_addr_ptr = (input_addr_ptr & 0x00FFu) | ((uint16_t)value << 8);
                input_addr_ptr %= NN_INPUT_BYTES;
            }
            break;
        }
        case REG_INPUT_DATA: {
            nn_input_live[input_addr_ptr % NN_INPUT_BYTES] = value;
            input_addr_ptr = (uint16_t)((input_addr_ptr + 1u) % NN_INPUT_BYTES);
            status_flags |= ST_I2C_RX_ACTIVITY;
            break;
        }
        case REG_RUN_NN: {
            if (value == 1u) {
                if (!(status_flags & ST_NN_BUSY)) {
                    for (int i = 0; i < NN_INPUT_BYTES; i++) {
                        nn_input_shadow[i] = nn_input_live[i];
                    }
                    nn_request_pending = true;
                    status_flags &= (uint16_t)~ST_NN_RESULT_READY;
                }
            }
            break;
        }
        case REG_BIN_ADDR_PTR: {
            bin_addr_ptr = (uint8_t)(value % NUM_FREQ_BINS);
            break;
        }
        case REG_BIN_DATA: {
            spectral_bins_live[bin_addr_ptr % NUM_FREQ_BINS] = value;
            bin_addr_ptr = (uint8_t)((bin_addr_ptr + 1u) % NUM_FREQ_BINS);
            break;
        }
        case REG_IMAGE_LINE_PTR: {
            if (write_index == 0) {
                image_line_ptr = (image_line_ptr & 0xFF00u) | value;
            } else if (write_index == 1) {
                image_line_ptr = (image_line_ptr & 0x00FFu) | ((uint16_t)value << 8);
                image_line_ptr %= IMAGE_LINES;
                image_bin_ptr = 0;
            }
            break;
        }
        case REG_IMAGE_DATA: {
            uint16_t line = image_line_ptr % IMAGE_LINES;
            image_buffer[line][image_bin_ptr % NUM_FREQ_BINS] = value;
            image_bin_ptr++;
            if (image_bin_ptr >= NUM_FREQ_BINS) {
                image_bin_ptr = 0;
                image_line_ptr = (uint16_t)((image_line_ptr + 1u) % IMAGE_LINES);
            }
            break;
        }
        case REG_GEN_PHONEME: {
            gen_phoneme = value;
            break;
        }
        case REG_GEN_COMMAND: {
            if (value & CMD_RESET_IMAGE_PTR) {
                image_line_ptr = 0;
                image_bin_ptr = 0;
            }
            if (value & CMD_GENERATE_IMAGE) {
                generate_request_pending = true;
            }
            if (value & CMD_BACKPROP_STEP) {
                backprop_request_pending = true;
            }
            break;
        }
        case REG_TRAIN_FEEDBACK: {
            train_feedback = value;
            break;
        }
        case REG_TRAIN_TARGET: {
            train_target = value;
            break;
        }
        case REG_OUT_WEIGHT_NEURON: {
            out_weight_neuron = (uint8_t)(value % NN_OUTPUT_BINS);
            break;
        }
        case REG_OUT_WEIGHT_INDEX: {
            out_weight_index = (uint8_t)(value % NN_HIDDEN_NEURONS);
            break;
        }
        case REG_OUT_WEIGHT_VALUE: {
            w2[out_weight_neuron % NN_OUTPUT_BINS][out_weight_index % NN_HIDDEN_NEURONS] = (int8_t)value;
            break;
        }
        case REG_HID_WEIGHT_NEURON: {
            hid_weight_neuron = (uint8_t)(value % NN_HIDDEN_NEURONS);
            break;
        }
        case REG_HID_WEIGHT_INDEX: {
            if (write_index == 0) {
                hid_weight_index = (hid_weight_index & 0xFF00u) | value;
            } else if (write_index == 1) {
                hid_weight_index = (hid_weight_index & 0x00FFu) | ((uint16_t)value << 8);
                hid_weight_index %= NN_INPUT_BYTES;
            }
            break;
        }
        case REG_HID_WEIGHT_VALUE: {
            w1[hid_weight_neuron % NN_HIDDEN_NEURONS][hid_weight_index % NN_INPUT_BYTES] = (int8_t)value;
            break;
        }
        default:
            break;
    }
}

static void i2c0_irq_handler(void) {
    i2c_hw_t *hw = i2c_get_hw(I2C_SLAVE_PORT);
    uint32_t status = hw->intr_stat;

    // Master is reading from us.
    if (status & (1u << 5)) {  // IC_INTR_RD_REQ
        if (!i2c_reg_selected) {
            hw->data_cmd = 0;
        } else {
            if (i2c_tx_len == 0 || i2c_tx_index >= i2c_tx_len) {
                prepare_tx_buffer_for_reg(i2c_selected_reg);
            }

            uint8_t tx = i2c_tx_buf[(i2c_tx_index < i2c_tx_len) ? i2c_tx_index : 0];
            hw->data_cmd = tx;

            if (i2c_tx_index < i2c_tx_len) {
                i2c_tx_index++;
            }

            if (i2c_selected_reg == REG_INPUT_DATA) {
                input_addr_ptr = (uint16_t)((input_addr_ptr + 1u) % NN_INPUT_BYTES);
                i2c_tx_len = 0;
            } else if (i2c_selected_reg == REG_BIN_DATA) {
                bin_addr_ptr = (uint8_t)((bin_addr_ptr + 1u) % NUM_FREQ_BINS);
                i2c_tx_len = 0;
            } else if (i2c_selected_reg == REG_IMAGE_DATA) {
                image_bin_ptr++;
                if (image_bin_ptr >= NUM_FREQ_BINS) {
                    image_bin_ptr = 0;
                    image_line_ptr = (uint16_t)((image_line_ptr + 1u) % IMAGE_LINES);
                }
                i2c_tx_len = 0;
            }
        }

        (void)hw->clr_rd_req;
    }

    // Master wrote data to us.
    if (status & (1u << 2)) {  // IC_INTR_RX_FULL
        while (i2c_get_read_available(I2C_SLAVE_PORT) > 0) {
            uint8_t rx_byte = (uint8_t)(hw->data_cmd & 0xFFu);

            if (!i2c_reg_selected) {
                i2c_selected_reg = rx_byte;
                i2c_reg_selected = true;
                i2c_write_index = 0;
                i2c_tx_len = 0;
                i2c_tx_index = 0;
            } else {
                write_reg_byte(i2c_selected_reg, rx_byte, i2c_write_index);
                i2c_write_index++;
            }
        }
    }

    // Transaction finished.
    if (status & (1u << 9)) {  // IC_INTR_STOP_DET
        (void)hw->clr_stop_det;
        i2c_reg_selected = false;
        i2c_write_index = 0;
        i2c_tx_len = 0;
        i2c_tx_index = 0;
    }
}

// -------------------- Core 1 Entry --------------------------
static void core1_nn_worker(void) {
    while (true) {
        if (nn_request_pending) {
            status_flags |= ST_NN_BUSY;
            nn_forward(nn_input_shadow, nn_output_shadow);
            nn_request_pending = false;
            nn_result_ready = true;
            status_flags &= (uint16_t)~ST_NN_BUSY;
            status_flags |= ST_NN_RESULT_READY;
        } else {
            tight_loop_contents();
        }
    }
}

// -------------------- Initialization ------------------------
static void init_dac_gpio(void) {
    for (uint8_t pin = DAC_GPIO_FIRST; pin < (DAC_GPIO_FIRST + DAC_GPIO_COUNT); pin++) {
        gpio_init(pin);
        gpio_set_dir(pin, GPIO_OUT);
        gpio_put(pin, false);
    }
}

static void init_i2c_slave(void) {
    gpio_set_function(I2C_SLAVE_SDA, GPIO_FUNC_I2C);
    gpio_set_function(I2C_SLAVE_SCL, GPIO_FUNC_I2C);
    gpio_pull_up(I2C_SLAVE_SDA);
    gpio_pull_up(I2C_SLAVE_SCL);

    // Reset and configure hardware in slave mode (same style as stage-2).
    reset_block(1u << RESET_I2C0);
    unreset_block(1u << RESET_I2C0);
    sleep_us(100);

    i2c_hw_t *hw = i2c_get_hw(I2C_SLAVE_PORT);

    hw->enable = 0;
    sleep_us(10);
    while (hw->enable_status & 1u) {
    }

    uint32_t con = hw->con;
    con &= ~(1u << 0);  // MASTER_MODE = 0
    con &= ~(1u << 6);  // IC_SLAVE_DISABLE = 0
    hw->con = con;

    hw->sar = I2C_SLAVE_ADDRESS;
    hw->ss_scl_hcnt = 36;
    hw->ss_scl_lcnt = 36;
    hw->rx_tl = 0;
    hw->intr_mask = (1u << 2) | (1u << 5) | (1u << 9);  // RX_FULL | RD_REQ | STOP_DET

    hw->enable = 1;
    sleep_us(10);
    while (!(hw->enable_status & 1u)) {
    }

    irq_set_exclusive_handler(I2C0_IRQ, i2c0_irq_handler);
    irq_set_enabled(I2C0_IRQ, true);
}

int main(void) {
    stdio_init_all();
    sleep_ms(1000);

    printf("Speech_Generation stage-4 starting...\n");
    printf("I2C slave address: 0x%02X\n", I2C_SLAVE_ADDRESS);

    nn_init();
    init_dac_gpio();
    init_i2c_slave();

    multicore_launch_core1(core1_nn_worker);

    uint32_t sample_period_us = (1000000u / SAMPLE_RATE_HZ);
    uint32_t next_sample_time = time_us_32() + sample_period_us;

    while (true) {
        if (generate_request_pending) {
            generate_request_pending = false;
            generate_image_for_phoneme(gen_phoneme);
            render_line_audio_from_image(playback_line);
        }

        if (backprop_request_pending) {
            backprop_request_pending = false;
            backprop_step_for_phoneme(train_target, train_feedback);
            generate_image_for_phoneme(train_target);
            render_line_audio_from_image(playback_line);
        }

        if (nn_result_ready && !(control_status & CTRL_FREEZE_OUTPUT)) {
            for (int i = 0; i < NUM_FREQ_BINS; i++) {
                spectral_bins_live[i] = nn_output_shadow[i];
            }
            nn_result_ready = false;
        }

        bool audio_enabled = (control_status & CTRL_AUDIO_ENABLE) != 0;
        if (audio_enabled) {
            status_flags |= ST_AUDIO_RUNNING;
            uint32_t now = time_us_32();
            if ((int32_t)(now - next_sample_time) >= 0) {
                next_sample_time += sample_period_us;
                if (rendered_line != (playback_line % IMAGE_LINES)) {
                    render_line_audio_from_image(playback_line);
                }

                uint8_t sample = line_audio[playback_sample % FFT_SIZE];
                write_dac_u8(sample);

                if (!(control_status & CTRL_FREEZE_OUTPUT)) {
                    playback_sample++;
                    if (playback_sample >= FFT_SIZE) {
                        playback_sample = 0;
                        playback_line = (uint16_t)((playback_line + 1u) % IMAGE_LINES);
                    }
                }
            }
        } else {
            status_flags &= (uint16_t)~ST_AUDIO_RUNNING;
            write_dac_u8(128);
        }

        tight_loop_contents();
    }

    return 0;
}
