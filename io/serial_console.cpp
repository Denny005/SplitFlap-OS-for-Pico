/**
 * @file serial_console.cpp
 * @brief Implementation of the USB-serial command console.
 *
 * Characters are read non-blockingly and collected into a line buffer;
 * a newline dispatches the command. Unlike HTTP/UDP/MQTT handlers this
 * code runs in the main loop, so applying config directly is safe.
 */

#include "serial_console.h"
#include "../config/config_manager.h"
#include "../network/show_request.h"
#include "../ipc.h"
#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "hardware/watchdog.h"
#include <cstdio>
#include <cstring>

/** Line buffer — must hold a full show push JSON */
static char g_line[512];
static int g_line_len = 0;

void serial_console_init() {
    g_line_len = 0;
    printf("[CONSOLE] Ready — type 'help' for commands\n");
}

/**
 * @brief Executes one console line.
 */
static void console_dispatch(const char* line) {
    char resp[256];

    if (strcmp(line, "help") == 0) {
        printf("Commands:\n"
               "  {...}      JSON show command (push/text/score/clear/...)\n"
               "  cfg {...}  apply + save config JSON (same keys as /api/config)\n"
               "  status     print status JSON\n"
               "  calibrate  recalibrate all digits\n"
               "  reboot     restart firmware\n"
               "  bootsel    reboot into UF2 bootloader (firmware update)\n");
        return;
    }

    if (strcmp(line, "status") == 0) {
        show_request_build_status(resp, sizeof(resp));
        printf("%s\n", resp);
        return;
    }

    if (strcmp(line, "calibrate") == 0) {
        ipc_request_action(ACTION_CALIBRATE);
        printf("{\"status\":\"ok\"}\n");
        return;
    }

    if (strcmp(line, "reboot") == 0) {
        printf("Rebooting...\n");
        sleep_ms(50);
        watchdog_reboot(0, 0, 0);
        return;
    }

    if (strcmp(line, "bootsel") == 0) {
        printf("Entering UF2 bootloader — copy main.uf2 to the drive.\n");
        sleep_ms(50);
        reset_usb_boot(0, 0);
        return;
    }

    if (strncmp(line, "cfg ", 4) == 0) {
        const char* json = line + 4;
        if (config_manager_from_json(json, (int)strlen(json))) {
            config_manager_save();
            ipc_request_action(ACTION_APPLY_MOTION | ACTION_APPLY_SPI |
                               ACTION_APPLY_DISPLAY | ACTION_PROTO_RELOAD);
            printf("{\"status\":\"ok\",\"message\":\"Config saved\"}\n");
        } else {
            printf("{\"error\":\"invalid config JSON\"}\n");
        }
        return;
    }

    if (line[0] == '{') {
        show_request_handle_json(line, (int)strlen(line), resp, sizeof(resp));
        printf("%s\n", resp);
        return;
    }

    printf("{\"error\":\"unknown command — try 'help'\"}\n");
}

void serial_console_update() {
    // Drain everything available without blocking the main loop
    for (;;) {
        int c = getchar_timeout_us(0);
        if (c == PICO_ERROR_TIMEOUT) return;

        if (c == '\r') continue; // CRLF terminals

        if (c == '\n') {
            g_line[g_line_len] = '\0';
            if (g_line_len > 0) console_dispatch(g_line);
            g_line_len = 0;
            continue;
        }

        if (g_line_len < (int)sizeof(g_line) - 1) {
            g_line[g_line_len++] = (char)c;
        }
        // Overlong lines are silently truncated — the JSON parse will fail
        // loudly enough on dispatch
    }
}
