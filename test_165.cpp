/**
 * @file test_165.cpp
 * @brief Standalone test for 74HC165 input shift register.
 *
 * Reads all 74HC165 inputs continuously and prints raw byte values.
 * Use a jumper wire to touch each input to 3.3V or GND — you should
 * see the corresponding bit change in the output.
 *
 * Wiring under test:
 *   GP2 (phys 4) = SCK  → 74HC165 CLK (pin 2)
 *   GP3 (phys 5) = MOSI → 74HC595 SER (not used in test)
 *   GP4 (phys 6) = MISO ← 74HC165 QH  (pin 9)
 *   GP5 (phys 7) = Latch → 74HC165 SH/LD (pin 1)
 *   GP6 (phys 9) = OE   → 74HC595 OE (not used)
 *
 * Build: add to CMakeLists.txt or compile standalone
 * Flash: copy test_165.uf2 to Pico in BOOTSEL mode
 */

#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/stdlib.h"
#include <cstdio>
#include <cstring>

// --- Pin definitions (must match shift_register.h) ---
#define SR_PIN_CLK 2    // GP2 (phys 4) = SPI0 SCK
#define SR_PIN_TX 3     // GP3 (phys 5) = SPI0 TX
#define SR_PIN_RX 4     // GP4 (phys 6) = SPI0 RX
#define SR_PIN_LATCH 5  // GP5 (phys 7) = Latch
#define SR_PIN_ENABLE 6 // GP6 (phys 9) = Output Enable

#define SR_SPI_INST spi0
#define MAX_REGS 8

static uint8_t g_num_regs = 0;

int main() {
  // --- Init stdio ---
  stdio_init_all();
  setvbuf(stdout, NULL, _IONBF, 0);

  // Wait for USB serial
  while (!stdio_usb_connected()) {
    sleep_ms(100);
  }

  printf("\n=== 74HC165 Input Test ===\n\n");

  // --- How many registers? ---
  printf("Enter number of 74HC165 chips in cascade (1-8): ");
  // Default to 1 if no input after 5 seconds
  g_num_regs = 1;
  printf("%d (default)\n", g_num_regs);

  printf("Testing %d register(s)\n", g_num_regs);
  printf("Pinout: SCK=GP%d TX=GP%d RX=GP%d LATCH=GP%d\n\n", SR_PIN_CLK,
         SR_PIN_TX, SR_PIN_RX, SR_PIN_LATCH);

  // --- Init SPI0 ---
  spi_init(SR_SPI_INST, 1000000); // 1 MHz
  spi_set_format(SR_SPI_INST, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

  gpio_set_function(SR_PIN_CLK, GPIO_FUNC_SPI);
  gpio_set_function(SR_PIN_TX, GPIO_FUNC_SPI);
  gpio_set_function(SR_PIN_RX, GPIO_FUNC_SPI);

  // --- Latch pin ---
  gpio_init(SR_PIN_LATCH);
  gpio_set_dir(SR_PIN_LATCH, GPIO_OUT);
  gpio_put(SR_PIN_LATCH, 1);

  // --- Enable pin (not critical for input test, but set it) ---
  gpio_init(SR_PIN_ENABLE);
  gpio_set_dir(SR_PIN_ENABLE, GPIO_OUT);
  gpio_put(SR_PIN_ENABLE, 1); // HIGH = outputs disabled

  printf("SPI initialized at 1 MHz\n");
  printf("Reading inputs every 500ms...\n\n");
  printf("Connect a jumper from an input pin to:\n");
  printf("  3.3V → bit should read 1\n");
  printf("  GND  → bit should read 0\n");
  printf("  FLOAT → bit may randomly toggle (needs pull-up!)\n\n");

  uint8_t rx_buf[MAX_REGS];
  uint8_t tx_buf[MAX_REGS];
  uint8_t last_rx[MAX_REGS];
  memset(last_rx, 0xFF, sizeof(last_rx)); // Force first print

  uint32_t read_count = 0;

  while (true) {
    // --- Read 74HC165 ---
    // 1. Parallel load
    gpio_put(SR_PIN_LATCH, 0);
    sleep_us(5);
    gpio_put(SR_PIN_LATCH, 1);
    sleep_us(5);

    // 2. Shift out data via SPI
    memset(tx_buf, 0, g_num_regs);
    spi_read_blocking(SR_SPI_INST, 0x00, rx_buf, g_num_regs);

    read_count++;

    // --- Check if data changed ---
    bool changed = false;
    for (int i = 0; i < g_num_regs; i++) {
      if (rx_buf[i] != last_rx[i]) {
        changed = true;
        break;
      }
    }

    if (changed || (read_count % 10 == 0)) {
      printf("[%5u] ", read_count);
      for (int i = 0; i < g_num_regs; i++) {
        printf("reg%d=0x%02X (", i, rx_buf[i]);
        // Print individual bits
        for (int b = 7; b >= 0; b--) {
          printf("%c", (rx_buf[i] >> b) & 1 ? '1' : '0');
        }
        printf(")  ");
      }
      printf("\n");

      // Check for floating inputs
      for (int i = 0; i < g_num_regs; i++) {
        if (rx_buf[i] != 0x00 && rx_buf[i] != 0xFF) {
          // Partial bits set — probably working correctly
        }
      }

      memcpy(last_rx, rx_buf, g_num_regs);
    }

    sleep_ms(500);
  }

  return 0;
}
