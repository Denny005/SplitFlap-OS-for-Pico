/**
 * @file main.cpp
 * @brief Main entry point of the Split-Flap display firmware for Raspberry Pi
 * Pico 2 W.
 *
 * This file serves as a thin orchestrator for the entire system.
 * All logic is delegated to specialized modules.
 *
 * ## Architecture (Bare-Metal)
 *
 * Everything runs in a single cooperative main loop on Core 0.
 * WiFi/lwIP events are processed in the background via timer IRQs
 * (pico_cyw43_arch_lwip_threadsafe_background).
 *
 * ## Boot Sequence
 *
 * 1. Initialize stdio (USB console)
 * 2. Config manager (load from flash)
 * 3. WiFi connection (AP or STA mode) — PRIORITY
 * 4. Start network protocols (HTTP server for Web UI)
 * 5. If num_digits > 0: initialize shift registers + digits + calibration
 *    If num_digits == 0: clean start, user sets up via Web UI
 *
 * ## Main Loop
 *
 * Non-blocking loop processes:
 * - Show controller (content to display)
 * - Animation controller (digit coordination)
 * - Stepper drivers (motor steps)
 * - Shift registers (I/O operations)
 * - Network protocols (NTP, MQTT, WiFi reconnect)
 * - WiFi events (lwIP callback processing via cyw43_arch_poll)
 */

#include "hardware/watchdog.h"
#include "pico/cyw43_arch.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

// --- System Modules ---
#include "animation/animation_controller.h"
#include "config/config_manager.h"
#include "digit/splitflap_digit.h"
#include "display/scheduler.h"
#include "display/show_controller.h"
#include "io/serial_console.h"
#include "io/shift_register.h"
#include "network/protocol_manager.h"
#include "network/wifi_manager.h"
#include "stepper/stepper_driver.h"
#include "util/version.h"

// --- IPC ---
#include "ipc.h"

// ============================================================================
// --- GLOBAL INSTANCES ---
// ============================================================================

/** Simple mailbox for show commands (replaces FreeRTOS queue) */
ShowMailbox g_show_mailbox = {{}, false};

/** Pending scoreboard update from network callbacks */
ScoreUpdate g_score_update = {0, 0, false, false};

/** Deferred actions requested by network callbacks, executed in main loop */
volatile uint32_t g_pending_actions = 0;

/** Manual step requests per digit (Web UI arrows), executed in main loop */
volatile uint8_t g_pending_digit_steps[MAX_DIGITS] = {};

/**
 * Array of all split-flap digits.
 * Actual active count is g_num_active_digits.
 * Max supported digits is MAX_DIGITS (16).
 */
SplitFlapDigit g_all_digits[MAX_DIGITS];

/**
 * Number of active initialized digits.
 * Set during init from config.
 * 0 on clean first boot.
 */
uint8_t g_num_active_digits = 0;

/**
 * Flag indicating if hardware (shift registers, digits)
 * was successfully initialized. False on clean system.
 */
static bool g_hardware_initialized = false;

/** Reset reason of this boot (shown in the Web UI System tab) */
const char* g_reset_reason = "power-on";

/**
 * Watchdog timeout. Generous on purpose: a flash config save disables
 * IRQs for tens of ms and WiFi reconnects can stall the loop briefly —
 * the watchdog is a last-resort recovery from a true hang, not a pacing tool.
 */
#define WATCHDOG_TIMEOUT_MS 5000

// ============================================================================
// --- INITIALIZATION FUNCTIONS ---
// ============================================================================

/**
 * @brief Initializes shift registers based on config.
 *
 * Auto-calculates the number of PCBs (registers) from digit count.
 * Each PCB supports 2 digits (2 steppers + 2 sensors).
 * Uses the new unified SPI-based init.
 */
static void init_shift_registers() {
  SystemConfig *cfg = config_manager_get();

  // Auto-calculate number of PCBs (registers) from digit count
  // Each PCB has 1× 74HC595 (2 steppers) + 1× 74HC165 (2 sensors)
  uint8_t num_regs = (cfg->num_digits + 1) / 2; // ceil(num_digits / 2)
  if (num_regs == 0)
    num_regs = 1; // At least 1 register

  printf("[MAIN] Auto-calculated %d PCB(s) for %d digits\n", num_regs,
         cfg->num_digits);

  // Unified SPI-based init (output + input on shared bus)
  shift_register_init(cfg->shift_regs.spi_speed_hz, num_regs,
                      cfg->shift_regs.full_duplex);
}

/**
 * @brief Initializes hardware (shift registers + digits + calibration).
 *
 * Called ONLY if num_digits > 0. Skipped on clean system.
 * Hardware is initialized AFTER WiFi, so user can configure
 * digits via Web UI before anything moves.
 */
static void init_hardware() {
  SystemConfig *cfg = config_manager_get();
  g_num_active_digits = cfg->num_digits;

  if (g_num_active_digits == 0) {
    printf("[MAIN] No digits configured. Skipping hardware init.\n");
    printf("[MAIN] Add digits via Web UI and reboot.\n");

    // Still initialize animation and display with 0 digits
    animation_init(g_all_digits, 0, &cfg->animation);
    show_controller_init(&cfg->display, 0);
    g_hardware_initialized = false;
    return;
  }

  printf("[MAIN] Initializing hardware for %d digits...\n",
         g_num_active_digits);

  // Initialize shift registers
  init_shift_registers();

  // Enable shift register outputs (pull enable pin LOW)
  shift_register_enable_output(true);

  // Initialize digits — resolve each digit's charset by id
  for (int i = 0; i < g_num_active_digits; i++) {
    uint8_t cs_id = cfg->digits[i].charset_id;
    if (cs_id >= cfg->num_charsets)
      cs_id = 0; // Deleted/invalid charset — fall back to default
    digit_init(&g_all_digits[i], &cfg->digits[i], cfg->charsets[cs_id].chars,
               &cfg->motion, cfg->coil_sequence, cfg->coil_phases, i);
  }

  // Initialize animation controller
  animation_init(g_all_digits, g_num_active_digits, &cfg->animation);

  // Initialize show controller (pushes the boot show)
  show_controller_init(&cfg->display, g_num_active_digits);

  // Start calibration for all digits
  printf("[MAIN] Starting calibration for %d digits...\n", g_num_active_digits);
  for (int i = 0; i < g_num_active_digits; i++) {
    digit_calibrate(&g_all_digits[i]);
  }

  g_hardware_initialized = true;
}

/**
 * @brief Applies new motion config to all digits.
 *
 * Used for immediate parameter updates (speed, acceleration, step mode)
 * via Web UI without rebooting.
 */
void apply_motion_config() {
  SystemConfig *cfg = config_manager_get();

  // 1. Rebuild coil sequence for the configured step mode
  config_apply_step_mode(cfg);

  // Speeds, accelerations, steps_per_rev and magnet_offset are configured
  // in full steps; half-step mode (8 phases) doubles ticks per full step
  uint8_t step_scale = (cfg->coil_phases >= 4) ? cfg->coil_phases / 4 : 1;

  // 2. Apply to digits
  for (int i = 0; i < g_num_active_digits; i++) {
    g_all_digits[i].stepper.max_speed = cfg->motion.max_speed * step_scale;
    g_all_digits[i].stepper.calibration_speed = cfg->motion.calibration_speed * step_scale;
    g_all_digits[i].stepper.acceleration = cfg->motion.acceleration * step_scale;
    g_all_digits[i].stepper.deceleration = cfg->motion.deceleration * step_scale;
    g_all_digits[i].sleep_delay_ms = cfg->motion.sleep_delay_ms;

    g_all_digits[i].stepper.coil_phases = cfg->coil_phases;
    g_all_digits[i].stepper.coil_seq = cfg->coil_sequence;
    // Keep phase index valid if the phase count shrank (half → full step)
    g_all_digits[i].stepper.phase_index %= cfg->coil_phases;

    // On a live step-mode change the tracked position (and an in-flight
    // target) must be rescaled to keep flap alignment
    StepperDriver* drv = &g_all_digits[i].stepper;
    int32_t new_spr = (int32_t)cfg->digits[i].steps_per_rev * step_scale;
    if (new_spr != drv->steps_per_rev && drv->steps_per_rev > 0) {
      bool was_moving = (drv->state == STEPPER_MOVING);
      int32_t new_target =
          (int32_t)((int64_t)drv->target_step * new_spr / drv->steps_per_rev);
      drv->current_step =
          (int32_t)((int64_t)drv->current_step * new_spr / drv->steps_per_rev);
      drv->steps_per_rev = (uint16_t)new_spr;
      g_all_digits[i].magnet_offset = cfg->digits[i].magnet_offset * step_scale;
      if (was_moving) {
        stepper_move_to(drv, new_target); // recompute distance + profile
      }
    }
  }

  // 3. Apply animation settings
  animation_set_config(&cfg->animation);

  printf("[MAIN] Motion config applied (mode: %s)\n",
         cfg->motion.motor_step_mode == 1 ? "Half Step" : "Full Step");
}

/**
 * @brief Applies new SPI configuration at runtime.
 *
 * Used for immediate SPI speed/duplex changes via Web UI without rebooting.
 */
void apply_spi_config() {
  SystemConfig *cfg = config_manager_get();
  shift_register_set_spi_speed(cfg->shift_regs.spi_speed_hz);
  shift_register_set_full_duplex(cfg->shift_regs.full_duplex);
  printf("[MAIN] SPI config applied (speed=%lu Hz, duplex=%s)\n",
         (unsigned long)cfg->shift_regs.spi_speed_hz,
         cfg->shift_regs.full_duplex ? "full" : "half");
}

/**
 * @brief Initializes WiFi and network protocols.
 *
 * This is the FIRST step after loading config.
 * On a clean system (no SSID), it automatically creates an AP
 * with a DHCP server so the user can connect and setup everything.
 *
 * @return true if WiFi is up (STA connected or AP active)
 */
static bool init_network() {
  if (!wifi_manager_init()) {
    printf("[MAIN] ERROR: WiFi initialization failed!\n");
    return false;
  }

  // Start protocols (HTTP server for Web UI is critical)
  protocol_manager_init();
  return true;
}

/**
 * @brief Executes actions requested by network callbacks.
 *
 * HTTP/UDP/MQTT handlers run in lwIP IRQ context and must not touch the
 * digit state machines, stepper parameters, or the SPI peripheral directly
 * — they set a flag instead (see ipc.h) and the work happens here, in the
 * main loop, where that state is owned.
 */
static void process_pending_actions() {
  uint32_t actions = ipc_take_actions();
  if (actions == 0)
    return;

  if (actions & ACTION_APPLY_MOTION)
    apply_motion_config();

  if ((actions & ACTION_APPLY_SPI) && g_hardware_initialized)
    apply_spi_config();

  if (actions & ACTION_APPLY_DISPLAY) {
    SystemConfig *cfg = config_manager_get();
    show_controller_set_config(&cfg->display, g_num_active_digits);
  }

  if (actions & ACTION_PROTO_RELOAD) {
    cyw43_arch_lwip_begin();
    protocol_manager_reload();
    cyw43_arch_lwip_end();
    // WiFi power-save level may have changed with the config
    wifi_manager_apply_power_save();
  }

  if ((actions & ACTION_CALIBRATE) && g_hardware_initialized) {
    printf("[MAIN] Recalibration requested\n");
    for (int i = 0; i < g_num_active_digits; i++) {
      digit_calibrate(&g_all_digits[i]);
    }
  }
}

/**
 * @brief Executes manual step requests from the Web UI (▲ arrows).
 *
 * Steps only apply to idle digits; presses during movement are dropped
 * (the UI disables the arrows while a digit is not idle).
 */
static void process_pending_digit_steps() {
  if (!g_hardware_initialized)
    return;

  for (int i = 0; i < g_num_active_digits; i++) {
    if (ipc_take_digit_steps(i) > 0) {
      if (digit_step_next(&g_all_digits[i])) {
        // Reflect the step in the displayed text so internal state
        // matches the physical flaps (target_char = char being moved to)
        show_controller_note_manual_step((uint8_t)i, g_all_digits[i].target_char);
      }
    }
  }
}

// ============================================================================
// --- MAIN ENTRY POINT ---
// ============================================================================

/**
 * @brief Main application function.
 *
 * Initialization sequence:
 * 1. stdio (USB serial console)
 * 2. Config manager (load from flash)
 * 3. WiFi + network protocols (PRIORITY — Web UI must run)
 * 4. Hardware (shift registers + digits + calibration) — ONLY if num_digits > 0
 *
 * Then enters cooperative main loop.
 */
int main() {
  // --- 1. Init stdio (USB serial console) ---
  stdio_init_all();
  setvbuf(stdout, NULL, _IONBF, 0); // Disable buffering

  // Capture the reset reason before the watchdog is (re)armed
  if (watchdog_caused_reboot()) {
    g_reset_reason = watchdog_enable_caused_reboot() ? "watchdog" : "software";
  }

  printf("================================================\n");
  printf("  Split-Flap Display Controller v%s\n", FW_VERSION);
  printf("  Build: %s | Reset: %s\n", FW_BUILD_DATE, g_reset_reason);
  printf("================================================\n\n");

  // --- 2. Config Manager (load config from flash) ---
  config_manager_init();

  SystemConfig *cfg = config_manager_get();
  printf("[MAIN] Config loaded. num_digits=%d, wifi_ssid=\"%s\"\n",
         cfg->num_digits, cfg->wifi.ssid);

  // --- 3. WiFi + network protocols ---
  printf("[MAIN] Starting WiFi...\n");
  bool network_ok = init_network();

  if (!network_ok) {
    printf("[MAIN] WiFi failed. System running without network access.\n");
  } else {
    printf("[MAIN] WiFi up. IP: %s\n", wifi_manager_get_ip());
  }

  // Seed RNG for ANIM_RANDOM_DELAY — WiFi connect time adds some entropy
  srand(time_us_32());

  // --- 4. Hardware (shift registers + digits + calibration) ---
  init_hardware();

  if (g_num_active_digits == 0) {
    printf("[MAIN] *** CLEAN SYSTEM — connect to WiFi and open Web UI ***\n");
  }

  // --- 5. Auxiliary services ---
  serial_console_init();
  scheduler_init();

  // Watchdog armed last — everything above (WiFi connect, calibration
  // start) may legitimately take longer than the timeout
  watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

  printf("[MAIN] Entering main loop (watchdog %d ms).\n", WATCHDOG_TIMEOUT_MS);

  // --- 6. Cooperative main loop ---
  // Track output enable state for power management
  bool outputs_enabled = true;

  while (true) {
    // The loop is alive — feed the watchdog
    watchdog_update();

    // No-op with the threadsafe_background arch (events run in IRQs);
    // kept so a future switch to the poll arch still works
    cyw43_arch_poll();

    // Update network protocols (NTP sync, MQTT, WiFi reconnect)
    protocol_manager_update();

    // USB-serial command console (same JSON grammar as UDP/MQTT)
    serial_console_update();

    // Scheduled commands (cron-style, needs NTP time)
    scheduler_update();

    // Execute actions requested by network callbacks (calibrate, config apply)
    process_pending_actions();

    // Execute manual digit steps requested via Web UI
    process_pending_digit_steps();

    // Hardware processing (only if digits are configured)
    if (g_hardware_initialized) {
      // Update show stack + displayed content (checks mailbox for commands)
      show_controller_update();

      // Update animation controller
      animation_update();

      // Read input shift registers (hall sensors)
      shift_register_input_read();

      // Update all digits (state machines + stepper timing)
      for (int i = 0; i < g_num_active_digits; i++) {
        digit_update(&g_all_digits[i]);
      }

      // Flush output shift register
      shift_register_flush();

      // --- Enable pin power management ---
      // If no digit is driving its motor, disable register outputs
      bool all_idle = true;
      for (int i = 0; i < g_num_active_digits; i++) {
        if (digit_is_active(&g_all_digits[i])) {
          all_idle = false;
          break;
        }
      }

      if (all_idle && outputs_enabled) {
        shift_register_enable_output(false);
        outputs_enabled = false;
      } else if (!all_idle && !outputs_enabled) {
        shift_register_enable_output(true);
        outputs_enabled = true;
      }
    }

    // Small yield — prevents busy-looping at 100% CPU
    // Tight enough for smooth stepper control (~1ms resolution)
    sleep_us(100);
  }

  return 0;
}
