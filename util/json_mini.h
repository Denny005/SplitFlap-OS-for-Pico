/**
 * @file json_mini.h
 * @brief Minimal flat-JSON key lookup helpers.
 *
 * Shared by the config manager and the show request parser (HTTP/UDP/MQTT).
 * Works on flat JSON objects only — nested structures are expressed with
 * prefixed key names (e.g. "s0_type", "digit_3_charset"). Keys are located
 * with strstr, but a match only counts when it is followed by a colon —
 * otherwise a string VALUE equal to a key name (e.g. "lifetime":"rotations"
 * hiding the "rotations" key) would shadow the real key. A key name inside
 * a string value followed by a colon can still collide; firmware-defined
 * keys are chosen to make that practically impossible.
 */

#ifndef JSON_MINI_H
#define JSON_MINI_H

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

/**
 * @brief Locates "key" followed by a colon and returns a pointer to the
 *        start of its value (after colon and whitespace).
 *
 * Occurrences of "key" NOT followed by a colon (string values) are skipped.
 *
 * @return pointer to the value, or nullptr if the key was not found
 */
static inline const char* json_find_key(const char* json, int json_len, const char* key) {
    char search[80];
    snprintf(search, sizeof(search), "\"%s\"", key);
    size_t search_len = strlen(search);
    const char* end = json + json_len;

    for (const char* pos = strstr(json, search); pos;
         pos = strstr(pos + 1, search)) {
        const char* p = pos + search_len;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p < end && *p == ':') {
            p++;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
            return (p < end) ? p : nullptr;
        }
    }
    return nullptr;
}

/**
 * @brief Finds a string value of a key ("key":"value").
 *
 * @param json     JSON string
 * @param json_len JSON string length
 * @param key      Key to search for (without quotes)
 * @param value    Output buffer for value
 * @param val_len  Size of output buffer
 * @return         true if key was found
 */
static inline bool json_find_string(const char* json, int json_len, const char* key,
                                    char* value, int val_len) {
    const char* pos = json_find_key(json, json_len, key);
    if (!pos || *pos != '"') return false;

    pos++; // Skip opening quote
    int i = 0;
    while (pos < json + json_len && *pos != '"' && i < val_len - 1) {
        if (*pos == '\\' && (pos + 1) < json + json_len) {
            pos++; // Skip escape
        }
        value[i++] = *pos++;
    }
    value[i] = '\0';
    return true;
}

/** Finds an integer value of a key. @return true if key was found */
static inline bool json_find_int(const char* json, int json_len, const char* key, int* value) {
    const char* pos = json_find_key(json, json_len, key);
    if (!pos) return false;

    *value = atoi(pos);
    return true;
}

/** Finds an unsigned 32-bit value of a key (epochs exceed int range after
 *  2038). @return true if key was found */
static inline bool json_find_u32(const char* json, int json_len, const char* key, uint32_t* value) {
    const char* pos = json_find_key(json, json_len, key);
    if (!pos) return false;

    *value = (uint32_t)strtoul(pos, nullptr, 10);
    return true;
}

/** Finds a float value of a key. @return true if key was found */
static inline bool json_find_float(const char* json, int json_len, const char* key, float* value) {
    const char* pos = json_find_key(json, json_len, key);
    if (!pos) return false;

    *value = strtof(pos, nullptr);
    return true;
}

/** Finds a boolean value of a key. @return true if key was found */
static inline bool json_find_bool(const char* json, int json_len, const char* key, bool* value) {
    const char* pos = json_find_key(json, json_len, key);
    if (!pos) return false;

    if (*pos == 't' || *pos == 'T' || *pos == '1') *value = true;
    else *value = false;
    return true;
}

#endif // JSON_MINI_H
