/**
 * @file config_manager.cpp
 * @brief Implementation of configuration manager with flash persistence.
 *
 * Configuration is stored in the last 4 KB sector of the Pico's flash memory.
 * Pico 2 W has 4 MB flash (Winbond W25Q32), so the config sector
 * starts at address 0x103FF000 (offset 0x3FF000).
 *
 * Save process:
 * 1. Disable interrupts (flash operations are not thread-safe)
 * 2. Erase sector (4 KB)
 * 3. Write data (in 256B pages)
 * 4. Enable interrupts
 *
 * A lightweight JSON parser is implemented directly here because
 * we don't have full-fledged JSON libraries on Pico without
 * unnecessary memory overhead.
 */

#include "config_manager.h"
#include "../util/utf8.h"
#include "../util/json_mini.h"
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include "pico/stdlib.h"
#include "hardware/flash.h"
#include "hardware/sync.h"

// Config must fit into one flash sector (it is saved as a raw struct)
static_assert(sizeof(SystemConfig) <= CONFIG_FLASH_SECTOR_SIZE,
              "SystemConfig exceeds the 4 KB config flash sector");

// ============================================================================
// --- FLASH LAYOUT ---
// ============================================================================

/**
 * Offset of the config sector from the start of flash.
 * Pico 2 W has 4 MB flash. We use the last sector.
 * PICO_FLASH_SIZE_BYTES is defined in pico-sdk (4 * 1024 * 1024).
 */
#define CONFIG_FLASH_OFFSET (PICO_FLASH_SIZE_BYTES - CONFIG_FLASH_SECTOR_SIZE)

/** Pointer to config in flash (read directly via XIP) */
#define CONFIG_FLASH_ADDR   (XIP_BASE + CONFIG_FLASH_OFFSET)

// ============================================================================
// --- GLOBAL CONFIGURATION ---
// ============================================================================

/** Single instance of system configuration in RAM */
static SystemConfig g_config;

// ============================================================================
// --- OLD VERSION MIGRATIONS (v2, v3, v4 → v5) ---
// ============================================================================
//
// Version 2 stored a charset (with explicit num_flaps) inside every digit.
// Version 3 introduced named shared charsets but still had display *modes*
// (text/clock/date/weather/cycle). Version 4 replaced modes with the show
// stack — the persisted display config is now a boot Show. Version 5 grows
// AnimationConfig (13 new modes + suspense/idle-breathe parameters). The
// structs below freeze the exact old memory layouts so old flash configs
// can be read and migrated instead of being thrown away (which would drop
// WiFi credentials).

/** v2/v3 display modes — only used to translate old configs to a boot show */
enum DisplayModeOld : uint8_t {
    OLD_MODE_TEXT    = 0,
    OLD_MODE_CLOCK   = 1,
    OLD_MODE_DATE    = 2,
    OLD_MODE_WEATHER = 3,
    OLD_MODE_CYCLE   = 4
};

/** AnimationConfig layout used by config v2 through v4 (3 fields only) */
struct AnimationConfigV2 {
    AnimationMode mode;
    uint16_t sequential_delay_ms;
    uint16_t random_delay_max_ms;
};

struct DigitConfigV2 {
    int16_t magnet_offset;
    uint16_t steps_per_rev;
    uint8_t num_flaps;
    char    char_set[64];
    uint8_t char_set_len;
};

struct DisplayConfigV2 {
    DisplayModeOld current_mode;
    char static_text[32];
    uint16_t cycle_interval_s;
    bool clock_24h;
    int8_t timezone_offset;
    char weather_text[32];
};

// WiFi/Protocol/Motion/ShiftReg configs are unchanged since v2
struct SystemConfigV2 {
    uint32_t magic;
    uint16_t version;
    WiFiConfig      wifi;
    ProtocolConfig  protocols;
    DisplayConfigV2 display;
    MotionConfig    motion;
    AnimationConfigV2 animation;
    ShiftRegConfig  shift_regs;
    DigitConfigV2   digits[MAX_DIGITS];
    uint8_t         num_digits;
    uint8_t         coil_sequence[MAX_COIL_PHASES];
    uint8_t         coil_phases;
};

struct DisplayConfigV3 {
    DisplayModeOld current_mode;
    char static_text[MAX_TEXT_LEN];
    uint16_t cycle_interval_s;
    bool clock_24h;
    int8_t timezone_offset;
    char weather_text[MAX_TEXT_LEN];
};

// All sections except display are unchanged between v3 and v4
struct SystemConfigV3 {
    uint32_t magic;
    uint16_t version;
    WiFiConfig      wifi;
    ProtocolConfig  protocols;
    DisplayConfigV3 display;
    MotionConfig    motion;
    AnimationConfigV2 animation;
    ShiftRegConfig  shift_regs;
    CharsetConfig   charsets[MAX_CHARSETS];
    uint8_t         num_charsets;
    DigitConfig     digits[MAX_DIGITS];
    uint8_t         num_digits;
    uint8_t         coil_sequence[MAX_COIL_PHASES];
    uint8_t         coil_phases;
};

// v4 screens had no countdown_end field
struct ShowScreenV4 {
    uint32_t target_epoch;
    uint16_t duration_s;
    ScreenType type;
    int8_t anim_mode;
    char text[MAX_TEXT_LEN];
};

struct ShowV4 {
    char name[MAX_SHOW_NAME];
    uint32_t duration_s;
    uint16_t rotations;
    ShowLifetime lifetime;
    uint8_t num_screens;
    ShowScreenV4 screens[MAX_SHOW_SCREENS];
};

struct DisplayConfigV4 {
    bool clock_24h;
    int8_t timezone_offset;
    ShowV4 boot_show;
};

// v4 differs from v5 in the animation section (3-field layout) and the
// show screens (no countdown_end)
struct SystemConfigV4 {
    uint32_t magic;
    uint16_t version;
    WiFiConfig      wifi;
    ProtocolConfig  protocols;
    DisplayConfigV4 display;
    MotionConfig    motion;
    AnimationConfigV2 animation;
    ShiftRegConfig  shift_regs;
    CharsetConfig   charsets[MAX_CHARSETS];
    uint8_t         num_charsets;
    DigitConfig     digits[MAX_DIGITS];
    uint8_t         num_digits;
    uint8_t         coil_sequence[MAX_COIL_PHASES];
    uint8_t         coil_phases;
};

/** Copies a v4 show into the current layout (countdown_end defaults to 0). */
static void migrate_show_v4(const ShowV4* old_show, Show* out) {
    out->set_defaults();
    memcpy(out->name, old_show->name, sizeof(out->name));
    out->name[sizeof(out->name) - 1] = '\0';
    out->duration_s = old_show->duration_s;
    out->rotations = old_show->rotations;
    out->lifetime = old_show->lifetime;
    out->num_screens = (old_show->num_screens <= MAX_SHOW_SCREENS)
                       ? old_show->num_screens : MAX_SHOW_SCREENS;
    for (int i = 0; i < MAX_SHOW_SCREENS; i++) {
        const ShowScreenV4* os = &old_show->screens[i];
        ShowScreen* ns = &out->screens[i];
        ns->target_epoch = os->target_epoch;
        ns->duration_s = os->duration_s;
        ns->type = os->type;
        ns->anim_mode = os->anim_mode;
        ns->countdown_end = CDEND_STOP;
        memcpy(ns->text, os->text, sizeof(ns->text));
        ns->text[sizeof(ns->text) - 1] = '\0';
    }
}

/**
 * @brief Copies an old 3-field animation config into g_config, filling
 *        the v5 additions with defaults.
 */
static void migrate_animation_v2(const AnimationConfigV2* old_anim) {
    g_config.animation.set_defaults();
    // Old configs only knew modes 0-4; anything else means corruption
    if (old_anim->mode <= ANIM_RANDOM_DELAY) {
        g_config.animation.mode = old_anim->mode;
    }
    g_config.animation.sequential_delay_ms = old_anim->sequential_delay_ms;
    g_config.animation.random_delay_max_ms = old_anim->random_delay_max_ms;
}

/**
 * @brief Builds a v4 boot show from an old display mode config.
 *
 * TEXT/CLOCK/DATE map to a single-screen permanent show; CYCLE becomes a
 * three-screen show (text → clock → date) with the old cycle interval as
 * screen duration. WEATHER no longer exists and falls back to static text.
 */
static void old_mode_to_boot_show(DisplayModeOld mode, const char* static_text,
                                  uint16_t cycle_interval_s, Show* out) {
    out->set_defaults();
    strncpy(out->name, "boot", sizeof(out->name) - 1);
    out->lifetime = LIFETIME_PERMANENT;

    if (mode == OLD_MODE_CYCLE) {
        out->num_screens = 3;
        ScreenType types[3] = { SCREEN_TEXT, SCREEN_CLOCK, SCREEN_DATE };
        for (int i = 0; i < 3; i++) {
            out->screens[i].type = types[i];
            out->screens[i].duration_s = (cycle_interval_s > 0) ? cycle_interval_s : 10;
        }
        strncpy(out->screens[0].text, static_text, sizeof(out->screens[0].text) - 1);
        return;
    }

    out->num_screens = 1;
    out->screens[0].duration_s = 0; // single screen — stay forever
    switch (mode) {
        case OLD_MODE_CLOCK: out->screens[0].type = SCREEN_CLOCK; break;
        case OLD_MODE_DATE:  out->screens[0].type = SCREEN_DATE;  break;
        default: // TEXT and WEATHER
            out->screens[0].type = SCREEN_TEXT;
            strncpy(out->screens[0].text, static_text, sizeof(out->screens[0].text) - 1);
            break;
    }
}

/**
 * @brief Builds the v3 charset string of one v2 digit.
 *
 * v2 allowed num_flaps != charset length; in v3 the charset length defines
 * the flap count, so the old charset is truncated or space-padded to
 * num_flaps to preserve the digit's motion behavior. v2 charsets were
 * plain ASCII (one byte per flap).
 */
static void v2_digit_charset(const DigitConfigV2* d, char* out, int out_len) {
    int len = d->char_set_len;
    if (len >= out_len) len = out_len - 1;
    if (len > d->num_flaps) len = d->num_flaps;
    memcpy(out, d->char_set, len);
    while (len < d->num_flaps && len < out_len - 1) {
        out[len++] = ' ';
    }
    out[len] = '\0';
}

/**
 * @brief Migrates a version 2 flash config into g_config (version 4).
 *
 * Unique per-digit charsets are deduplicated into the shared charset list;
 * in practice all v2 digits used the default set, so this yields one entry.
 */
static void migrate_config_v2(const SystemConfigV2* old_cfg) {
    printf("[CONFIG] Migrating config v2 -> v%d...\n", CONFIG_VERSION);

    g_config.set_defaults();

    // Unchanged sections
    g_config.wifi = old_cfg->wifi;
    g_config.protocols = old_cfg->protocols;
    g_config.motion = old_cfg->motion;
    migrate_animation_v2(&old_cfg->animation);
    g_config.shift_regs = old_cfg->shift_regs;
    memcpy(g_config.coil_sequence, old_cfg->coil_sequence, sizeof(g_config.coil_sequence));
    g_config.coil_phases = old_cfg->coil_phases;

    // Display — the old mode config becomes the boot show
    g_config.display.clock_24h = old_cfg->display.clock_24h;
    g_config.display.timezone_offset = old_cfg->display.timezone_offset;
    old_mode_to_boot_show(old_cfg->display.current_mode, old_cfg->display.static_text,
                          old_cfg->display.cycle_interval_s, &g_config.display.boot_show);

    // Digits — deduplicate charsets into the shared list
    g_config.num_digits = (old_cfg->num_digits <= MAX_DIGITS) ? old_cfg->num_digits : MAX_DIGITS;
    for (int i = 0; i < g_config.num_digits; i++) {
        const DigitConfigV2* od = &old_cfg->digits[i];
        DigitConfig* nd = &g_config.digits[i];
        nd->magnet_offset = od->magnet_offset;
        nd->steps_per_rev = od->steps_per_rev;

        char chars[CHARSET_MAX_BYTES];
        v2_digit_charset(od, chars, sizeof(chars));

        // Find an existing identical charset or append a new one
        int id = -1;
        for (int c = 0; c < g_config.num_charsets; c++) {
            if (strcmp(g_config.charsets[c].chars, chars) == 0) {
                id = c;
                break;
            }
        }
        if (id < 0 && g_config.num_charsets < MAX_CHARSETS) {
            id = g_config.num_charsets++;
            snprintf(g_config.charsets[id].name, CHARSET_NAME_LEN, "Migrated %d", id);
            strncpy(g_config.charsets[id].chars, chars, CHARSET_MAX_BYTES - 1);
            g_config.charsets[id].chars[CHARSET_MAX_BYTES - 1] = '\0';
        }
        nd->charset_id = (id >= 0) ? (uint8_t)id : 0;
    }

    printf("[CONFIG] Migration done (%d digits, %d charsets)\n",
           g_config.num_digits, g_config.num_charsets);
}

/**
 * @brief Migrates a version 3 flash config into g_config (version 4).
 *
 * Only the display section changed: modes/weather/cycle are replaced by
 * the boot show. Everything else is copied verbatim.
 */
static void migrate_config_v3(const SystemConfigV3* old_cfg) {
    printf("[CONFIG] Migrating config v3 -> v%d...\n", CONFIG_VERSION);

    g_config.set_defaults();

    g_config.wifi = old_cfg->wifi;
    g_config.protocols = old_cfg->protocols;
    g_config.motion = old_cfg->motion;
    migrate_animation_v2(&old_cfg->animation);
    g_config.shift_regs = old_cfg->shift_regs;
    memcpy(g_config.coil_sequence, old_cfg->coil_sequence, sizeof(g_config.coil_sequence));
    g_config.coil_phases = old_cfg->coil_phases;

    g_config.num_charsets = (old_cfg->num_charsets >= 1 && old_cfg->num_charsets <= MAX_CHARSETS)
                            ? old_cfg->num_charsets : 1;
    memcpy(g_config.charsets, old_cfg->charsets, sizeof(g_config.charsets));

    g_config.num_digits = (old_cfg->num_digits <= MAX_DIGITS) ? old_cfg->num_digits : MAX_DIGITS;
    memcpy(g_config.digits, old_cfg->digits, sizeof(g_config.digits));

    g_config.display.clock_24h = old_cfg->display.clock_24h;
    g_config.display.timezone_offset = old_cfg->display.timezone_offset;
    old_mode_to_boot_show(old_cfg->display.current_mode, old_cfg->display.static_text,
                          old_cfg->display.cycle_interval_s, &g_config.display.boot_show);

    printf("[CONFIG] Migration done (%d digits, %d charsets)\n",
           g_config.num_digits, g_config.num_charsets);
}

/**
 * @brief Migrates a version 4 flash config into g_config (version 5).
 *
 * Only the animation section grew; everything else is copied verbatim.
 */
static void migrate_config_v4(const SystemConfigV4* old_cfg) {
    printf("[CONFIG] Migrating config v4 -> v%d...\n", CONFIG_VERSION);

    g_config.set_defaults();

    g_config.wifi = old_cfg->wifi;
    g_config.protocols = old_cfg->protocols;
    g_config.display.clock_24h = old_cfg->display.clock_24h;
    g_config.display.timezone_offset = old_cfg->display.timezone_offset;
    migrate_show_v4(&old_cfg->display.boot_show, &g_config.display.boot_show);
    g_config.motion = old_cfg->motion;
    migrate_animation_v2(&old_cfg->animation);
    g_config.shift_regs = old_cfg->shift_regs;

    g_config.num_charsets = (old_cfg->num_charsets >= 1 && old_cfg->num_charsets <= MAX_CHARSETS)
                            ? old_cfg->num_charsets : 1;
    memcpy(g_config.charsets, old_cfg->charsets, sizeof(g_config.charsets));

    g_config.num_digits = (old_cfg->num_digits <= MAX_DIGITS) ? old_cfg->num_digits : MAX_DIGITS;
    memcpy(g_config.digits, old_cfg->digits, sizeof(g_config.digits));

    memcpy(g_config.coil_sequence, old_cfg->coil_sequence, sizeof(g_config.coil_sequence));
    g_config.coil_phases = old_cfg->coil_phases;

    printf("[CONFIG] Migration done (%d digits, %d charsets)\n",
           g_config.num_digits, g_config.num_charsets);
}

/**
 * @brief Migrates a version 5 flash config into g_config (version 6).
 *
 * v6 only appended fields to SystemConfig, so the entire v5 config is a
 * byte-identical prefix — copy it over defaults and the appended fields
 * (motor guard, quiet hours, scheduler, ...) keep their default values.
 */
static void migrate_config_v5(const void* flash_cfg) {
    printf("[CONFIG] Migrating config v5 -> v%d...\n", CONFIG_VERSION);

    g_config.set_defaults();
    memcpy(&g_config, flash_cfg, offsetof(SystemConfig, motor_guard));

    printf("[CONFIG] Migration done (%d digits, %d charsets)\n",
           g_config.num_digits, g_config.num_charsets);
}

// ============================================================================
// --- FLASH OPERATIONS ---
// ============================================================================

static bool flash_save_config();

/**
 * @brief Loads configuration from flash memory to RAM.
 *
 * Checks magic number and version; migrates known older versions.
 * If invalid, leaves g_config unchanged (caller should use set_defaults).
 *
 * @return true if config was successfully loaded (or migrated) and is valid
 */
static bool flash_load_config() {
    const SystemConfig* flash_config = (const SystemConfig*)CONFIG_FLASH_ADDR;

    if (flash_config->magic != CONFIG_MAGIC) {
        printf("[CONFIG] Flash does not contain valid config (magic=0x%08X)\n",
               flash_config->magic);
        return false;
    }

    if (flash_config->version == 2) {
        migrate_config_v2((const SystemConfigV2*)CONFIG_FLASH_ADDR);
        flash_save_config(); // persist as v5 so migration runs only once
        return true;
    }

    if (flash_config->version == 3) {
        migrate_config_v3((const SystemConfigV3*)CONFIG_FLASH_ADDR);
        flash_save_config(); // persist as v5 so migration runs only once
        return true;
    }

    if (flash_config->version == 4) {
        migrate_config_v4((const SystemConfigV4*)CONFIG_FLASH_ADDR);
        flash_save_config(); // persist as v6 so migration runs only once
        return true;
    }

    if (flash_config->version == 5) {
        migrate_config_v5((const void*)CONFIG_FLASH_ADDR);
        flash_save_config(); // persist as v6 so migration runs only once
        return true;
    }

    if (flash_config->version != CONFIG_VERSION) {
        printf("[CONFIG] Unsupported config version: %d\n", flash_config->version);
        return false;
    }

    // Basic integrity check — number of digits must be reasonable
    if (flash_config->num_digits > MAX_DIGITS) {
        printf("[CONFIG] Invalid number of digits: %d\n", flash_config->num_digits);
        return false;
    }

    // Copy from flash (XIP) to RAM
    memcpy(&g_config, flash_config, sizeof(SystemConfig));

    // Sanity: at least one charset must exist
    if (g_config.num_charsets == 0 || g_config.num_charsets > MAX_CHARSETS) {
        g_config.charsets[0].set_defaults();
        g_config.num_charsets = 1;
    }

    printf("[CONFIG] Config loaded from flash (%d digits, %d charsets)\n",
           g_config.num_digits, g_config.num_charsets);
    return true;
}

/**
 * @brief Writes RAM configuration to flash memory.
 *
 * @warning Temporarily disables interrupts! Do not call from ISR or time-critical code.
 *
 * @return true if write was successful
 */
static bool flash_save_config() {
    printf("[CONFIG] Saving config to flash...\n");

    // Ensure magic and version are correct
    g_config.magic = CONFIG_MAGIC;
    g_config.version = CONFIG_VERSION;

    // Disable interrupts — flash operations are not safe while running code from flash
    uint32_t irq_status = save_and_disable_interrupts();

    // Erase sector (4 KB)
    flash_range_erase(CONFIG_FLASH_OFFSET, CONFIG_FLASH_SECTOR_SIZE);

    // Write data — flash_range_program requires alignment to 256 B pages
    // Round size up to multiple of 256
    uint32_t write_size = (sizeof(SystemConfig) + 255) & ~255;
    // Buffer must be aligned and large enough
    static uint8_t write_buf[CONFIG_FLASH_SECTOR_SIZE] __attribute__((aligned(4)));
    memset(write_buf, 0xFF, sizeof(write_buf)); // 0xFF = default flash state
    memcpy(write_buf, &g_config, sizeof(SystemConfig));

    flash_range_program(CONFIG_FLASH_OFFSET, write_buf, write_size);

    // Restore interrupts
    restore_interrupts(irq_status);

    printf("[CONFIG] Config saved (%d bytes)\n", (int)sizeof(SystemConfig));
    return true;
}

// ============================================================================
// --- JSON SERIALIZATION (LIGHTWEIGHT) ---
// ============================================================================

/**
 * @brief Helper function — appends formatted text to buffer.
 *
 * Safely writes to buffer with overflow check.
 *
 * @param buf     Current position in buffer
 * @param remain  Remaining space in buffer
 * @param fmt     Format string (printf style)
 * @return        Number of written characters
 */
static int json_append(char* buf, int remain, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

static int json_append(char* buf, int remain, const char* fmt, ...) {
    if (remain <= 0) return 0;
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(buf, remain, fmt, args);
    va_end(args);
    return (written > 0 && written < remain) ? written : 0;
}

/**
 * @brief Escapes string for JSON output.
 *
 * Replaces special characters (quotes, backslashes, control chars).
 */
static int json_escape_string(char* buf, int remain, const char* str) {
    int pos = 0;
    for (int i = 0; str[i] && pos < remain - 1; i++) {
        unsigned char c = (unsigned char)str[i]; // unsigned: UTF-8 bytes ≥ 0x80 must pass through
        if (c == '"' || c == '\\') {
            if (pos + 2 >= remain) break;
            buf[pos++] = '\\';
            buf[pos++] = (char)c;
        } else if (c < 0x20) {
            // Control char — skip
        } else {
            buf[pos++] = (char)c;
        }
    }
    buf[pos] = '\0';
    return pos;
}

// JSON key lookups (json_find_*) come from util/json_mini.h — shared with
// the show request parser used by HTTP/UDP/MQTT.

// ============================================================================
// --- CONFIG MANAGER API — IMPLEMENTATION ---
// ============================================================================

void config_manager_init() {
    printf("[CONFIG] Initializing config manager...\n");

    if (!flash_load_config()) {
        printf("[CONFIG] Using default configuration\n");
        g_config.set_defaults();
        flash_save_config();
    }

    // Normalize coil sequence to the configured step mode. This also repairs
    // a corrupted sequence loaded from flash.
    config_apply_step_mode(&g_config);
}

SystemConfig* config_manager_get() {
    return &g_config;
}

bool config_manager_save() {
    return flash_save_config();
}

void config_manager_reset_defaults() {
    printf("[CONFIG] Restoring factory defaults...\n");
    g_config.set_defaults();
    config_apply_step_mode(&g_config);
    flash_save_config();
}

void config_apply_step_mode(SystemConfig* cfg) {
    // Coil sequences for 28BYJ-48.
    // Physical coil order around stator: 1 → 3 → 2 → 4
    // Wiring: bit0→coil4, bit1→coil2, bit2→coil3, bit3→coil1
    if (cfg->motion.motor_step_mode == 1) {
        // Half step (8 phases)
        cfg->coil_phases = 8;
        cfg->coil_sequence[0] = 0b0011; // coils 4+2 (between 2-4)
        cfg->coil_sequence[1] = 0b0001; // coil 4
        cfg->coil_sequence[2] = 0b1001; // coils 4+1 (between 4-1)
        cfg->coil_sequence[3] = 0b1000; // coil 1
        cfg->coil_sequence[4] = 0b1100; // coils 3+1 (between 1-3)
        cfg->coil_sequence[5] = 0b0100; // coil 3
        cfg->coil_sequence[6] = 0b0110; // coils 2+3 (between 3-2)
        cfg->coil_sequence[7] = 0b0010; // coil 2
    } else {
        // Full step (4 phases, two-phase-on)
        cfg->coil_phases = 4;
        cfg->coil_sequence[0] = 0b0011; // coils 4+2
        cfg->coil_sequence[1] = 0b1001; // coils 4+1
        cfg->coil_sequence[2] = 0b1100; // coils 3+1
        cfg->coil_sequence[3] = 0b0110; // coils 2+3
        // Unused upper phases cleared so a stale phase_index can never
        // energize an undefined pattern
        cfg->coil_sequence[4] = 0;
        cfg->coil_sequence[5] = 0;
        cfg->coil_sequence[6] = 0;
        cfg->coil_sequence[7] = 0;
    }
}

int config_manager_to_json(char* buffer, int buf_len) {
    int pos = 0;
    // Must hold a fully escaped charset string (2 × CHARSET_MAX_BYTES)
    char escaped[2 * CHARSET_MAX_BYTES];

    pos += json_append(buffer + pos, buf_len - pos, "{");

    // --- WiFi ---
    json_escape_string(escaped, sizeof(escaped), g_config.wifi.ssid);
    pos += json_append(buffer + pos, buf_len - pos, "\"wifi_ssid\":\"%s\",", escaped);
    json_escape_string(escaped, sizeof(escaped), g_config.wifi.password);
    pos += json_append(buffer + pos, buf_len - pos, "\"wifi_password\":\"%s\",", escaped);
    pos += json_append(buffer + pos, buf_len - pos, "\"wifi_ap_mode\":%s,",
                       g_config.wifi.ap_mode ? "true" : "false");
    json_escape_string(escaped, sizeof(escaped), g_config.wifi.ap_ssid);
    pos += json_append(buffer + pos, buf_len - pos, "\"wifi_ap_ssid\":\"%s\",", escaped);
    json_escape_string(escaped, sizeof(escaped), g_config.wifi.ap_password);
    pos += json_append(buffer + pos, buf_len - pos, "\"wifi_ap_password\":\"%s\",", escaped);

    // --- Protocols ---
    pos += json_append(buffer + pos, buf_len - pos, "\"http_enabled\":%s,",
                       g_config.protocols.http_enabled ? "true" : "false");
    pos += json_append(buffer + pos, buf_len - pos, "\"http_port\":%d,",
                       g_config.protocols.http_port);
    pos += json_append(buffer + pos, buf_len - pos, "\"udp_enabled\":%s,",
                       g_config.protocols.udp_enabled ? "true" : "false");
    pos += json_append(buffer + pos, buf_len - pos, "\"udp_port\":%d,",
                       g_config.protocols.udp_port);
    pos += json_append(buffer + pos, buf_len - pos, "\"mqtt_enabled\":%s,",
                       g_config.protocols.mqtt_enabled ? "true" : "false");
    json_escape_string(escaped, sizeof(escaped), g_config.protocols.mqtt_broker);
    pos += json_append(buffer + pos, buf_len - pos, "\"mqtt_broker\":\"%s\",", escaped);
    pos += json_append(buffer + pos, buf_len - pos, "\"mqtt_port\":%d,",
                       g_config.protocols.mqtt_port);
    json_escape_string(escaped, sizeof(escaped), g_config.protocols.mqtt_topic_sub);
    pos += json_append(buffer + pos, buf_len - pos, "\"mqtt_topic_sub\":\"%s\",", escaped);
    json_escape_string(escaped, sizeof(escaped), g_config.protocols.mqtt_topic_pub);
    pos += json_append(buffer + pos, buf_len - pos, "\"mqtt_topic_pub\":\"%s\",", escaped);
    json_escape_string(escaped, sizeof(escaped), g_config.protocols.mqtt_user);
    pos += json_append(buffer + pos, buf_len - pos, "\"mqtt_user\":\"%s\",", escaped);
    json_escape_string(escaped, sizeof(escaped), g_config.protocols.mqtt_password);
    pos += json_append(buffer + pos, buf_len - pos, "\"mqtt_password\":\"%s\",", escaped);
    json_escape_string(escaped, sizeof(escaped), g_config.protocols.mqtt_client_id);
    pos += json_append(buffer + pos, buf_len - pos, "\"mqtt_client_id\":\"%s\",", escaped);

    // --- Display (clock settings + boot show, flat keys) ---
    pos += json_append(buffer + pos, buf_len - pos, "\"clock_24h\":%s,",
                       g_config.display.clock_24h ? "true" : "false");
    pos += json_append(buffer + pos, buf_len - pos, "\"timezone_offset\":%d,",
                       g_config.display.timezone_offset);
    pos += json_append(buffer + pos, buf_len - pos, "\"boot_screens\":%d,",
                       g_config.display.boot_show.num_screens);
    for (int i = 0; i < g_config.display.boot_show.num_screens; i++) {
        const ShowScreen& s = g_config.display.boot_show.screens[i];
        pos += json_append(buffer + pos, buf_len - pos, "\"boot_s%d_type\":%d,", i, (int)s.type);
        json_escape_string(escaped, sizeof(escaped), s.text);
        pos += json_append(buffer + pos, buf_len - pos, "\"boot_s%d_text\":\"%s\",", i, escaped);
        pos += json_append(buffer + pos, buf_len - pos, "\"boot_s%d_dur\":%d,", i, s.duration_s);
        pos += json_append(buffer + pos, buf_len - pos, "\"boot_s%d_anim\":%d,", i, s.anim_mode);
        pos += json_append(buffer + pos, buf_len - pos, "\"boot_s%d_cdend\":%d,", i, s.countdown_end);
        pos += json_append(buffer + pos, buf_len - pos, "\"boot_s%d_target\":%u,", i,
                           (unsigned)s.target_epoch);
    }

    // --- Motion ---
    pos += json_append(buffer + pos, buf_len - pos, "\"max_speed\":%.1f,", g_config.motion.max_speed);
    pos += json_append(buffer + pos, buf_len - pos, "\"calibration_speed\":%.1f,", g_config.motion.calibration_speed);
    pos += json_append(buffer + pos, buf_len - pos, "\"acceleration\":%.1f,", g_config.motion.acceleration);
    pos += json_append(buffer + pos, buf_len - pos, "\"deceleration\":%.1f,", g_config.motion.deceleration);
    pos += json_append(buffer + pos, buf_len - pos, "\"sleep_delay_ms\":%d,",
                       g_config.motion.sleep_delay_ms);
    pos += json_append(buffer + pos, buf_len - pos, "\"motor_step_mode\":%d,",
                       g_config.motion.motor_step_mode);

    // --- Animation ---
    pos += json_append(buffer + pos, buf_len - pos, "\"animation_mode\":%d,",
                       (int)g_config.animation.mode);
    pos += json_append(buffer + pos, buf_len - pos, "\"sequential_delay_ms\":%d,",
                       g_config.animation.sequential_delay_ms);
    pos += json_append(buffer + pos, buf_len - pos, "\"random_delay_max_ms\":%d,",
                       g_config.animation.random_delay_max_ms);
    pos += json_append(buffer + pos, buf_len - pos, "\"suspense_pause_ms\":%d,",
                       g_config.animation.suspense_pause_ms);
    pos += json_append(buffer + pos, buf_len - pos, "\"idle_breathe_s\":%d,",
                       g_config.animation.idle_breathe_s);

    // --- Motor guard ---
    pos += json_append(buffer + pos, buf_len - pos, "\"max_active_motors\":%d,",
                       g_config.motor_guard.max_active_motors);
    pos += json_append(buffer + pos, buf_len - pos, "\"max_run_s\":%d,",
                       g_config.motor_guard.max_run_s);
    pos += json_append(buffer + pos, buf_len - pos, "\"cooldown_s\":%d,",
                       g_config.motor_guard.cooldown_s);

    // --- Quiet hours ---
    pos += json_append(buffer + pos, buf_len - pos, "\"quiet_start_min\":%d,",
                       g_config.quiet.start_min);
    pos += json_append(buffer + pos, buf_len - pos, "\"quiet_end_min\":%d,",
                       g_config.quiet.end_min);

    // --- Scheduler ---
    for (int i = 0; i < MAX_SCHED_ENTRIES; i++) {
        const SchedEntry& e = g_config.scheduler.entries[i];
        pos += json_append(buffer + pos, buf_len - pos,
                           "\"sched_%d_en\":%d,\"sched_%d_days\":%d,"
                           "\"sched_%d_hh\":%d,\"sched_%d_mm\":%d,",
                           i, e.enabled, i, e.days_mask, i, e.hour, i, e.minute);
        json_escape_string(escaped, sizeof(escaped), e.cmd);
        pos += json_append(buffer + pos, buf_len - pos, "\"sched_%d_cmd\":\"%s\",", i, escaped);
    }

    // --- Network extras ---
    pos += json_append(buffer + pos, buf_len - pos, "\"ha_discovery\":%s,",
                       g_config.ha_discovery ? "true" : "false");
    pos += json_append(buffer + pos, buf_len - pos, "\"wifi_power_save\":%d,",
                       g_config.wifi_power_save);
    json_escape_string(escaped, sizeof(escaped), g_config.ui_password);
    pos += json_append(buffer + pos, buf_len - pos, "\"ui_password\":\"%s\",", escaped);

    // --- Shift Registers (SPI) ---
    pos += json_append(buffer + pos, buf_len - pos, "\"spi_speed_hz\":%d,", (int)g_config.shift_regs.spi_speed_hz);
    pos += json_append(buffer + pos, buf_len - pos, "\"full_duplex\":%s,",
                       g_config.shift_regs.full_duplex ? "true" : "false");

    // --- Coil sequence ---
    pos += json_append(buffer + pos, buf_len - pos, "\"coil_phases\":%d,", g_config.coil_phases);
    pos += json_append(buffer + pos, buf_len - pos, "\"coil_sequence\":[");
    for (int i = 0; i < g_config.coil_phases; i++) {
        pos += json_append(buffer + pos, buf_len - pos, "%s%d",
                           i > 0 ? "," : "", g_config.coil_sequence[i]);
    }
    pos += json_append(buffer + pos, buf_len - pos, "],");

    // --- Character sets ---
    pos += json_append(buffer + pos, buf_len - pos, "\"num_charsets\":%d,", g_config.num_charsets);
    pos += json_append(buffer + pos, buf_len - pos, "\"charsets\":[");
    for (int i = 0; i < g_config.num_charsets; i++) {
        CharsetConfig& cs = g_config.charsets[i];
        pos += json_append(buffer + pos, buf_len - pos, "%s{\"name\":\"", i > 0 ? "," : "");
        json_escape_string(escaped, sizeof(escaped), cs.name);
        pos += json_append(buffer + pos, buf_len - pos, "%s\",\"chars\":\"", escaped);
        json_escape_string(escaped, sizeof(escaped), cs.chars);
        pos += json_append(buffer + pos, buf_len - pos, "%s\"}", escaped);
    }
    pos += json_append(buffer + pos, buf_len - pos, "],");

    // --- Digits ---
    pos += json_append(buffer + pos, buf_len - pos, "\"num_digits\":%d,", g_config.num_digits);
    pos += json_append(buffer + pos, buf_len - pos, "\"digits\":[");
    for (int i = 0; i < g_config.num_digits; i++) {
        DigitConfig& d = g_config.digits[i];
        pos += json_append(buffer + pos, buf_len - pos,
            "%s{\"magnet_offset\":%d,\"steps_per_rev\":%d,\"charset\":%d}",
            i > 0 ? "," : "",
            d.magnet_offset, d.steps_per_rev, d.charset_id);
    }
    pos += json_append(buffer + pos, buf_len - pos, "]");

    pos += json_append(buffer + pos, buf_len - pos, "}");
    return pos;
}

/** Clamps a float to a range — motion parameters must stay positive,
 *  otherwise step-interval math divides by zero. */
static float clamp_float(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

bool config_manager_from_json(const char* json, int json_len) {
    int int_val;
    float float_val;
    bool bool_val;
    char str_val[128];

    // --- WiFi ---
    if (json_find_string(json, json_len, "wifi_ssid", str_val, sizeof(str_val)))
        strncpy(g_config.wifi.ssid, str_val, sizeof(g_config.wifi.ssid) - 1);
    if (json_find_string(json, json_len, "wifi_password", str_val, sizeof(str_val)))
        strncpy(g_config.wifi.password, str_val, sizeof(g_config.wifi.password) - 1);
    if (json_find_bool(json, json_len, "wifi_ap_mode", &bool_val))
        g_config.wifi.ap_mode = bool_val;
    if (json_find_string(json, json_len, "wifi_ap_ssid", str_val, sizeof(str_val)))
        strncpy(g_config.wifi.ap_ssid, str_val, sizeof(g_config.wifi.ap_ssid) - 1);
    if (json_find_string(json, json_len, "wifi_ap_password", str_val, sizeof(str_val)))
        strncpy(g_config.wifi.ap_password, str_val, sizeof(g_config.wifi.ap_password) - 1);

    // --- Protocols ---
    if (json_find_bool(json, json_len, "http_enabled", &bool_val))
        g_config.protocols.http_enabled = bool_val;
    if (json_find_int(json, json_len, "http_port", &int_val))
        g_config.protocols.http_port = (uint16_t)int_val;
    if (json_find_bool(json, json_len, "udp_enabled", &bool_val))
        g_config.protocols.udp_enabled = bool_val;
    if (json_find_int(json, json_len, "udp_port", &int_val))
        g_config.protocols.udp_port = (uint16_t)int_val;
    if (json_find_bool(json, json_len, "mqtt_enabled", &bool_val))
        g_config.protocols.mqtt_enabled = bool_val;
    if (json_find_string(json, json_len, "mqtt_broker", str_val, sizeof(str_val)))
        strncpy(g_config.protocols.mqtt_broker, str_val, sizeof(g_config.protocols.mqtt_broker) - 1);
    if (json_find_int(json, json_len, "mqtt_port", &int_val))
        g_config.protocols.mqtt_port = (uint16_t)int_val;
    if (json_find_string(json, json_len, "mqtt_topic_sub", str_val, sizeof(str_val)))
        strncpy(g_config.protocols.mqtt_topic_sub, str_val, sizeof(g_config.protocols.mqtt_topic_sub) - 1);
    if (json_find_string(json, json_len, "mqtt_topic_pub", str_val, sizeof(str_val)))
        strncpy(g_config.protocols.mqtt_topic_pub, str_val, sizeof(g_config.protocols.mqtt_topic_pub) - 1);
    if (json_find_string(json, json_len, "mqtt_user", str_val, sizeof(str_val)))
        strncpy(g_config.protocols.mqtt_user, str_val, sizeof(g_config.protocols.mqtt_user) - 1);
    if (json_find_string(json, json_len, "mqtt_password", str_val, sizeof(str_val)))
        strncpy(g_config.protocols.mqtt_password, str_val, sizeof(g_config.protocols.mqtt_password) - 1);
    if (json_find_string(json, json_len, "mqtt_client_id", str_val, sizeof(str_val)))
        strncpy(g_config.protocols.mqtt_client_id, str_val, sizeof(g_config.protocols.mqtt_client_id) - 1);

    // --- Display (clock settings + boot show, flat keys) ---
    if (json_find_bool(json, json_len, "clock_24h", &bool_val))
        g_config.display.clock_24h = bool_val;
    if (json_find_int(json, json_len, "timezone_offset", &int_val))
        g_config.display.timezone_offset = (int8_t)int_val;

    if (json_find_int(json, json_len, "boot_screens", &int_val)) {
        Show* bs = &g_config.display.boot_show;
        bs->num_screens = (uint8_t)clamp_int(int_val, 1, MAX_SHOW_SCREENS);
        for (int i = 0; i < bs->num_screens; i++) {
            ShowScreen* s = &bs->screens[i];
            char key[32];
            uint32_t u32_val;

            snprintf(key, sizeof(key), "boot_s%d_type", i);
            if (json_find_int(json, json_len, key, &int_val))
                s->type = (ScreenType)clamp_int(int_val, 0, SCREEN_TYPE_MAX);

            snprintf(key, sizeof(key), "boot_s%d_text", i);
            if (json_find_string(json, json_len, key, str_val, sizeof(str_val))) {
                strncpy(s->text, str_val, sizeof(s->text) - 1);
                s->text[sizeof(s->text) - 1] = '\0';
            }

            snprintf(key, sizeof(key), "boot_s%d_dur", i);
            if (json_find_int(json, json_len, key, &int_val))
                s->duration_s = (uint16_t)clamp_int(int_val, 0, 65535);

            snprintf(key, sizeof(key), "boot_s%d_anim", i);
            if (json_find_int(json, json_len, key, &int_val))
                s->anim_mode = (int8_t)clamp_int(int_val, -1, ANIM_MODE_MAX);

            snprintf(key, sizeof(key), "boot_s%d_cdend", i);
            if (json_find_int(json, json_len, key, &int_val))
                s->countdown_end = (uint8_t)clamp_int(int_val, 0, CDEND_NEGATIVE);

            snprintf(key, sizeof(key), "boot_s%d_target", i);
            if (json_find_u32(json, json_len, key, &u32_val))
                s->target_epoch = u32_val;
        }
    }

    // --- Motion ---
    if (json_find_float(json, json_len, "max_speed", &float_val))
        g_config.motion.max_speed = clamp_float(float_val, 1.0f, 10000.0f);
    if (json_find_float(json, json_len, "calibration_speed", &float_val))
        g_config.motion.calibration_speed = clamp_float(float_val, 1.0f, 5000.0f);
    if (json_find_float(json, json_len, "acceleration", &float_val))
        g_config.motion.acceleration = clamp_float(float_val, 1.0f, 100000.0f);
    if (json_find_float(json, json_len, "deceleration", &float_val))
        g_config.motion.deceleration = clamp_float(float_val, 1.0f, 100000.0f);
    if (json_find_int(json, json_len, "sleep_delay_ms", &int_val))
        g_config.motion.sleep_delay_ms = (uint16_t)clamp_int(int_val, 0, 65535);
    if (json_find_int(json, json_len, "motor_step_mode", &int_val))
        g_config.motion.motor_step_mode = (int_val == 1) ? 1 : 0;

    // --- Animation ---
    if (json_find_int(json, json_len, "animation_mode", &int_val))
        g_config.animation.mode = (AnimationMode)clamp_int(int_val, 0, ANIM_MODE_MAX);
    if (json_find_int(json, json_len, "sequential_delay_ms", &int_val))
        g_config.animation.sequential_delay_ms = (uint16_t)int_val;
    if (json_find_int(json, json_len, "random_delay_max_ms", &int_val))
        g_config.animation.random_delay_max_ms = (uint16_t)int_val;
    if (json_find_int(json, json_len, "suspense_pause_ms", &int_val))
        g_config.animation.suspense_pause_ms = (uint16_t)clamp_int(int_val, 0, 10000);
    if (json_find_int(json, json_len, "idle_breathe_s", &int_val))
        g_config.animation.idle_breathe_s = (uint16_t)clamp_int(int_val, 0, 65535);

    // --- Motor guard ---
    if (json_find_int(json, json_len, "max_active_motors", &int_val))
        g_config.motor_guard.max_active_motors = (uint8_t)clamp_int(int_val, 0, MAX_DIGITS);
    if (json_find_int(json, json_len, "max_run_s", &int_val))
        g_config.motor_guard.max_run_s = (uint16_t)clamp_int(int_val, 0, 3600);
    if (json_find_int(json, json_len, "cooldown_s", &int_val))
        g_config.motor_guard.cooldown_s = (uint16_t)clamp_int(int_val, 1, 3600);

    // --- Quiet hours ---
    if (json_find_int(json, json_len, "quiet_start_min", &int_val))
        g_config.quiet.start_min = (uint16_t)clamp_int(int_val, 0, 1439);
    if (json_find_int(json, json_len, "quiet_end_min", &int_val))
        g_config.quiet.end_min = (uint16_t)clamp_int(int_val, 0, 1439);

    // --- Scheduler ---
    for (int i = 0; i < MAX_SCHED_ENTRIES; i++) {
        SchedEntry* e = &g_config.scheduler.entries[i];
        char key[24];

        snprintf(key, sizeof(key), "sched_%d_en", i);
        if (json_find_int(json, json_len, key, &int_val))
            e->enabled = (int_val != 0) ? 1 : 0;

        snprintf(key, sizeof(key), "sched_%d_days", i);
        if (json_find_int(json, json_len, key, &int_val))
            e->days_mask = (uint8_t)clamp_int(int_val, 0, 0x7F);

        snprintf(key, sizeof(key), "sched_%d_hh", i);
        if (json_find_int(json, json_len, key, &int_val))
            e->hour = (uint8_t)clamp_int(int_val, 0, 23);

        snprintf(key, sizeof(key), "sched_%d_mm", i);
        if (json_find_int(json, json_len, key, &int_val))
            e->minute = (uint8_t)clamp_int(int_val, 0, 59);

        snprintf(key, sizeof(key), "sched_%d_cmd", i);
        if (json_find_string(json, json_len, key, str_val, sizeof(str_val))) {
            strncpy(e->cmd, str_val, sizeof(e->cmd) - 1);
            e->cmd[sizeof(e->cmd) - 1] = '\0';
        }
    }

    // --- Network extras ---
    if (json_find_bool(json, json_len, "ha_discovery", &bool_val))
        g_config.ha_discovery = bool_val;
    if (json_find_int(json, json_len, "wifi_power_save", &int_val))
        g_config.wifi_power_save = (uint8_t)clamp_int(int_val, 0, 2);
    if (json_find_string(json, json_len, "ui_password", str_val, sizeof(str_val))) {
        strncpy(g_config.ui_password, str_val, sizeof(g_config.ui_password) - 1);
        g_config.ui_password[sizeof(g_config.ui_password) - 1] = '\0';
    }

    // --- Shift Registers (SPI) ---
    if (json_find_int(json, json_len, "spi_speed_hz", &int_val))
        g_config.shift_regs.spi_speed_hz = (uint32_t)int_val;
    if (json_find_bool(json, json_len, "full_duplex", &bool_val))
        g_config.shift_regs.full_duplex = bool_val;

    // --- Character sets (flat format: charset_X_key) ---
    if (json_find_int(json, json_len, "num_charsets", &int_val))
        g_config.num_charsets = (uint8_t)clamp_int(int_val, 1, MAX_CHARSETS);

    for (int i = 0; i < MAX_CHARSETS; i++) {
        char key[64];
        char cs_val[CHARSET_MAX_BYTES];

        snprintf(key, sizeof(key), "charset_%d_name", i);
        if (json_find_string(json, json_len, key, cs_val, CHARSET_NAME_LEN)) {
            strncpy(g_config.charsets[i].name, cs_val, CHARSET_NAME_LEN - 1);
            g_config.charsets[i].name[CHARSET_NAME_LEN - 1] = '\0';
        }

        snprintf(key, sizeof(key), "charset_%d_chars", i);
        if (json_find_string(json, json_len, key, cs_val, sizeof(cs_val)) && cs_val[0] != '\0') {
            // Empty charsets are rejected — flap count would become 0
            strncpy(g_config.charsets[i].chars, cs_val, CHARSET_MAX_BYTES - 1);
            g_config.charsets[i].chars[CHARSET_MAX_BYTES - 1] = '\0';
        }
    }

    // --- num_digits ---
    if (json_find_int(json, json_len, "num_digits", &int_val))
        g_config.num_digits = (uint8_t)clamp_int(int_val, 0, MAX_DIGITS);

    // --- Digits configuration (flat format: digit_X_key) ---
    for (int i = 0; i < MAX_DIGITS; i++) {
        char key[64];

        snprintf(key, sizeof(key), "digit_%d_magnet_offset", i);
        if (json_find_int(json, json_len, key, &int_val)) g_config.digits[i].magnet_offset = (int16_t)int_val;

        // steps_per_rev is a divisor in the motion code —
        // zero would hardfault, so clamp to at least 1
        snprintf(key, sizeof(key), "digit_%d_steps_per_rev", i);
        if (json_find_int(json, json_len, key, &int_val)) g_config.digits[i].steps_per_rev = (uint16_t)clamp_int(int_val, 1, 32767);

        snprintf(key, sizeof(key), "digit_%d_charset", i);
        if (json_find_int(json, json_len, key, &int_val)) g_config.digits[i].charset_id = (uint8_t)clamp_int(int_val, 0, MAX_CHARSETS - 1);
    }

    // Keep coil sequence consistent with (possibly changed) step mode
    config_apply_step_mode(&g_config);

    return true;
}
