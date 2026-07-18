/**
 * @file shift_register.h
 * @brief Unified SPI driver for 74HC595 (output) and 74HC165 (input) shift registers.
 *
 * This module communicates with shift registers via the Pico's hardware SPI
 * peripheral instead of bit-banging. Both register types share a single SPI bus:
 *
 * **Fixed Pin Assignment (new PCB):**
 *   - GP2 (phys pin 4) — SPI Clock (SCK)  → both 74HC595 and 74HC165
 *   - GP3 (phys pin 5) — SPI TX (MOSI)    → 74HC595 serial data in (DS)
 *   - GP4 (phys pin 6) — SPI RX (MISO)    ← 74HC165 serial data out (QH)
 *   - GP5 (phys pin 7) — Latch (RCLK/SH_LD) → shared between both register types
 *   - GP6 (phys pin 9) — Enable (OE, active LOW, external pull-up for safe boot)
 *
 * **PCB Layout (per board):**
 *   Each PCB has 1× 74HC595 + 1× 74HC165 and supports 2 steppers + 2 sensors.
 *   - 74HC595 outputs: bits 4-7 (E,F,G,H) = stepper 1, bits 0-3 (A,B,C,D) = stepper 2
 *   - 74HC165 inputs:  bit 0 (port A) = sensor 1, bit 1 (port B) = sensor 2
 *
 * **Operating Modes:**
 *   - Half-duplex (default): Output flush and input read are separate operations.
 *     Each uses its own latch cycle.
 *   - Full-duplex: Single SPI transaction simultaneously writes output data
 *     and reads input data, sharing one latch cycle.
 *
 * @note Output data is kept in a RAM buffer and physically sent
 *       to registers only when shift_register_flush() is called.
 */

#ifndef SHIFT_REGISTER_H
#define SHIFT_REGISTER_H

#include <cstdint>

// ============================================================================
// --- FIXED PIN DEFINITIONS ---
// ============================================================================

#define SR_PIN_CLK      2   ///< SPI Clock (SCK) — shared by 595 and 165 (physical pin 4)
#define SR_PIN_TX       3   ///< SPI TX (MOSI) — to 74HC595 DS (physical pin 5)
#define SR_PIN_RX       4   ///< SPI RX (MISO) — from 74HC165 QH (physical pin 6)
#define SR_PIN_LATCH    5   ///< Latch — shared (RCLK for 595, SH/LD for 165) (physical pin 7)
#define SR_PIN_ENABLE   6   ///< Output Enable (active LOW, external pull-up) (physical pin 9)

// ============================================================================
// --- MAXIMUM BUFFER SIZE ---
// ============================================================================

/**
 * Maximum number of shift registers in cascade (each = 8 bits = 1 PCB).
 * 8 registers = 8 PCBs = 16 motors.
 */
#define MAX_SHIFT_REGS 8

// ============================================================================
// --- UNIFIED SHIFT REGISTER API ---
// ============================================================================

/**
 * @brief Initializes the SPI bus and GPIO pins for shift register communication.
 *
 * Configures SPI0 peripheral, sets up latch and enable pins,
 * and clears all output data. The enable pin is set HIGH (outputs disabled)
 * until shift_register_enable_output(true) is called.
 *
 * @param spi_speed_hz  SPI clock frequency in Hz (e.g. 1000000 = 1 MHz)
 * @param num_regs      Number of PCBs in cascade (each has 1× 595 + 1× 165)
 * @param full_duplex   If true, flush and read happen simultaneously
 */
void shift_register_init(uint32_t spi_speed_hz, uint8_t num_regs, bool full_duplex);

/**
 * @brief Changes the SPI clock speed at runtime.
 *
 * Re-initializes the SPI peripheral with the new frequency.
 * Can be called while the system is running (hot-reload).
 *
 * @param speed_hz  New SPI clock frequency in Hz
 */
void shift_register_set_spi_speed(uint32_t speed_hz);

/**
 * @brief Enables or disables full-duplex mode at runtime.
 *
 * @param enabled  true = full-duplex (simultaneous read+write)
 */
void shift_register_set_full_duplex(bool enabled);

/**
 * @brief Controls the output enable pin (GP6, physical pin 9).
 *
 * @param enable  true = pull LOW (outputs active), false = pull HIGH (outputs disabled)
 */
void shift_register_enable_output(bool enable);

/**
 * @brief Returns pointer to output data buffer.
 *
 * Buffer size is num_regs bytes. Each byte corresponds to one
 * PCB in cascade (index 0 = first PCB = closest to MCU).
 *
 * Writing to buffer does not affect output pins until
 * shift_register_flush() is called.
 *
 * @return Pointer to output buffer
 */
uint8_t* shift_register_output_data();

/**
 * @brief Sets 4-bit pattern for motor at given bit position.
 *
 * This function writes 4 bits (coil pattern) at position defined
 * by bit_offset in output buffer. Usage:
 *   - bit_offset 0: bits 0-3 of first register (stepper 2 on PCB 0)
 *   - bit_offset 4: bits 4-7 of first register (stepper 1 on PCB 0)
 *   - bit_offset 8: bits 0-3 of second register (stepper 2 on PCB 1)
 *   - etc.
 *
 * @param bit_offset  Position of first bit in total data stream
 * @param pattern     4-bit coil pattern (lower 4 bits)
 */
void shift_register_set_motor_bits(uint8_t bit_offset, uint8_t pattern);

/**
 * @brief Sends entire output buffer to 74HC595 shift registers via SPI.
 *
 * In half-duplex mode: Only writes output data.
 * In full-duplex mode: Simultaneously writes output data and reads input data.
 *
 * Should be called once per main loop iteration, after updating all motors.
 */
void shift_register_flush();

/**
 * @brief Reads current state of all 74HC165 input registers via SPI.
 *
 * In half-duplex mode: Performs a separate latch + SPI read cycle.
 * In full-duplex mode: This is a no-op (data was already read during flush).
 */
void shift_register_input_read();

/**
 * @brief Returns state of a specific bit in input register.
 *
 * @param bit_index  Bit index (0 = first bit of first register)
 * @return           true if bit is logic 1, false if 0
 */
bool shift_register_input_get_bit(uint8_t bit_index);

/**
 * @brief Returns pointer to input data buffer.
 *
 * @return Pointer to input buffer (valid after shift_register_input_read or flush in full-duplex)
 */
const uint8_t* shift_register_input_data();

/**
 * @brief Returns the number of registers currently configured.
 *
 * @return Number of PCBs in cascade
 */
uint8_t shift_register_get_num_regs();

#endif // SHIFT_REGISTER_H
