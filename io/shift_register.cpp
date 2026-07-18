/**
 * @file shift_register.cpp
 * @brief Implementation of unified SPI driver for 74HC595/74HC165 shift registers.
 *
 * Uses the Pico SDK hardware SPI peripheral (SPI0) instead of bit-banging.
 * The latch and enable pins are controlled as regular GPIO.
 *
 * **SPI Transaction Protocol:**
 *
 * Half-duplex output (flush):
 *   1. Latch LOW  (74HC595: inhibit output update; 74HC165: parallel load)
 *   2. SPI write: shift out motor data MSB-first, last register first
 *   3. Latch HIGH (74HC595: update outputs from shift register)
 *
 * Half-duplex input (read):
 *   1. Latch LOW  (74HC165: parallel load current pin states)
 *   2. Latch HIGH (74HC165: freeze loaded data for serial shift)
 *   3. SPI read:  shift in sensor data
 *
 * Full-duplex (combined):
 *   1. Latch LOW  (parallel load inputs + hold outputs)
 *   2. Latch HIGH (freeze input data)
 *   3. SPI write+read simultaneously
 *   4. Latch pulse (update 595 outputs) — done by rising edge in step 2
 *
 * @note For full-duplex: The latch pulse that loads 74HC165 data also
 *       transfers the previously-shifted 74HC595 data to outputs.
 *       This means there's a one-cycle delay on outputs in full-duplex mode,
 *       which is acceptable for stepper motor control.
 */

#include "shift_register.h"
#include "hardware/spi.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"
#include <cstring>
#include <cstdio>

// ============================================================================
// --- INTERNAL STATE ---
// ============================================================================

/** SPI instance used for shift register communication */
#define SR_SPI_INST spi0

/** Number of PCBs (each has 1× 595 + 1× 165) */
static uint8_t g_num_regs = 0;

/** Whether full-duplex mode is active */
static bool g_full_duplex = false;

/** Whether the module has been initialized */
static bool g_initialized = false;

/** Output data buffer — each byte = one 74HC595 register */
static uint8_t g_out_buffer[MAX_SHIFT_REGS];

/** Input data buffer — each byte = one 74HC165 register */
static uint8_t g_in_buffer[MAX_SHIFT_REGS];

/** Temporary buffer for SPI transactions (data is sent last-register-first) */
static uint8_t g_spi_tx_buf[MAX_SHIFT_REGS];
static uint8_t g_spi_rx_buf[MAX_SHIFT_REGS];

// ============================================================================
// --- INITIALIZATION ---
// ============================================================================

void shift_register_init(uint32_t spi_speed_hz, uint8_t num_regs, bool full_duplex) {
    g_num_regs = (num_regs > MAX_SHIFT_REGS) ? MAX_SHIFT_REGS : num_regs;
    g_full_duplex = full_duplex;

    // --- Initialize SPI0 peripheral ---
    spi_init(SR_SPI_INST, spi_speed_hz);

    // SPI mode 0: CPOL=0, CPHA=0 (clock idle LOW, data sampled on rising edge)
    spi_set_format(SR_SPI_INST, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

    // --- Configure SPI pins ---
    gpio_set_function(SR_PIN_CLK, GPIO_FUNC_SPI);   // GP2 (phys 4) = SPI0 SCK
    gpio_set_function(SR_PIN_TX,  GPIO_FUNC_SPI);   // GP3 (phys 5) = SPI0 TX (MOSI)
    gpio_set_function(SR_PIN_RX,  GPIO_FUNC_SPI);   // GP4 (phys 6) = SPI0 RX (MISO)

    // --- Configure Latch pin (GP5, phys pin 7) as regular output ---
    gpio_init(SR_PIN_LATCH);
    gpio_set_dir(SR_PIN_LATCH, GPIO_OUT);
    gpio_put(SR_PIN_LATCH, 1);  // Default HIGH (outputs latched, no parallel load)

    // --- Configure Enable pin (GP6, phys pin 9) as regular output ---
    gpio_init(SR_PIN_ENABLE);
    gpio_set_dir(SR_PIN_ENABLE, GPIO_OUT);
    gpio_put(SR_PIN_ENABLE, 1);  // HIGH = outputs disabled (safe on boot)

    // --- Clear buffers ---
    memset(g_out_buffer, 0, sizeof(g_out_buffer));
    memset(g_in_buffer, 0, sizeof(g_in_buffer));

    g_initialized = true;

    // Flush zeros to all output registers
    shift_register_flush();

    uint32_t actual_speed = spi_get_baudrate(SR_SPI_INST);
    printf("[SHIFT_REG] SPI initialized (%d regs, speed=%lu Hz (actual=%lu), duplex=%s, pins: CLK=%d TX=%d RX=%d LATCH=%d EN=%d)\n",
           g_num_regs, (unsigned long)spi_speed_hz, (unsigned long)actual_speed,
           g_full_duplex ? "full" : "half",
           SR_PIN_CLK, SR_PIN_TX, SR_PIN_RX, SR_PIN_LATCH, SR_PIN_ENABLE);
}

void shift_register_set_spi_speed(uint32_t speed_hz) {
    if (!g_initialized) return;

    spi_set_baudrate(SR_SPI_INST, speed_hz);
    uint32_t actual_speed = spi_get_baudrate(SR_SPI_INST);
    printf("[SHIFT_REG] SPI speed changed to %lu Hz (actual=%lu)\n",
           (unsigned long)speed_hz, (unsigned long)actual_speed);
}

void shift_register_set_full_duplex(bool enabled) {
    g_full_duplex = enabled;
    printf("[SHIFT_REG] Full-duplex mode: %s\n", enabled ? "ON" : "OFF");
}

void shift_register_enable_output(bool enable) {
    if (!g_initialized) return;
    gpio_put(SR_PIN_ENABLE, enable ? 0 : 1);  // Active LOW
    printf("[SHIFT_REG] Output enable: %s\n", enable ? "ON" : "OFF");
}

// ============================================================================
// --- OUTPUT OPERATIONS ---
// ============================================================================

uint8_t* shift_register_output_data() {
    return g_out_buffer;
}

void shift_register_set_motor_bits(uint8_t bit_offset, uint8_t pattern) {
    int byte_idx = bit_offset / 8;
    int shift_amount = bit_offset % 8;

    if (byte_idx >= g_num_regs) return;

    // Clear 4 bits at given position and set new pattern
    g_out_buffer[byte_idx] &= ~(0x0F << shift_amount);
    g_out_buffer[byte_idx] |= ((pattern & 0x0F) << shift_amount);

    // If pattern crosses byte boundary (shift_amount > 4)
    if (shift_amount > 4 && byte_idx + 1 < g_num_regs) {
        g_out_buffer[byte_idx + 1] &= ~(0x0F >> (8 - shift_amount));
        g_out_buffer[byte_idx + 1] |= ((pattern & 0x0F) >> (8 - shift_amount));
    }
}

void shift_register_flush() {
    if (!g_initialized || g_num_regs == 0) return;

    // Prepare TX buffer: reverse byte order (last register in chain first)
    // Data is "pushed" through the cascade, so the last PCB's data must be sent first
    for (int i = 0; i < g_num_regs; i++) {
        g_spi_tx_buf[i] = g_out_buffer[g_num_regs - 1 - i];
    }

    if (g_full_duplex) {
        // Full-duplex: simultaneous write + read
        // 1. Latch LOW — parallel load 74HC165 inputs + hold 74HC595 outputs
        gpio_put(SR_PIN_LATCH, 0);
        sleep_us(1);
        // 2. Latch HIGH — freeze 74HC165 data for serial read + latch 74HC595 outputs
        gpio_put(SR_PIN_LATCH, 1);
        sleep_us(1);

        // 3. Simultaneously shift out new motor data and shift in sensor data
        spi_write_read_blocking(SR_SPI_INST, g_spi_tx_buf, g_spi_rx_buf, g_num_regs);

        // 4. Latch pulse to transfer newly shifted-out data to 74HC595 outputs
        gpio_put(SR_PIN_LATCH, 0);
        sleep_us(1);
        gpio_put(SR_PIN_LATCH, 1);

        // 5. Store received input data — no reversal (closest 165 shifts out first)
        for (int i = 0; i < g_num_regs; i++) {
            g_in_buffer[i] = g_spi_rx_buf[i];
        }
    } else {
        // Half-duplex: output only
        // 1. Latch LOW — hold outputs during shift
        gpio_put(SR_PIN_LATCH, 0);
        sleep_us(1);

        // 2. Shift out motor data
        spi_write_blocking(SR_SPI_INST, g_spi_tx_buf, g_num_regs);

        // 3. Latch HIGH — transfer shifted data to output pins
        gpio_put(SR_PIN_LATCH, 1);
        sleep_us(1);
    }
}

// ============================================================================
// --- INPUT OPERATIONS ---
// ============================================================================

void shift_register_input_read() {
    if (!g_initialized || g_num_regs == 0) return;

    // In full-duplex mode, input data was already read during flush()
    if (g_full_duplex) return;

    // Half-duplex input read:
    // 1. Latch LOW — parallel load current pin states into 74HC165
    gpio_put(SR_PIN_LATCH, 0);
    sleep_us(1);

    // 2. Latch HIGH — freeze loaded data, enable serial shifting
    gpio_put(SR_PIN_LATCH, 1);
    sleep_us(1);

    // 3. Read data via SPI (send dummy bytes to generate clock)
    memset(g_spi_tx_buf, 0, g_num_regs);
    spi_read_blocking(SR_SPI_INST, 0x00, g_spi_rx_buf, g_num_regs);

    // 4. Store received data — no reversal needed for 165!
    //    Unlike the 595 (where first byte sent reaches the furthest chip),
    //    the 165 shifts data OUT from the closest chip first.
    for (int i = 0; i < g_num_regs; i++) {
        g_in_buffer[i] = g_spi_rx_buf[i];
    }
}

bool shift_register_input_get_bit(uint8_t bit_index) {
    uint8_t byte_idx = bit_index / 8;
    uint8_t bit_pos = bit_index % 8;

    if (byte_idx >= g_num_regs) return false;

    return (g_in_buffer[byte_idx] >> bit_pos) & 1;
}

const uint8_t* shift_register_input_data() {
    return g_in_buffer;
}

uint8_t shift_register_get_num_regs() {
    return g_num_regs;
}
