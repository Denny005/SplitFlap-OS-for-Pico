/**
 * @file config_manager.h
 * @brief Configuration manager for the Split-Flap display system.
 *
 * This module provides centralized runtime configuration for the entire system.
 * The configuration is stored in structs that can be serialized to JSON
 * and persistently stored in the Raspberry Pi Pico 2 W flash memory.
 *
 * Main responsibilities:
 * - Definition of all config structs (digits, motion, animation, network, ...)
 * - Loading config from flash memory on boot
 * - Saving modified config to flash memory
 * - Providing default (factory) values
 * - Serialization/deserialization to/from JSON
 *
 * The configuration is stored in the last 4 KB flash sector to avoid
 * collision with program code.
 *
 * @note Pico flash memory has a limited write endurance (~100,000 cycles).
 *       Save only when configuration actually changes.
 */

#ifndef CONFIG_MANAGER_H
#define CONFIG_MANAGER_H

#include <cstdint>
#include <cstring>

// ============================================================================
// --- SYSTEM LIMITS ---
// ============================================================================

/** Maximum number of digits supported by the system */
#define MAX_DIGITS              16

/** Maximum number of character sets */
#define MAX_CHARSETS            8

/** Maximum length of a charset name (including terminator) */
#define CHARSET_NAME_LEN        24

/** Maximum UTF-8 bytes of a charset string (including terminator).
 *  One flap = one Unicode code point (1-4 bytes), so e.g. 45 emoji flaps
 *  still fit. */
#define CHARSET_MAX_BYTES       192

/** Maximum bytes of display/weather text (including terminator).
 *  16 digits × 4-byte UTF-8 code points fits. */
#define MAX_TEXT_LEN            72

/** Maximum number of coil sequence phases (8 = half step) */
#define MAX_COIL_PHASES         8

/** Flash sector size for configuration (4 KB) */
#define CONFIG_FLASH_SECTOR_SIZE 4096

/** Magic number to verify valid saved configuration */
#define CONFIG_MAGIC            0x53464C50  // "SFLP" — SplitFLaP

/** Configuration format version. Version 2 (per-digit charsets, num_flaps),
 *  version 3 (display modes, weather/cycle), version 4 (5 animation modes)
 *  and version 5 (no motor guard/scheduler/quiet hours) configs are
 *  migrated automatically on first boot. v6 only APPENDS fields to
 *  SystemConfig, so a v5 config is a byte-identical prefix. */
#define CONFIG_VERSION          6

/** Factory default character set — standard split-flap alphabet */
#define DEFAULT_CHARSET " ABCDEFGHIJKLMNOPQRSTUVWXYZ$&#0123456789:.-?!"

// ============================================================================
// --- CHARACTER SET CONFIGURATION ---
// ============================================================================

/**
 * @brief A named character set assignable to digits.
 *
 * Stored as a UTF-8 string — one Unicode code point per flap, so a flap
 * can be an ASCII letter, an emoji, or a color symbol (🟥, 🟦, …).
 * The number of flaps of a digit IS the number of code points in its
 * assigned charset (index 0 = flap at calibrated zero position).
 */
struct CharsetConfig {
    char name[CHARSET_NAME_LEN];    ///< Display name shown in the Web UI
    char chars[CHARSET_MAX_BYTES];  ///< UTF-8 string, one code point per flap

    /** Sets the factory default charset */
    void set_defaults() {
        strncpy(name, "Default", sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
        strncpy(chars, DEFAULT_CHARSET, sizeof(chars) - 1);
        chars[sizeof(chars) - 1] = '\0';
    }
};

// ============================================================================
// --- SINGLE DIGIT CONFIGURATION ---
// ============================================================================

/**
 * @brief Configuration for a single split-flap digit.
 *
 * Each digit has its own hall sensor, position in shift register,
 * mechanical parameters, and an assigned character set. Flap count is
 * derived from the charset, so digits with different drums can be mixed
 * on one display.
 */
struct DigitConfig {
    int16_t magnet_offset;          ///< Offset from magnet in steps (zero position calibration)
    uint16_t steps_per_rev;         ///< Number of steps per motor revolution (default: 2048 for 28BYJ-48)
    uint8_t charset_id;             ///< Index into SystemConfig::charsets

    /** Sets default values for the digit */
    void set_defaults() {
        magnet_offset = 50;
        steps_per_rev = 2048;
        charset_id = 0;
    }
};

// ============================================================================
// --- MOTION CONFIGURATION ---
// ============================================================================

/**
 * @brief Configuration of stepper motor motion profile.
 *
 * Defines parameters for smooth acceleration and deceleration.
 * Uses a kinematic trapezoidal profile:
 *   - Phase 1 (acceleration): motor accelerates from 0 to max_speed
 *   - Phase 2 (cruise): constant max_speed
 *   - Phase 3 (deceleration): motor decelerates from calibration_speed
 *
 * Speed is in steps per second, acceleration in steps/s².
 */
struct MotionConfig {
    float max_speed;        ///< Maximum speed [steps/s] (default: 500)
    float calibration_speed;///< Speed for slow calibration [steps/s] (default: 100)
    float acceleration;     ///< Acceleration [steps/s²] (default: 1000)
    float deceleration;     ///< Deceleration [steps/s²] (default: 1000)
    uint16_t sleep_delay_ms;///< Delay before disabling coils after reaching target [ms]
    uint8_t motor_step_mode;///< Motor step mode: 0 = Full Step, 1 = Half Step (default: 0)

    /** Sets default values */
    void set_defaults() {
        max_speed = 500.0f;
        calibration_speed = 100.0f;
        acceleration = 1000.0f;
        deceleration = 1000.0f;
        sleep_delay_ms = 100;
        motor_step_mode = 0;
    }
};

// ============================================================================
// --- ANIMATION CONFIGURATION ---
// ============================================================================

/**
 * @brief Transition animation modes for text updates.
 *
 * Defines how digits are coordinated when changing text.
 */
enum AnimationMode : uint8_t {
    ANIM_ALL_START_TOGETHER   = 0,  ///< All digits start moving simultaneously
    ANIM_ALL_FINISH_TOGETHER  = 1,  ///< All digits finish moving simultaneously
    ANIM_SAME_POSITION        = 2,  ///< All digits stay at the same relative position
    ANIM_SEQUENTIAL           = 3,  ///< Digits start sequentially (wave effect)
    ANIM_RANDOM_DELAY         = 4,  ///< Each digit has a random start delay
    ANIM_CENTER_OUT           = 5,  ///< Wave from the middle digit outward
    ANIM_CHECKERBOARD         = 6,  ///< Even digits start first, odd digits after a delay
    ANIM_EASED_WAVE           = 7,  ///< Wave whose stagger shrinks along the row (ease-out)
    ANIM_SHORTEST_FIRST       = 8,  ///< Digits with the least travel start first
    ANIM_SNAKE                = 9,  ///< Wave that alternates direction on every update
    ANIM_SLOT_MACHINE         = 10, ///< One extra revolution, digits lock in left to right
    ANIM_RANDOM_LOCKIN        = 11, ///< 0-2 random extra revolutions per digit
    ANIM_FULL_SWEEP           = 12, ///< Every digit does at least one full revolution
    ANIM_TYPEWRITER           = 13, ///< Digits settle one at a time, left to right
    ANIM_AIRPORT_DECODE       = 14, ///< Spin to random characters, then lock in left to right
    ANIM_SUSPENSE             = 15, ///< Stop one flap short, pause, then the final tick
    ANIM_ODOMETER             = 16, ///< Numeric texts count through intermediate values
    ANIM_BLANK_WIPE           = 17  ///< Wipe to blank, then wave the new text in
};

/** Highest valid AnimationMode value (for range validation) */
#define ANIM_MODE_MAX ANIM_BLANK_WIPE

/**
 * @brief Animation configuration.
 *
 * sequential_delay_ms is the stagger used by all wave-type modes
 * (Sequential, Center-Out, Checkerboard, Eased, Snake, Slot Machine,
 * Airport Decode, Blank Wipe) and the tick pause of Odometer.
 */
struct AnimationConfig {
    AnimationMode mode;             ///< Current animation mode
    uint16_t sequential_delay_ms;   ///< Stagger between digits for wave modes [ms]
    uint16_t random_delay_max_ms;   ///< Maximum random delay for ANIM_RANDOM_DELAY/LOCKIN [ms]
    uint16_t suspense_pause_ms;     ///< ANIM_SUSPENSE: pause before the final flap [ms]
    uint16_t idle_breathe_s;        ///< Spin a random digit after this many idle seconds; 0 = off

    /** Sets default values */
    void set_defaults() {
        mode = ANIM_ALL_START_TOGETHER;
        sequential_delay_ms = 100;
        random_delay_max_ms = 300;
        suspense_pause_ms = 400;
        idle_breathe_s = 0;
    }
};

// ============================================================================
// --- WIFI CONFIGURATION ---
// ============================================================================

/**
 * @brief WiFi connection configuration.
 *
 * Supports two modes:
 * - STA (Station): connect to an existing WiFi network
 * - AP (Access Point): own hotspot for initial setup
 *
 * If STA connection fails, it automatically falls back to AP.
 */
struct WiFiConfig {
    char ssid[33];          ///< WiFi SSID for STA mode
    char password[65];      ///< WiFi password for STA mode
    bool ap_mode;           ///< true = force AP mode, false = STA with auto-fallback
    char ap_ssid[33];       ///< SSID for AP mode
    char ap_password[65];   ///< Password for AP mode (empty = open network)

    /** Sets default values */
    void set_defaults() {
        memset(ssid, 0, sizeof(ssid));
        memset(password, 0, sizeof(password));
        ap_mode = true;  // AP mode on first boot
        strncpy(ap_ssid, "SplitFlap-Setup", sizeof(ap_ssid) - 1);
        memset(ap_password, 0, sizeof(ap_password));  // Open network
    }
};

// ============================================================================
// --- PROTOCOL CONFIGURATION ---
// ============================================================================

/**
 * @brief Communication protocols configuration.
 *
 * Each protocol (HTTP, UDP, MQTT) can be independently toggled
 * and its parameters configured.
 */
struct ProtocolConfig {
    // HTTP Server
    bool     http_enabled;          ///< Enable HTTP server
    uint16_t http_port;             ///< HTTP server port (default: 80)

    // UDP Server
    bool     udp_enabled;           ///< Enable UDP listener
    uint16_t udp_port;              ///< UDP listener port (default: 5000)

    // MQTT Client
    bool     mqtt_enabled;          ///< Enable MQTT client
    char     mqtt_broker[65];       ///< MQTT broker address
    uint16_t mqtt_port;             ///< MQTT broker port (default: 1883)
    char     mqtt_topic_sub[65];    ///< Topic for receiving commands
    char     mqtt_topic_pub[65];    ///< Topic for publishing status
    char     mqtt_user[33];         ///< MQTT username
    char     mqtt_password[65];     ///< MQTT password
    char     mqtt_client_id[33];    ///< MQTT client ID

    /** Sets default values */
    void set_defaults() {
        http_enabled = true;
        http_port = 80;

        udp_enabled = false;
        udp_port = 5000;

        mqtt_enabled = false;
        memset(mqtt_broker, 0, sizeof(mqtt_broker));
        mqtt_port = 1883;
        strncpy(mqtt_topic_sub, "splitflap/command", sizeof(mqtt_topic_sub) - 1);
        strncpy(mqtt_topic_pub, "splitflap/status", sizeof(mqtt_topic_pub) - 1);
        memset(mqtt_user, 0, sizeof(mqtt_user));
        memset(mqtt_password, 0, sizeof(mqtt_password));
        strncpy(mqtt_client_id, "splitflap-pico", sizeof(mqtt_client_id) - 1);
    }
};

// ============================================================================
// --- SHOWS & SCREENS ---
// ============================================================================

/** Maximum length of a show name (including terminator) */
#define MAX_SHOW_NAME           16

/** Maximum number of screens in one show */
#define MAX_SHOW_SCREENS        6

/** Maximum depth of the show stack */
#define MAX_SHOWS               8

/**
 * @brief Content types a screen can render.
 */
enum ScreenType : uint8_t {
    SCREEN_TEXT      = 0, ///< Static text
    SCREEN_CLOCK     = 1, ///< Current time (HH:MM / HH:MM:SS)
    SCREEN_DATE      = 2, ///< Current date (DD.MM. / DD.MM.YY)
    SCREEN_COUNTDOWN = 3, ///< Countdown to target_epoch ({d} {h} {m} {s} tokens)
    SCREEN_SCORE     = 4, ///< Scoreboard ({l} {r} tokens)
    SCREEN_STATUS    = 5, ///< System status (CALIBRATING / NO WIFI / READY / ...)
    SCREEN_TIMER     = 6  ///< Stopwatch — elapsed time since target_epoch
};

/** Highest valid ScreenType value (for range validation) */
#define SCREEN_TYPE_MAX SCREEN_TIMER

/**
 * @brief What a countdown screen does when it reaches zero.
 */
enum CountdownEnd : uint8_t {
    CDEND_STOP     = 0, ///< Countdown stops and keeps showing zero
    CDEND_DELETE   = 1, ///< The whole show is deleted (even while buried)
    CDEND_NEGATIVE = 2  ///< Counts past zero with a leading minus sign
};

/**
 * @brief How long a show stays on the stack.
 *
 * "Only once" is LIFETIME_ROTATIONS with rotations = 1.
 */
enum ShowLifetime : uint8_t {
    LIFETIME_PERMANENT = 0, ///< Until deleted by name or Clear
    LIFETIME_TIMED     = 1, ///< duration_s seconds from push (even while buried)
    LIFETIME_ROTATIONS = 2  ///< N full passes through the screens while active
};

/**
 * @brief One screen of a show.
 *
 * The dwell timer (duration_s) starts only after the entry animation has
 * completely finished (all digits settled).
 */
struct ShowScreen {
    uint32_t target_epoch;      ///< SCREEN_COUNTDOWN: target time (UTC epoch seconds)
    uint16_t duration_s;        ///< Dwell time after animation [s]; 0 = indefinitely
    ScreenType type;            ///< Content type
    int8_t anim_mode;           ///< -1 = global animation config, 0-17 = AnimationMode override
    uint8_t countdown_end;      ///< SCREEN_COUNTDOWN: behavior at zero (CountdownEnd)
    char text[MAX_TEXT_LEN];    ///< TEXT: content; COUNTDOWN/SCORE: format string ("" = default)

    void set_defaults() {
        target_epoch = 0;
        duration_s = 10;
        type = SCREEN_TEXT;
        anim_mode = -1;
        countdown_end = CDEND_STOP;
        memset(text, 0, sizeof(text));
    }
};

/**
 * @brief A named show — an ordered list of screens plus a lifetime.
 *
 * Shows live on a stack: the top show is displayed; when it expires
 * (time/rotations) or is deleted by name, the display reverts to the
 * show below it.
 */
struct Show {
    char name[MAX_SHOW_NAME];   ///< Unique name (re-pushing a name replaces it)
    uint32_t duration_s;        ///< LIFETIME_TIMED: lifetime in seconds
    uint16_t rotations;         ///< LIFETIME_ROTATIONS: number of passes
    ShowLifetime lifetime;      ///< Lifetime policy
    uint8_t num_screens;        ///< Number of valid entries in screens[]
    ShowScreen screens[MAX_SHOW_SCREENS];

    void set_defaults() {
        memset(name, 0, sizeof(name));
        duration_s = 0;
        rotations = 1;
        lifetime = LIFETIME_PERMANENT;
        num_screens = 0;
        for (int i = 0; i < MAX_SHOW_SCREENS; i++) screens[i].set_defaults();
    }
};

// ============================================================================
// --- DISPLAY CONFIGURATION ---
// ============================================================================

/**
 * @brief Display configuration: clock settings + the persisted boot show.
 *
 * The boot show is pushed as a permanent show at the bottom of the show
 * stack on startup — everything else is pushed on top of it at runtime
 * via HTTP/UDP/MQTT.
 */
struct DisplayConfig {
    bool clock_24h;             ///< true = 24h format, false = 12h (AM/PM)
    int8_t timezone_offset;     ///< Timezone offset from UTC [hours]
    Show boot_show;             ///< Permanent show shown after boot

    /** Sets default values */
    void set_defaults() {
        clock_24h = true;
        timezone_offset = 1;  // CET
        boot_show.set_defaults();
        strncpy(boot_show.name, "boot", sizeof(boot_show.name) - 1);
        boot_show.lifetime = LIFETIME_PERMANENT;
        boot_show.num_screens = 1;
        // Factory default: live system status (CALIBRATING / NO WIFI /
        // AP MODE / READY ...) until the user configures something else
        boot_show.screens[0].type = SCREEN_STATUS;
        boot_show.screens[0].duration_s = 0; // single screen — stay forever
    }
};

// ============================================================================
// --- SHIFT REGISTER CONFIGURATION ---
// ============================================================================

/**
 * @brief SPI configuration for shift registers.
 *
 * The new PCB uses a shared SPI bus with fixed pinout:
 *   GP2 (phys pin 4) — SPI Clock (SCK)  → both 74HC595 and 74HC165
 *   GP3 (phys pin 5) — SPI TX (MOSI)    → 74HC595 serial data in
 *   GP4 (phys pin 6) — SPI RX (MISO)    ← 74HC165 serial data out
 *   GP5 (phys pin 7) — Latch (RCLK/SH_LD) → both registers
 *   GP6 (phys pin 9) — Enable (active LOW, external pull-up)
 *
 * Number of registers is auto-calculated from num_digits:
 *   num_regs = ceil(num_digits / 2)
 *
 * Each PCB has 1× 74HC595 (2 steppers) + 1× 74HC165 (2 sensors).
 */
struct ShiftRegConfig {
    uint32_t spi_speed_hz;          ///< SPI clock speed in Hz (default: 1000000 = 1 MHz)
    bool     full_duplex;           ///< true = simultaneous read+write in single SPI transaction

    /** Sets default values */
    void set_defaults() {
        spi_speed_hz = 1000000;     // 1 MHz — safe default for 74HC series
        full_duplex = false;
    }
};

// ============================================================================
// --- MOTOR GUARD (thermal protection + power budget) ---
// ============================================================================

/**
 * @brief Protects the 28BYJ-48 motors (and the plastic flap hubs) from
 *        overheating, and the power supply from overload.
 *
 * Thermal model: a per-digit leaky bucket. While a motor is stepping its
 * "heat" fills in real time; while it rests the bucket drains at
 * max_run_s / cooldown_s rate. When the bucket is full the digit's move
 * is paused (coils off) until the bucket drains to half — then the move
 * resumes with a fresh acceleration ramp.
 *
 * Power budget: at most max_active_motors digits may be stepping at once;
 * further starts are deferred until a slot frees up.
 */
struct MotorGuardConfig {
    uint8_t  max_active_motors;  ///< Max simultaneously moving motors; 0 = unlimited
    uint16_t max_run_s;          ///< Continuous-run budget per motor [s]; 0 = unlimited
    uint16_t cooldown_s;         ///< Time to fully drain a full heat bucket [s]

    /** Sets default values (guard disabled — opt-in feature) */
    void set_defaults() {
        max_active_motors = 0;
        max_run_s = 0;
        cooldown_s = 120;
    }
};

// ============================================================================
// --- QUIET HOURS ---
// ============================================================================

/**
 * @brief Time window during which the display holds all updates.
 *
 * Split-flaps are loud; inside the window no new text is applied (live
 * screens freeze, idle breathing is suppressed). The window may cross
 * midnight (start > end). start == end disables the feature.
 */
struct QuietHoursConfig {
    uint16_t start_min;     ///< Window start [minutes of local day, 0-1439]
    uint16_t end_min;       ///< Window end [minutes of local day, 0-1439]

    /** Sets default values (disabled) */
    void set_defaults() {
        start_min = 0;
        end_min = 0;
    }
};

// ============================================================================
// --- SCHEDULER ---
// ============================================================================

/** Maximum number of scheduler entries */
#define MAX_SCHED_ENTRIES   6

/** Maximum bytes of a scheduled command (including terminator) */
#define SCHED_CMD_LEN       96

/**
 * @brief One cron-style entry: at hh:mm on selected weekdays, run a JSON
 *        command from the shared show grammar (see show_request.h).
 *
 * Examples: {"cmd":"text","text":"GOOD MORNING"}, {"cmd":"clear"},
 * {"cmd":"delete","name":"night"} or a full single-screen show push.
 */
struct SchedEntry {
    uint8_t enabled;            ///< 1 = active
    uint8_t days_mask;          ///< bit0 = Monday ... bit6 = Sunday
    uint8_t hour;               ///< Local hour 0-23
    uint8_t minute;             ///< Minute 0-59
    char    cmd[SCHED_CMD_LEN]; ///< JSON command to execute

    void set_defaults() {
        enabled = 0;
        days_mask = 0x7F; // every day
        hour = 0;
        minute = 0;
        memset(cmd, 0, sizeof(cmd));
    }
};

/**
 * @brief Scheduler configuration — a fixed table of entries.
 */
struct SchedulerConfig {
    SchedEntry entries[MAX_SCHED_ENTRIES];

    void set_defaults() {
        for (int i = 0; i < MAX_SCHED_ENTRIES; i++) entries[i].set_defaults();
    }
};

// ============================================================================
// --- MAIN SYSTEM CONFIGURATION ---
// ============================================================================

/**
 * @brief Complete system configuration.
 *
 * This struct contains all settings and is serialized/deserialized
 * as a whole when saving to flash memory.
 */
struct SystemConfig {
    uint32_t magic;                         ///< Magic number for validity check (CONFIG_MAGIC)
    uint16_t version;                       ///< Configuration format version

    WiFiConfig      wifi;                   ///< WiFi settings
    ProtocolConfig  protocols;              ///< Protocol settings
    DisplayConfig   display;                ///< Display settings
    MotionConfig    motion;                 ///< Motor motion settings
    AnimationConfig animation;              ///< Animation settings
    ShiftRegConfig  shift_regs;             ///< Shift register settings

    CharsetConfig   charsets[MAX_CHARSETS]; ///< User-defined character sets
    uint8_t         num_charsets;           ///< Number of defined charsets (≥ 1)

    DigitConfig     digits[MAX_DIGITS];     ///< Individual digit configurations
    uint8_t         num_digits;             ///< Current active number of digits

    uint8_t         coil_sequence[MAX_COIL_PHASES]; ///< Coil sequence
    uint8_t         coil_phases;            ///< Number of phases (4 = full step, 8 = half step)

    // --- v6 additions — ONLY APPEND here so older configs stay a valid
    // binary prefix (the v5→v6 migration relies on it) ---
    MotorGuardConfig motor_guard;           ///< Thermal + power protection
    QuietHoursConfig quiet;                 ///< No-flapping time window
    SchedulerConfig  scheduler;             ///< Cron-style scheduled commands
    bool     ha_discovery;                  ///< Publish Home Assistant MQTT discovery
    uint8_t  wifi_power_save;               ///< 0 = off, 1 = balanced, 2 = aggressive
    char     ui_password[33];               ///< Web/API password; empty = no auth

    /** Sets all default values */
    void set_defaults() {
        magic = CONFIG_MAGIC;
        version = CONFIG_VERSION;

        wifi.set_defaults();
        protocols.set_defaults();
        display.set_defaults();
        motion.set_defaults();
        animation.set_defaults();
        shift_regs.set_defaults();
        motor_guard.set_defaults();
        quiet.set_defaults();
        scheduler.set_defaults();
        ha_discovery = false;
        wifi_power_save = 0;
        memset(ui_password, 0, sizeof(ui_password));

        num_charsets = 1;  // Charset 0 = "Default", always present
        for (int i = 0; i < MAX_CHARSETS; i++) {
            charsets[i].set_defaults();
        }

        num_digits = 0;  // Clean start with 0 digits.
        for (int i = 0; i < MAX_DIGITS; i++) {
            digits[i].set_defaults();
        }

        // coil_phases and coil_sequence are filled from motor_step_mode by
        // config_apply_step_mode() — config_manager_init() calls it after
        // defaults or flash load, so the sequence always matches the mode.
        coil_phases = 0;
        memset(coil_sequence, 0, sizeof(coil_sequence));
    }
};

// ============================================================================
// --- CONFIG MANAGER API ---
// ============================================================================

/**
 * @brief Initializes config manager and loads config from flash.
 *
 * If flash is empty or contains invalid data (bad magic/version),
 * defaults are applied and saved to flash automatically.
 */
void config_manager_init();

/**
 * @brief Returns pointer to current system configuration.
 *
 * The returned pointer is valid for the whole application lifetime.
 * Configuration can be modified directly through this pointer,
 * but changes are saved to flash only after calling config_manager_save().
 *
 * @return Pointer to SystemConfig struct
 */
SystemConfig* config_manager_get();

/**
 * @brief Saves current configuration to flash memory.
 *
 * @warning This operation temporarily disables interrupts and takes ~50 ms.
 *          Do not use in time-critical sections.
 *
 * @return true if successful, false on error
 */
bool config_manager_save();

/**
 * @brief Resets to factory defaults and saves to flash.
 */
void config_manager_reset_defaults();

/**
 * @brief Serializes current configuration to JSON string.
 *
 * JSON is written to the provided buffer. If buffer is too small,
 * the output is truncated.
 *
 * @param buffer  Output JSON buffer
 * @param buf_len Buffer size
 * @return        Number of written characters (excluding terminator)
 */
int config_manager_to_json(char* buffer, int buf_len);

/**
 * @brief Deserializes JSON string into configuration.
 *
 * Parses JSON and updates corresponding fields in config.
 * Unrecognized fields are ignored. Missing fields remain unchanged.
 * Numeric values are clamped to safe ranges (a zero speed or flap count
 * would otherwise cause division by zero in the motion code).
 *
 * @param json    Input JSON string
 * @param json_len JSON string length
 * @return        true if parsing was successful
 */
bool config_manager_from_json(const char* json, int json_len);

/**
 * @brief Fills coil_phases and coil_sequence according to motion.motor_step_mode.
 *
 * Single source of truth for the 28BYJ-48 coil sequences (full/half step).
 * Called from set_defaults and whenever the step mode changes at runtime.
 *
 * @param cfg  Configuration to update
 */
void config_apply_step_mode(SystemConfig* cfg);

#endif // CONFIG_MANAGER_H
