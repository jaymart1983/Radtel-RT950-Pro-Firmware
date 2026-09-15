/*
 * font.h - Flash font rendering for the RT-950 Pro
 *
 * Reads 1bpp monospaced bitmap fonts stored in SPI flash and renders
 * them to the LCD as RGB565 pixel data.  Multiple font sizes are
 * available for different UI contexts (menus, status bar, frequency).
 *
 * Font format: 1bpp, MSB-first, tightly packed (no per-row byte padding).
 * Glyph data is stored row-major: bit N maps to pixel (N % width, N / width).
 *
 * V0.27 font tables (verified via literal pools and glyph calculations):
 *   ASCII Large  @ SPI 0x15C000, 39 B/glyph (rsb+add @ fw 0x08025832)
 *   ASCII Medium @ SPI 0x1C3C40, 12 B/glyph (add.w  @ fw 0x0802591C)
 *   ASCII Small  @ SPI +0x900 from Medium, 12 B/glyph
 *   Display      @ SPI 0x1D35C8, 192 B/glyph (digits, @ fw 0x080146F4)
 *   Display Alt  @ SPI 0x1D4090, 192 B/glyph (ldr @ fw 0x080147CC)
 *   CJK Small    @ SPI 0x15CF00, 32 B/glyph  (pool @ fw 0x080258A0)
 *   CJK Medium   @ SPI 0x199E80, 24 B/glyph  (pool @ fw 0x08025820)
 *   CJK Tiny     @ SPI 0x1986C0, 16 B/glyph  (pool @ fw 0x08025974)
 *
 * CJK index formula: the line that used to sit here said
 *   (byte1 - 0xA1) * 94 + (byte2 - 0xA1)
 * for every face. Hardware testing says otherwise -- see cjk_font_table in
 * font.c. Only the 16x16 face is based at 0xA1A1 at all, and even it skips the
 * undefined GB2312 rows 0xAA-0xAF. The addresses above came from literal pools
 * and are mostly right; the formula was an assumption.
 * ASCII glyph addr: base + (char - 0x20) * bytes_per_glyph
 *   Large example: r2*7 + r2*32 = r2*39 (rsb r0,r2,r2,lsl#3; add.w)
 */

#ifndef APP_FONT_H
#define APP_FONT_H

#include <stdint.h>

/* Font IDs */
typedef enum {
    FONT_LARGE = 0,     /* ASCII large - menu text */
    FONT_MEDIUM,        /* ASCII medium - general text */
    FONT_SMALL,         /* ASCII small - status bar */
    FONT_DISPLAY,       /* Large display font - frequency readout */
    FONT_COUNT,
} font_id_t;

/* Font metrics */
typedef struct {
    uint32_t flash_base;      /* SPI flash start address */
    uint8_t  char_width;      /* Glyph width in pixels */
    uint8_t  char_height;     /* Glyph height in pixels */
    uint16_t bytes_per_glyph; /* Total bytes per character */
    uint8_t  first_char;      /* First ASCII character in font (usually 0x20 = space) */
    uint8_t  last_char;       /* Last character */
    uint8_t  column_major;    /* 1 = same layout as the CJK faces (see font.c) */
} font_info_t;

/* Get font metrics */
const font_info_t *font_get_info(font_id_t font);

/* Draw a single character at (x, y) with foreground and background colors (RGB565) */
void font_draw_char(font_id_t font, uint16_t x, uint16_t y,
                    char ch, uint16_t fg_color, uint16_t bg_color);

/* Draw a string at (x, y) */
void font_draw_string(font_id_t font, uint16_t x, uint16_t y,
                      const char *str, uint16_t fg_color, uint16_t bg_color);

/*
 * font_draw_string_prop - draw with proportional advance.
 *
 * Same as font_draw_string but advances by each glyph's actual ink width
 * instead of a full cell, so narrow characters do not leave a gap. Use it for
 * frequencies and prose; use the monospaced form for counters whose digits
 * must not shift as they change. Column-major fonts only -- it falls back to
 * the monospaced path for anything else.
 */
void font_draw_string_prop(font_id_t font, uint16_t x, uint16_t y,
                           const char *str, uint16_t fg_color,
                           uint16_t bg_color);

/*
 * Draw at num/den of the stored glyph size.
 *
 * The flash holds only a 6x16 and a 13x24 ASCII face, so the step between the
 * two built-in sizes is more than double. These fill it in. Downscaling ORs
 * the covered source pixels rather than sampling one, because sampling
 * one-bit text drops entire strokes.
 */
void font_draw_char_scaled(font_id_t font, uint16_t x, uint16_t y, char ch,
                           uint16_t fg_color, uint16_t bg_color,
                           uint8_t num, uint8_t den);

void font_draw_string_scaled(font_id_t font, uint16_t x, uint16_t y,
                             const char *str, uint16_t fg_color,
                             uint16_t bg_color, uint8_t num, uint8_t den);

void font_draw_string_scaled_prop(font_id_t font, uint16_t x, uint16_t y,
                                  const char *str, uint16_t fg_color,
                                  uint16_t bg_color, uint8_t num, uint8_t den);

uint16_t font_string_width_scaled_prop(font_id_t font, const char *str,
                                       uint8_t num, uint8_t den);

/* Get the pixel width of a string, one full cell per character */
uint16_t font_string_width(font_id_t font, const char *str);

/*
 * Width the proportional renderer will actually use.
 *
 * Measure with this whenever the string is drawn with font_draw_string_prop:
 * the monospaced form above overstates it, which makes fit checks reject text
 * that would have fitted.
 */
uint16_t font_string_width_prop(font_id_t font, const char *str);

/* ---------------------------------------------------------------- *
 *  GB2312 (Chinese) text
 *
 *  Stored in a different format from the ASCII fonts above: column-major,
 *  one byte per 8 vertical pixels, LSB = topmost pixel of its page. The
 *  ASCII fonts are row-major MSB-first, so these need their own renderer.
 * ---------------------------------------------------------------- */

typedef enum {
    CJK_FONT_24 = 0,    /* 24x24, 75 B/glyph, hanzi only  */
    CJK_FONT_16,        /* 16x16, 32 B/glyph, full charset */
    CJK_FONT_12,        /* 12x16, 24 B/glyph, hanzi only  */
    CJK_FONT_COUNT,
} cjk_font_id_t;

/* Pixel dimensions of a CJK face (width excludes any spacing column). */
uint8_t cjk_font_width(cjk_font_id_t font);
uint8_t cjk_font_height(cjk_font_id_t font);

/* Draw one GB2312 double-byte character. Returns the width advanced, or 0 if
 * the code point is not in this face. */
uint8_t cjk_draw_char(cjk_font_id_t font, uint16_t x, uint16_t y,
                      uint8_t hi, uint8_t lo,
                      uint16_t fg_color, uint16_t bg_color);

/* Draw a GB2312-encoded string. Bytes < 0x80 are drawn with the given ASCII
 * font; 0xA1-0xF7 lead bytes are taken as double-byte characters. */
void cjk_draw_string(cjk_font_id_t font, font_id_t ascii_font,
                     uint16_t x, uint16_t y, const char *str,
                     uint16_t fg_color, uint16_t bg_color);

#endif /* APP_FONT_H */
