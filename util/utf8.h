/**
 * @file utf8.h
 * @brief Minimal UTF-8 helpers for charset handling.
 *
 * Character sets can contain flaps that are not expressible in ASCII —
 * colored flaps (🟥), symbols, emoji. They are stored as UTF-8 strings
 * where one *code point* corresponds to one flap. These helpers let the
 * digit/animation/display code iterate and compare code points instead
 * of bytes.
 *
 * Limitations (fine for this use): no validation of continuation bytes,
 * no grapheme clusters — one flap must be a single code point (multi-code-
 * point sequences like flag emoji would count as several flaps).
 */

#ifndef UTF8_H
#define UTF8_H

#include <cctype>

/** Maximum bytes of one UTF-8 code point + null terminator. */
#define UTF8_CHAR_BUF 5

/** Returns the byte length (1-4) of the UTF-8 sequence starting with byte b. */
static inline int utf8_seq_len(char b) {
    unsigned char c = (unsigned char)b;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1; // invalid lead byte — treat as a single char to make progress
}

/** Counts code points in a null-terminated UTF-8 string. */
static inline int utf8_strlen(const char* s) {
    int n = 0;
    while (*s) {
        s += utf8_seq_len(*s);
        n++;
    }
    return n;
}

/** Returns a pointer to the index-th code point, or nullptr if out of range. */
static inline const char* utf8_at(const char* s, int index) {
    while (index > 0 && *s) {
        s += utf8_seq_len(*s);
        index--;
    }
    return (*s) ? s : nullptr;
}

/**
 * Copies a single code point from src to dst (null-terminated).
 * dst must be at least UTF8_CHAR_BUF bytes.
 * @return number of bytes copied (0 if src is empty)
 */
static inline int utf8_copy_char(char* dst, const char* src) {
    if (!src || !*src) {
        dst[0] = '\0';
        return 0;
    }
    int len = utf8_seq_len(*src);
    for (int i = 0; i < len; i++) {
        dst[i] = src[i];
        if (!src[i]) { dst[i] = '\0'; return i; } // truncated sequence
    }
    dst[len] = '\0';
    return len;
}

/**
 * Compares the single code points at a and b.
 * ASCII letters compare case-insensitively (split-flap sets are uppercase).
 */
static inline bool utf8_char_eq_ci(const char* a, const char* b) {
    int la = utf8_seq_len(*a);
    int lb = utf8_seq_len(*b);
    if (la == 1 && lb == 1) {
        return toupper((unsigned char)*a) == toupper((unsigned char)*b);
    }
    if (la != lb) return false;
    for (int i = 0; i < la; i++) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

#endif // UTF8_H
