#ifndef CWIST_NUMBER_INTERNAL_H
#define CWIST_NUMBER_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* The build uses -ffast-math, which lets the compiler assume that no double is
 * an infinity or a NaN.  Clang recognises the exponent-mask test below as a
 * finiteness check and folds it to true under that assumption, so the bits go
 * through a volatile object: the test then runs on a value the optimiser
 * knows nothing about. */
static inline bool cwist_number_double_is_finite(double value) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    volatile uint64_t opaque = bits;
    return (opaque & UINT64_C(0x7ff0000000000000)) != UINT64_C(0x7ff0000000000000);
}

static inline bool cwist_number_long_double_is_finite(long double value) {
    char text[64];
    snprintf(text, sizeof(text), "%Lf", value);
    const char *p = text;
    if (*p == '+' || *p == '-') p++;
    return strncasecmp(p, "nan", 3) != 0 && strncasecmp(p, "inf", 3) != 0;
}

/**
 * Turn the decimal point of a number written by printf() into '.'.
 *
 * %f and %g follow LC_NUMERIC, so a program that calls setlocale(LC_ALL, "")
 * would emit "1,5", which JSON, SQL and CSS all read as something else. The
 * separator can be more than one byte (U+066B). Works on the text alone, as
 * localeconv() is not required to be thread-safe.
 */
static inline void cwist_number_use_dot(char *text) {
    char *p = text + strspn(text, "+-0123456789");
    size_t n = strcspn(p, "+-0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
    if (n == 0) return; /* an integer, an exponent, inf or nan */
    memmove(p + 1, p + n, strlen(p + n) + 1);
    *p = '.';
}

/**
 * Format a finite double as the shortest decimal text that parses back to
 * the same value: integral values up to 2^53 print without an exponent,
 * everything else tries %.15g, %.16g and %.17g in turn. Plain %g keeps only
 * six significant digits and silently rounds (1234567 -> 1.23457e+06).
 * The decimal point is '.' in every locale.
 */
static inline void cwist_number_format_double(char *buf, size_t len, double value) {
    if (value >= -9007199254740992.0 && value <= 9007199254740992.0 &&
        (double)(long long)value == value) {
        snprintf(buf, len, "%lld", (long long)value);
        return;
    }
    for (int prec = 15; prec <= 17; prec++) {
        snprintf(buf, len, "%.*g", prec, value);
        if (prec == 17 || strtod(buf, NULL) == value) break;
    }
    cwist_number_use_dot(buf);
}

#endif
