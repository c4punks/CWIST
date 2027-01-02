/**
 * @file css_composer.c
 * @brief Dynamic CSS Synthesis and Color Mathematics Implementation.
 */

#include <cwist/core/html/css_composer.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include "../utils/number_internal.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>

#define MIN3(a, b, c) ((a) < (b) ? ((a) < (c) ? (a) : (c)) : ((b) < (c) ? (b) : (c)))
#define MAX3(a, b, c) ((a) > (b) ? ((a) > (c) ? (a) : (c)) : ((b) > (c) ? (b) : (c)))

/**
 * @brief Convert an RGB color to the HSL color space.
 * @param rgb RGB components in the range 0-255.
 * @return HSL with hue in degrees (0-360), saturation and lightness in 0-1.
 *         Achromatic colors yield saturation and hue of 0.
 */
cwist_color_hsl cwist_color_rgb_to_hsl(cwist_color_rgb rgb) {
    cwist_color_hsl hsl = {0.0f, 0.0f, 0.0f};
    float r = rgb.r / 255.0f;
    float g = rgb.g / 255.0f;
    float b = rgb.b / 255.0f;

    float max = MAX3(r, g, b);
    float min = MIN3(r, g, b);
    hsl.l = (max + min) / 2.0f;

    if (max == min) {
        hsl.h = 0.0f;
        hsl.s = 0.0f;
    } else {
        float d = max - min;
        hsl.s = hsl.l > 0.5f ? d / (2.0f - max - min) : d / (max + min);

        if (max == r) {
            hsl.h = (g - b) / d + (g < b ? 6.0f : 0.0f);
        } else if (max == g) {
            hsl.h = (b - r) / d + 2.0f;
        } else {
            hsl.h = (r - g) / d + 4.0f;
        }
        hsl.h /= 6.0f;
    }
    hsl.h *= 360.0f;
    return hsl;
}

/**
 * @brief Helper for HSL-to-RGB conversion; maps a hue segment to a channel value.
 * @param p Minimum channel value (from the HSL conversion formula).
 * @param q Maximum channel value (from the HSL conversion formula).
 * @param t Hue fraction; wrapped into the range [0, 1) before evaluation.
 * @return The channel value in the range [p, q].
 */
static float hue2rgb(float p, float q, float t) {
    if (t < 0.0f) t += 1.0f;
    if (t > 1.0f) t -= 1.0f;
    if (t < 1.0f / 6.0f) return p + (q - p) * 6.0f * t;
    if (t < 1.0f / 2.0f) return q;
    if (t < 2.0f / 3.0f) return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
    return p;
}

/**
 * @brief Convert an HSL color to the RGB color space.
 * @param hsl Hue in degrees (0-360), saturation and lightness in 0-1.
 * @return RGB components in the range 0-255, rounded to the nearest integer.
 *         A saturation of 0 yields a grayscale color.
 */
cwist_color_rgb cwist_color_hsl_to_rgb(cwist_color_hsl hsl) {
    cwist_color_rgb rgb = {0, 0, 0};
    if (!cwist_number_double_is_finite(hsl.h) || !cwist_number_double_is_finite(hsl.s) ||
        !cwist_number_double_is_finite(hsl.l))
        return rgb;
    /* Wrap the hue into [0, 360): hue2rgb() only folds one turn. */
    float h = fmodf(hsl.h, 360.0f) / 360.0f;
    if (h < 0.0f) h += 1.0f;
    float s = hsl.s;
    float l = hsl.l;

    /* Clamp first: converting a float outside 0..255 to unsigned char is
     * undefined. Gray is rounded like the chromatic channels below. */
    if (s < 0.0f) s = 0.0f;
    if (s > 1.0f) s = 1.0f;
    if (l < 0.0f) l = 0.0f;
    if (l > 1.0f) l = 1.0f;
    if (s == 0.0f) {
        rgb.r = rgb.g = rgb.b = (unsigned char)roundf(l * 255.0f);
    } else {
        float q = l < 0.5f ? l * (1.0f + s) : l + s - l * s;
        float p = 2.0f * l - q;
        rgb.r = (unsigned char)(roundf(hue2rgb(p, q, h + 1.0f / 3.0f) * 255.0f));
        rgb.g = (unsigned char)(roundf(hue2rgb(p, q, h) * 255.0f));
        rgb.b = (unsigned char)(roundf(hue2rgb(p, q, h - 1.0f / 3.0f) * 255.0f));
    }
    return rgb;
}

/**
 * @brief Convert a single hexadecimal digit character to its numeric value.
 * @param c Hex digit character ('0'-'9', 'a'-'f', or 'A'-'F').
 * @return Numeric value 0-15, or -1 if @p c is not a valid hex digit.
 */
static inline int hex_char_to_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/**
 * @brief Parse a hexadecimal color string into an RGB color.
 * @param hex Hex string in "#rrggbb", "rrggbb", "#rgb", or "rgb" form.
 *            A leading '#' is optional.
 * @return Parsed RGB color. Returns black ({0, 0, 0}) if @p hex is NULL or
 *         malformed (wrong length or non-hex characters).
 */
cwist_color_rgb cwist_color_hex_to_rgb(const char *hex) {
    cwist_color_rgb rgb = {0, 0, 0};
    if (!hex) return rgb;
    if (hex[0] == '#') hex++;
    size_t len = strlen(hex);
    if (len == 6) {
        int r1 = hex_char_to_val(hex[0]);
        int r2 = hex_char_to_val(hex[1]);
        int g1 = hex_char_to_val(hex[2]);
        int g2 = hex_char_to_val(hex[3]);
        int b1 = hex_char_to_val(hex[4]);
        int b2 = hex_char_to_val(hex[5]);
        if (r1 >= 0 && r2 >= 0 && g1 >= 0 && g2 >= 0 && b1 >= 0 && b2 >= 0) {
            rgb.r = (unsigned char)((r1 << 4) | r2);
            rgb.g = (unsigned char)((g1 << 4) | g2);
            rgb.b = (unsigned char)((b1 << 4) | b2);
        }
    } else if (len == 3) {
        int r = hex_char_to_val(hex[0]);
        int g = hex_char_to_val(hex[1]);
        int b = hex_char_to_val(hex[2]);
        if (r >= 0 && g >= 0 && b >= 0) {
            rgb.r = (unsigned char)((r << 4) | r);
            rgb.g = (unsigned char)((g << 4) | g);
            rgb.b = (unsigned char)((b << 4) | b);
        }
    }
    return rgb;
}

/**
 * @brief Format an RGB color as a lowercase "#rrggbb" hex string.
 * @param rgb RGB components in the range 0-255.
 * @param out_hex Output buffer of at least 8 bytes; left untouched if NULL.
 */
void cwist_color_rgb_to_hex(cwist_color_rgb rgb, char out_hex[8]) {
    if (out_hex) {
        snprintf(out_hex, 8, "#%02x%02x%02x", rgb.r, rgb.g, rgb.b);
    }
}

/**
 * @brief Initialize a CSS configuration with default values.
 * @param cfg Configuration to fill. No-op if NULL.
 * @details Defaults: Tailwind blue primary, Tailwind green secondary,
 *          8px roundness, 4px spacing base, light mode.
 */
void cwist_css_config_init(cwist_css_config *cfg) {
    if (!cfg) return;
    cfg->primary_color = cwist_color_hex_to_rgb("#3B82F6"); // Default Tailwind Blue
    cfg->secondary_color = cwist_color_hex_to_rgb("#10B981"); // Default Tailwind Green
    cfg->roundness_px = 8.0f;
    cfg->spacing_base_px = 4.0f;
    cfg->is_dark_mode = false;
}

/**
 * @brief Interpolates a new color by altering lightness.
 */
static void get_shifted_hex(cwist_color_rgb base, float light_shift, char out[8]) {
    cwist_color_hsl hsl = cwist_color_rgb_to_hsl(base);
    hsl.l += light_shift;
    if (hsl.l > 1.0f) hsl.l = 1.0f;
    if (hsl.l < 0.0f) hsl.l = 0.0f;
    cwist_color_rgb shifted = cwist_color_hsl_to_rgb(hsl);
    cwist_color_rgb_to_hex(shifted, out);
}

static bool append_ok(cwist_sstring *s, const char *text);

/**
 * @brief Generate the CSS custom-property block (:root variables) for a config.
 * @param cfg Theme configuration; must not be NULL.
 * @return Newly created sstring with the generated CSS, or NULL if @p cfg is
 *         NULL or allocation fails. Caller owns the returned string.
 */
cwist_sstring *cwist_css_generate_variables(const cwist_css_config *cfg) {
    if (!cfg || !cwist_number_double_is_finite(cfg->roundness_px) ||
        !cwist_number_double_is_finite(cfg->spacing_base_px) ||
        cfg->roundness_px < 0.0f || cfg->spacing_base_px < 0.0f ||
        !cwist_number_double_is_finite(cfg->roundness_px * 1.5f) ||
        !cwist_number_double_is_finite(cfg->spacing_base_px * 8.0f))
        return NULL;
    cwist_sstring *css = cwist_sstring_create();
    if (!css) return NULL;

    char p_hex[8], p_hover[8], p_active[8];
    char s_hex[8], s_hover[8], s_active[8];

    cwist_color_rgb_to_hex(cfg->primary_color, p_hex);
    get_shifted_hex(cfg->primary_color, cfg->is_dark_mode ? 0.1f : -0.1f, p_hover);
    get_shifted_hex(cfg->primary_color, cfg->is_dark_mode ? 0.15f : -0.15f, p_active);

    cwist_color_rgb_to_hex(cfg->secondary_color, s_hex);
    get_shifted_hex(cfg->secondary_color, cfg->is_dark_mode ? 0.1f : -0.1f, s_hover);
    get_shifted_hex(cfg->secondary_color, cfg->is_dark_mode ? 0.15f : -0.15f, s_active);

    const float px[] = {cfg->roundness_px * 0.5f,    cfg->roundness_px,
                        cfg->roundness_px * 1.5f,    cfg->spacing_base_px,
                        cfg->spacing_base_px * 2.0f, cfg->spacing_base_px * 4.0f,
                        cfg->spacing_base_px * 8.0f};
    char len[sizeof(px) / sizeof(px[0])][64];
    for (size_t i = 0; i < sizeof(px) / sizeof(px[0]); i++) {
        snprintf(len[i], sizeof(len[i]), "%.1f", px[i]);
        cwist_number_use_dot(len[i]);
    }

    char buf[1024];
    int n = snprintf(buf, sizeof(buf),
                     ":root {\n"
                     "  --color-primary: %s;\n"
                     "  --color-primary-hover: %s;\n"
                     "  --color-primary-active: %s;\n"
                     "  --color-secondary: %s;\n"
                     "  --color-secondary-hover: %s;\n"
                     "  --color-secondary-active: %s;\n"
                     "  --bg-body: %s;\n"
                     "  --bg-surface: %s;\n"
                     "  --text-main: %s;\n"
                     "  --text-muted: %s;\n"
                     "  --radius-sm: %spx;\n"
                     "  --radius-md: %spx;\n"
                     "  --radius-lg: %spx;\n"
                     "  --space-1: %spx;\n"
                     "  --space-2: %spx;\n"
                     "  --space-4: %spx;\n"
                     "  --space-8: %spx;\n"
                     "}\n",
                     p_hex, p_hover, p_active, s_hex, s_hover, s_active,
                     cfg->is_dark_mode ? "#121212" : "#FFFFFF",
                     cfg->is_dark_mode ? "#1E1E1E" : "#F3F4F6",
                     cfg->is_dark_mode ? "#F9FAFB" : "#111827",
                     cfg->is_dark_mode ? "#9CA3AF" : "#6B7280",
                     len[0], len[1], len[2], len[3], len[4], len[5], len[6]);

    if (n < 0 || (size_t)n >= sizeof(buf) || !append_ok(css, buf)) {
        cwist_sstring_destroy(css);
        return NULL;
    }
    return css;
}

/**
 * @brief Generate the utility/component CSS classes that reference the theme variables.
 * @param cfg Theme configuration (currently unused; classes reference CSS variables).
 * @return Newly created sstring with the generated CSS, or NULL on allocation
 *         failure. Caller owns the returned string.
 */
cwist_sstring *cwist_css_generate_utility_classes(const cwist_css_config *cfg) {
    (void)cfg; // Currently relying on generated variables
    cwist_sstring *css = cwist_sstring_create();
    if (!css) return NULL;

    const char *utils = "/* Typography */\n"
                        ".text-primary { color: var(--color-primary); }\n"
                        ".text-main { color: var(--text-main); }\n"
                        ".text-muted { color: var(--text-muted); }\n"
                        "\n"
                        "/* Backgrounds & Surfaces */\n"
                        ".bg-body { background-color: var(--bg-body); }\n"
                        ".bg-surface { background-color: var(--bg-surface); }\n"
                        ".bg-primary { background-color: var(--color-primary); color: #fff; }\n"
                        ".bg-primary:hover { background-color: var(--color-primary-hover); }\n"
                        ".bg-primary:active { background-color: var(--color-primary-active); }\n"
                        "\n"
                        "/* Components */\n"
                        ".btn {\n"
                        "  display: inline-flex;\n"
                        "  align-items: center;\n"
                        "  justify-content: center;\n"
                        "  padding: var(--space-2) var(--space-4);\n"
                        "  border-radius: var(--radius-md);\n"
                        "  font-weight: 500;\n"
                        "  transition: background-color 0.2s, color 0.2s;\n"
                        "  cursor: pointer;\n"
                        "  border: none;\n"
                        "}\n"
                        "\n"
                        ".card {\n"
                        "  background-color: var(--bg-surface);\n"
                        "  border-radius: var(--radius-lg);\n"
                        "  padding: var(--space-4);\n"
                        "  box-shadow: 0 4px 6px -1px rgba(0, 0, 0, 0.1);\n"
                        "}\n";

    if (!append_ok(css, utils)) {
        cwist_sstring_destroy(css);
        return NULL;
    }
    return css;
}

/**
 * @brief Generate a complete stylesheet (variables plus utility classes).
 * @param cfg Theme configuration; must not be NULL.
 * @return Newly created sstring with the concatenated CSS, or NULL if @p cfg
 *         is NULL or allocation fails. Caller owns the returned string.
 */
cwist_sstring *cwist_css_generate_stylesheet(const cwist_css_config *cfg) {
    if (!cfg) return NULL;
    cwist_sstring *final_css = cwist_sstring_create();
    cwist_sstring *vars = cwist_css_generate_variables(cfg);
    cwist_sstring *utils = cwist_css_generate_utility_classes(cfg);
    bool ok = final_css && vars && utils && append_ok(final_css, vars->data) &&
              append_ok(final_css, utils->data);
    cwist_sstring_destroy(vars);
    cwist_sstring_destroy(utils);
    if (!ok) {
        cwist_sstring_destroy(final_css);
        return NULL;
    }
    return final_css;
}

struct cwist_css_scope_entry {
    char *base_class;                   ///< Lookup key ("btn")
    cwist_sstring *scoped_class;        ///< "btn-<suffix>", owned
    char *declarations;                 ///< NULL until cwist_css_scope_add_rule()
    bool used;
};

/**
 * @brief Append to an sstring, collapsing the cwist_error_t ceremony into a
 *        bool so construction sites can chain with &&.
 */
static bool append_ok(cwist_sstring *s, const char *text) {
    cwist_error_t err = cwist_sstring_append(s, text);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

/**
 * @brief Validate that a string is a safe CSS identifier.
 * @param s Candidate identifier; may be NULL.
 * @retval true @p s is a non-empty CSS identifier ([-]?[a-zA-Z_][a-zA-Z0-9_-]*).
 * @retval false @p s is NULL, empty, or contains other characters.
 */
static bool is_css_ident(const char *s) {
    if (!s || !*s) return false;
    const char *p = s;
    if (*p == '-') p++;
    if (!(isalpha((unsigned char)*p) || *p == '_')) return false;
    for (p++; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-')) return false;
    }
    return true;
}

/**
 * @brief Look up a scope entry by its base class name.
 * @param scope Scope to search; must not be NULL.
 * @param base_class Base class key to find.
 * @return Pointer to the entry, or NULL if not present.
 */
static struct cwist_css_scope_entry *scope_find(const cwist_css_scope *scope,
                                                const char *base_class) {
    for (size_t i = 0; i < scope->count; i++) {
        if (strcmp(scope->entries[i].base_class, base_class) == 0) return &scope->entries[i];
    }
    return NULL;
}

/**
 * @brief Find the entry for `base_class`, creating it (with its scoped name)
 *        when it does not exist yet.
 */
static struct cwist_css_scope_entry *scope_get_or_add(cwist_css_scope *scope,
                                                      const char *base_class) {
    struct cwist_css_scope_entry *entry = scope_find(scope, base_class);
    if (entry) return entry;

    if (scope->count == scope->capacity) {
        size_t new_capacity = 8;
        if (scope->capacity) {
            if (scope->capacity > SIZE_MAX / 2) return NULL;
            new_capacity = scope->capacity * 2;
        }
        if (new_capacity > SIZE_MAX / sizeof(*scope->entries)) return NULL;
        struct cwist_css_scope_entry *grown = (struct cwist_css_scope_entry *)cwist_realloc(
            scope->entries, new_capacity * sizeof(*grown));
        if (!grown) return NULL;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(grown);
        scope->entries = grown;
        scope->capacity = new_capacity;
    }

    char *base_copy = cwist_strdup(base_class);
    cwist_sstring *scoped = cwist_sstring_create();
    if (!base_copy || !scoped || !append_ok(scoped, base_class) || !append_ok(scoped, "-") ||
        !append_ok(scoped, scope->suffix)) {
        cwist_free(base_copy);
        cwist_sstring_destroy(scoped);
        return NULL;
    }

    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(base_copy);
        cwist_gc_scope_disown(scoped);
        if (scoped->data && !scoped->borrows_buffer) {
            cwist_gc_scope_disown(scoped->base ? scoped->base : scoped->data);
        }
    }

    entry = &scope->entries[scope->count++];
    entry->base_class = base_copy;
    entry->scoped_class = scoped;
    entry->declarations = NULL;
    entry->used = false;
    return entry;
}

/**
 * @brief Initialize a CSS scoping context, deriving a deterministic class suffix.
 * @param scope Scope to initialize. No-op if NULL.
 * @param component_name Name used to derive the suffix; empty string if NULL.
 * @details The suffix is an unseeded FNV-1a 32-bit hash of the component name,
 *          so markup and stylesheets generated in different worker processes
 *          agree on the same suffix. Call cwist_css_scope_destroy() to release.
 */
void cwist_css_scope_init(cwist_css_scope *scope, const char *component_name) {
    if (!scope) return;
    const char *name = component_name ? component_name : "";

    /* FNV-1a, 32-bit. Deliberately unseeded: markup and stylesheet may be
     * produced by different worker processes and must agree on the suffix. */
    uint32_t hash = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        hash ^= *p;
        hash *= 16777619u;
    }

    snprintf(scope->suffix, sizeof(scope->suffix), "%08x", (unsigned int)hash);
    scope->entries = NULL;
    scope->count = 0;
    scope->capacity = 0;
}

/**
 * @brief Map a base class to its scoped class name, marking it as used.
 * @param scope Scope to query.
 * @param base_class Base class name; must be a valid CSS identifier.
 * @return Pointer to the scoped class name (e.g. "btn-a1b2c3d4") owned by the
 *         scope entry, or NULL on invalid input or allocation failure.
 */
const char *cwist_css_scope_class(cwist_css_scope *scope, const char *base_class) {
    if (!scope || !scope->suffix[0] || !is_css_ident(base_class)) return NULL;
    struct cwist_css_scope_entry *entry = scope_get_or_add(scope, base_class);
    if (!entry) return NULL;
    entry->used = true;
    return entry->scoped_class->data;
}

static bool css_is_space(char c);
static bool css_is_word(char c);
static bool css_starts_url(const char *p);

/**
 * @brief Consume one CSS escape sequence starting at @p p (which points to '\\').
 * @param p Pointer to '\\'.
 * @param out_next Updated to point to the last consumed byte of the escape.
 * @param out_ch Receives the decoded ASCII character (or 0 if outside ASCII).
 * @return false when the escape is truncated or escapes a newline outside strings.
 */
static bool css_consume_ident_escape(const char *p, const char **out_next, char *out_ch) {
    if (p[1] == '\0' || p[1] == '\n' || p[1] == '\r' || p[1] == '\f') return false;
    int first_hex = hex_char_to_val(p[1]);
    if (first_hex < 0) {
        *out_next = p + 1;
        *out_ch = p[1];
        return true;
    }
    unsigned int cp = (unsigned int)first_hex;
    const char *q = p + 2;
    int digits = 1;
    while (digits < 6 && *q) {
        int hv = hex_char_to_val(*q);
        if (hv < 0) break;
        cp = (cp << 4) | (unsigned int)hv;
        q++;
        digits++;
    }
    /* CSS Syntax Level 3 consumes one optional whitespace (CRLF counts as one) after hex escape. */
    if (*q == '\r' && q[1] == '\n') {
        q += 2;
    } else if (css_is_space(*q)) {
        q++;
    }
    *out_next = q - 1;
    *out_ch = (cp > 0 && cp < 128) ? (char)cp : '\0';
    return true;
}

/**
 * @brief Check whether an ident token starting at @p p spells "url(" (case-insensitive),
 *        honoring CSS escapes in the identifier.
 * @param p Candidate start of ident token.
 * @param out_lparen Receives pointer to the '(' byte when matched.
 */
static bool css_match_url_function(const char *p, const char **out_lparen) {
    if (css_starts_url(p)) {
        *out_lparen = p + 3;
        return true;
    }
    char decoded[4];
    size_t len = 0;
    const char *q = p;
    while (*q && *q != '(') {
        char ch = 0;
        if (*q == '\\') {
            const char *esc_end = NULL;
            if (!css_consume_ident_escape(q, &esc_end, &ch)) return false;
            q = esc_end + 1;
        } else if (css_is_word(*q)) {
            ch = *q++;
        } else {
            return false;
        }
        if (len >= 3) return false;
        decoded[len++] = (char)tolower((unsigned char)ch);
    }
    if (len == 3 && *q == '(' && decoded[0] == 'u' && decoded[1] == 'r' && decoded[2] == 'l') {
        *out_lparen = q;
        return true;
    }
    return false;
}

/**
 * @brief Check that declaration text cannot escape its rule.
 * @details Besides '{', '}' and '<', the text must not leave a comment, a
 *          string, an unquoted url(), a '(' / '[' block, or an escape open:
 *          an unterminated comment, string, unquoted url(), or unbalanced
 *          parenthesis/bracket could swallow the closing brace and later rules.
 * @return true when the text is safe to place inside a rule block.
 */
static bool css_declarations_are_safe(const char *d) {
    if (strpbrk(d, "{}<")) return false;
    bool has_backslash = (strchr(d, '\\') != NULL);
    char quote = 0;
    char stack[128];
    size_t depth = 0;
    for (const char *p = d; *p; p++) {
        if (*p == '\\') {
            /* An escape needs a following character; an escaped newline is
             * only valid inside a string, so reject it outside one. */
            if (p[1] == '\0' || (!quote && (p[1] == '\n' || p[1] == '\r' || p[1] == '\f')))
                return false;
            if (!quote && (p == d || !css_is_word(p[-1]))) {
                const char *lparen = NULL;
                if (css_match_url_function(p, &lparen)) {
                    const char *q = lparen + 1;
                    while (*q && css_is_space(*q)) q++;
                    if (*q == '"' || *q == '\'') {
                        if (depth >= sizeof(stack)) return false;
                        stack[depth++] = '(';
                        p = lparen;
                        continue;
                    }
                    bool saw_ws = false;
                    while (*q && *q != ')') {
                        unsigned char uc = (unsigned char)*q;
                        if (*q == '\\') {
                            if (saw_ws || q[1] == '\0' || q[1] == '\n' || q[1] == '\r' ||
                                q[1] == '\f')
                                return false;
                            q += 2;
                        } else if (css_is_space(*q)) {
                            saw_ws = true;
                            q++;
                        } else if (saw_ws || *q == '"' || *q == '\'' || *q == '(' || uc <= 0x1F ||
                                   uc == 0x7F) {
                            return false;
                        } else {
                            q++;
                        }
                    }
                    if (*q != ')') return false;
                    p = q;
                    continue;
                }
            }
            p++;
        } else if (quote) {
            if (*p == quote)
                quote = 0;
            else if (*p == '\n' || *p == '\r' || *p == '\f')
                return false; /* bad-string token */
        } else if (*p == '"' || *p == '\'') {
            quote = *p;
        } else if (p[0] == '/' && p[1] == '*') {
            const char *end = strstr(p + 2, "*/");
            if (!end) return false;
            p = end + 1;
        } else if ((p == d || !css_is_word(p[-1])) &&
                   (css_starts_url(p) ||
                    ((*p == 'u' || *p == 'U') && has_backslash))) {
            const char *lparen = NULL;
            if (css_match_url_function(p, &lparen)) {
                const char *q = lparen + 1;
                while (*q && css_is_space(*q)) q++;
                if (*q == '"' || *q == '\'') {
                    /* Quoted url("..."): handled as a function token with a string argument. */
                    if (depth >= sizeof(stack)) return false;
                    stack[depth++] = '(';
                    p = lparen;
                    continue;
                }
                /* Unquoted url(...): per CSS Syntax Level 3, comments are NOT
                 * recognized here; consume literal URL characters up to ')'. */
                bool saw_ws = false;
                while (*q && *q != ')') {
                    unsigned char uc = (unsigned char)*q;
                    if (*q == '\\') {
                        if (saw_ws || q[1] == '\0' || q[1] == '\n' || q[1] == '\r' || q[1] == '\f')
                            return false;
                        q += 2;
                    } else if (css_is_space(*q)) {
                        saw_ws = true;
                        q++;
                    } else if (saw_ws || *q == '"' || *q == '\'' || *q == '(' || uc <= 0x1F ||
                               uc == 0x7F) {
                        return false;
                    } else {
                        q++;
                    }
                }
                if (*q != ')') return false;
                p = q;
                continue;
            }
        } else if (*p == '(' || *p == '[') {
            if (depth >= sizeof(stack)) return false;
            stack[depth++] = *p;
        } else if (*p == ')') {
            if (depth == 0 || stack[depth - 1] != '(') return false;
            depth--;
        } else if (*p == ']') {
            if (depth == 0 || stack[depth - 1] != '[') return false;
            depth--;
        }
    }
    return quote == 0 && depth == 0;
}

/**
 * @brief Attach CSS declarations to a scoped class.
 * @param scope Scope to modify.
 * @param base_class Base class name; must be a valid CSS identifier.
 * @param declarations Declaration block text (e.g. "color: red;"). Must not
 *        contain '{', '}', or '<', an unterminated comment or string, or a
 *        trailing backslash.
 * @retval 0 Declarations stored; any previous declarations are freed.
 * @retval -1 Invalid argument, unsafe declaration content, or allocation failure.
 */
int cwist_css_scope_add_rule(cwist_css_scope *scope, const char *base_class,
                             const char *declarations) {
    if (!scope || !scope->suffix[0] || !is_css_ident(base_class) || !declarations) return -1;
    if (!css_declarations_are_safe(declarations)) return -1;

    char *copy = cwist_strdup(declarations);
    if (!copy) return -1;
    struct cwist_css_scope_entry *entry = scope_get_or_add(scope, base_class);
    if (!entry) {
        cwist_free(copy);
        return -1;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    cwist_free(entry->declarations);
    entry->declarations = copy;
    return 0;
}

/**
 * @brief Emit the stylesheet for all used scope entries that have declarations.
 * @param scope Scope to render; must not be NULL.
 * @return Newly created sstring with one ".<scoped-class> { ... }" rule per
 *         used entry, or NULL if @p scope is NULL or allocation fails.
 *         Caller owns the returned string.
 */
cwist_sstring *cwist_css_scope_generate_stylesheet(const cwist_css_scope *scope) {
    if (!scope) return NULL;
    cwist_sstring *css = cwist_sstring_create();
    if (!css) return NULL;

    cwist_error_t err = cwist_sstring_assign(css, "");
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);

    for (size_t i = 0; ok && i < scope->count; i++) {
        const struct cwist_css_scope_entry *entry = &scope->entries[i];
        if (!entry->used || !entry->declarations) continue;
        ok = append_ok(css, ".") && append_ok(css, entry->scoped_class->data) &&
             append_ok(css, " { ") && append_ok(css, entry->declarations) && append_ok(css, " }\n");
    }
    if (!ok) {
        cwist_sstring_destroy(css);
        return NULL;
    }
    return css;
}

/**
 * @brief Destroy a CSS scoping context and free all owned resources.
 * @param scope Scope to tear down. No-op if NULL.
 * @details Frees all entry base names, scoped class strings, and declaration
 *          copies, then zeroes the scope struct.
 */
void cwist_css_scope_destroy(cwist_css_scope *scope) {
    if (!scope) return;
    for (size_t i = 0; i < scope->count; i++) {
        cwist_free(scope->entries[i].base_class);
        cwist_sstring_destroy(scope->entries[i].scoped_class);
        cwist_free(scope->entries[i].declarations);
    }
    cwist_free(scope->entries);
    memset(scope, 0, sizeof(*scope));
}

/**
 * @brief Test whether a character is CSS whitespace.
 * @param c Character to test.
 * @retval true @p c is ' ', '\\t', '\\n', '\\r', or '\\f'.
 */
static bool css_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

/**
 * @brief Test whether a character can be part of a CSS token glued to neighbors.
 * @param c Character to test.
 * @retval true @p c is alphanumeric, '-', '_', '%', '.', '#', '\\', or non-ASCII (>= 0x80).
 */
static bool css_is_word(char c) {
    return isalnum((unsigned char)c) || c == '-' || c == '_' || c == '%' || c == '.' || c == '#' ||
           c == '\\' || (unsigned char)c >= 0x80;
}

/**
 * @brief Test whether the string at @p p starts with an unquoted url( prefix
 *        (any case).
 * @param p Pointer into CSS source text; must have at least 4 readable bytes.
 * @retval true The next four characters are "url(" case-insensitively.
 */
static bool css_starts_url(const char *p) {
    return (p[0] == 'u' || p[0] == 'U') && (p[1] == 'r' || p[1] == 'R') &&
           (p[2] == 'l' || p[2] == 'L') && p[3] == '(';
}

static bool css_is_custom_prop_colon(const char *out, size_t o, size_t verbatim_end) {
    if (o < 3 || o == verbatim_end || out[o - 1] != ':') return false;
    size_t pos = o - 1;
    while (pos > 0 && out[pos - 1] != '{' && out[pos - 1] != ';') pos--;
    if (o - 1 - pos < 2 || out[pos] != '-' || out[pos + 1] != '-') return false;
    for (size_t k = pos + 2; k < o - 1; k++) {
        if (css_is_space(out[k]) || out[k] == ':' || out[k] == '{' || out[k] == '}') return false;
    }
    return true;
}

/**
 * @brief Minify CSS source by stripping comments and collapsing whitespace.
 * @param css CSS source text; must not be NULL.
 * @return Newly created sstring with the minified CSS, or NULL on invalid
 *         input or allocation failure. Caller owns the returned string.
 * @details Preserves license comments (those opening with a '!'), quoted
 *          strings, escapes, and unquoted url() arguments verbatim.
 *          Whitespace around structural characters and comments is dropped
 *          unless removing it would glue two tokens.
 */
cwist_sstring *cwist_css_minify(const char *css) {
    if (!css) return NULL;
    size_t n = strlen(css);
    /* Every step copies or drops input bytes, so the output never grows. */
    char *out = (char *)cwist_alloc(n + 1);
    if (!out) return NULL;

    size_t o = 0;
    size_t verbatim_end = 0; /* out[0..verbatim_end) ends in copied, non-structural bytes */
    bool pending_space = false;
    size_t i = 0;
    while (i < n) {
        char c = css[i];

        if (c == '/' && css[i + 1] == '*') {
            const char *close = strstr(css + i + 2, "*/");
            size_t stop = close ? (size_t)(close - css) + 2 : n;
            if (css[i + 2] == '!') {
                if (pending_space && o > 0) out[o++] = ' ';
                pending_space = false;
                memcpy(out + o, css + i, stop - i);
                o += stop - i;
                verbatim_end = o;
            } else if (o > 0 && stop < n && css_is_word(out[o - 1]) && css_is_word(css[stop])) {
                /* Removing the comment must not glue two tokens together. */
                pending_space = true;
            }
            i = stop;
            continue;
        }
        if (css_is_space(c)) {
            pending_space = true;
            i++;
            continue;
        }

        if (pending_space) {
            bool keep_custom_empty =
                (c == ';' || c == '}') && css_is_custom_prop_colon(out, o, verbatim_end);
            bool after_structural = o > 0 && o != verbatim_end && strchr("{};,:>(", out[o - 1]);
            bool before_structural = strchr("{};,>)", c) != NULL;
            if (keep_custom_empty || (o > 0 && !after_structural && !before_structural))
                out[o++] = ' ';
            pending_space = false;
        }

        if (c == '"' || c == '\'') {
            size_t j = i + 1;
            while (j < n && css[j] != c) {
                j += (css[j] == '\\' && j + 1 < n) ? 2 : 1;
            }
            size_t stop = j < n ? j + 1 : n;
            memcpy(out + o, css + i, stop - i);
            o += stop - i;
            verbatim_end = o;
            i = stop;
            continue;
        }
        if (c == '\\') {
            size_t stop = i + 1 < n ? i + 2 : n;
            memcpy(out + o, css + i, stop - i);
            o += stop - i;
            verbatim_end = o;
            i = stop;
            continue;
        }
        if (css_starts_url(css + i) && (o == 0 || !css_is_word(out[o - 1]))) {
            size_t j = i + 4;
            while (j < n && css_is_space(css[j])) j++;
            if (j < n && css[j] != '"' && css[j] != '\'') {
                /* Unquoted url(): copy the whole argument as written,
                 * honoring backslash escapes such as '\)'. */
                size_t k = j;
                while (k < n && css[k] != ')') {
                    k += (css[k] == '\\' && k + 1 < n) ? 2 : 1;
                }
                size_t stop = k < n ? k + 1 : n;
                memcpy(out + o, css + i, stop - i);
                o += stop - i;
                verbatim_end = o;
                i = stop;
                continue;
            }
        }
        if (c == '}' && o > 0 && o != verbatim_end && out[o - 1] == ';') o--;

        out[o++] = c;
        i++;
    }
    out[o] = '\0';

    cwist_sstring *result = cwist_sstring_create();
    bool ok = result != NULL;
    if (ok) {
        cwist_error_t err = cwist_sstring_assign_len(result, out, o);
        ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
    }
    cwist_free(out);
    if (!ok) {
        if (result) cwist_sstring_destroy(result);
        return NULL;
    }
    return result;
}

/**
 * @brief Concatenate CSS parts into one bundle, optionally minified.
 * @param parts Array of CSS text fragments; may be NULL only if @p count is 0.
 * @param count Number of entries in @p parts.
 * @param minify If true, the concatenated result is passed through cwist_css_minify().
 * @return Newly created sstring with the bundled CSS, or NULL on invalid input
 *         or allocation failure. Caller owns the returned string.
 */
cwist_sstring *cwist_css_bundle(const char *const *parts, size_t count, bool minify) {
    if (!parts && count > 0) return NULL;
    cwist_sstring *bundle = cwist_sstring_create();
    if (!bundle) return NULL;

    cwist_error_t err = cwist_sstring_assign(bundle, "");
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    for (size_t i = 0; ok && i < count; i++) {
        if (!parts[i]) continue;
        ok = append_ok(bundle, parts[i]) && append_ok(bundle, "\n");
    }
    if (!ok) {
        cwist_sstring_destroy(bundle);
        return NULL;
    }
    if (!minify) return bundle;

    cwist_sstring *minified = cwist_css_minify(bundle->data ? bundle->data : "");
    cwist_sstring_destroy(bundle);
    return minified;
}
