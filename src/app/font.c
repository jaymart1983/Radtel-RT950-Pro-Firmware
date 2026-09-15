/*
 * font.c - Flash font rendering for the RT-950 Pro
 *
 * Reads 1bpp monospaced bitmap fonts from SPI flash and renders
 * them to the LCD as RGB565 pixel data.  Supports multiple font
 * sizes for different UI contexts.
 *
 * Two layouts are in play. The CJK faces -- and, it turns out, the large ASCII
 * font -- are column-major: one byte per 8 vertical pixels, bit 0 the topmost
 * pixel of its page, pages stacking downward. The row-major MSB-first reading
 * this file originally assumed produces well-formed nonsense from that data,
 * which is why ASCII rendered garbled on screen while Chinese came out clean.
 *
 * FONT_LARGE is confirmed: read as 13x24 column-major at 39 B/glyph, the table
 * at 0x15C000 spells out !"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRST
 * UVWXYZ[\]^_ in order. The other ASCII fonts are not confirmed -- see the
 * note on the table below.
 */

#include "app/font.h"
#include "drivers/lcd.h"
#include "drivers/spi.h"
#include "drivers/flash_layout.h"

/*
 * Static glyph buffer - sized to hold the largest glyph (display font:
 * 192 bytes per glyph verified from V0.27 @ 0x080146FC).
 */
#define GLYPH_BUF_SIZE 256

static uint8_t glyph_buf[GLYPH_BUF_SIZE];

/*
 * Font metrics table.
 *
 * V0.27 verified glyph sizes (bytes_per_glyph):
 *   LARGE:   39 B  - rsb+add.w calc @ 0x08025832, reads 0x27 @ 0x0802583E
 *   MEDIUM:  12 B  - add.w calc @ 0x0802591C, reads 0x0C @ 0x08025924
 *   DISPLAY: 192 B - add.w calc @ 0x080146F4, reads 0xC0 @ 0x080146FC
 *
 * Flash base addresses verified via literal pools and mov.w instructions.
 * Pixel dimensions are estimated from byte counts (need visual verification).
 */
static const font_info_t font_table[FONT_COUNT] = {
    /* Confirmed on hardware: column-major, and the glyphs come out as the
     * printable ASCII sequence in order. */
    [FONT_LARGE]   = { FLASH_ADDR_FONT_ASCII_L, 13, 24, 39,  0x20, 0x7E, 1 },
    /* V0.27 @ 0x0802592C: ldr literal 0x1C3C40; 12 B/glyph (8x12 1bpp) */
    /* 6 wide x 16 tall, 12 bytes per glyph, column-major, first_char 0x20.
     *
     * Confirmed: rendered at this geometry the table spells out
     * !"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\]^_ with
     * every glyph matching its code.
     *
     * The 12-byte glyph size was right in the original table all along; what
     * was wrong was 8x12 row-major. It is 6x16 column-major -- a half-width
     * Latin companion to the 12x16 GB2312 face, which is exactly what sits
     * below it in flash and ends at 0x1C3C00, 0x40 bytes before this.
     *
     * A detour is recorded here because it cost real time: positional
     * statistics over this table peak on 13 and its multiples, which sent me
     * to a 13-byte stride and a 13x8 geometry that rendered a plausible-looking
     * ASCII sequence and was wrong. Rendering something readable is not proof;
     * only predicting a specific character's address and getting that
     * character is. The 13 periodicity is an artefact, not the record size. */
    [FONT_MEDIUM]  = { FLASH_ADDR_FONT_ASCII_M, 6, 16, 12,   0x20, 0xFF, 1 },
    /* Derived: same flash region offset, same glyph size */
    /* FONT_SMALL's base is wrong and there may be no such font at all.
     *
     * The OEM note put it at medium + 0x900. With the medium stride known to
     * be 12, 0x900 is glyph 192 -- inside the medium table, which covers
     * 0x20..0xFF in 224 glyphs and runs to 0x1C46C0.
     * Rendering there produces readable letters precisely because they ARE
     * medium's glyphs, just the accented ones.
     *
     * Aliased to medium until a real small font is found, so callers get
     * something correct rather than something plausible and wrong. */
    [FONT_SMALL]   = { FLASH_ADDR_FONT_ASCII_M, 6, 16, 12,   0x20, 0xFF, 1 },
    /* V0.27 @ 0x080146CC: ldr literal 0x1D35C8; 192 B/glyph, digits only */
    /* NOT CONFIRMED. 192 B is exactly 32x48, and only ~34 glyphs fit before
     * the erased zone at 0x1D5000, so this is digits and symbols rather than
     * a full ASCII set -- but the layout has not been checked. */
    [FONT_DISPLAY] = { 0x1D35C8, 32, 48, 192, 0x30, 0x39, 0 },
};

/* ========================================================================
 *  font_get_info - Return pointer to font metrics for the given font ID.
 * ======================================================================== */

const font_info_t *font_get_info(font_id_t font)
{
    if (font >= FONT_COUNT)
        return &font_table[FONT_LARGE];
    return &font_table[font];
}

/* ========================================================================
 *  font_draw_char - Render one glyph from SPI flash to the LCD.
 *
 *  1. Read the 1bpp glyph bitmap from flash into glyph_buf.
 *  2. Set an LCD window covering the glyph bounding box.
 *  3. Stream RGB565 pixels: set bits -> fg_color, clear bits -> bg_color.
 *
 *  Bit addressing is tightly packed (no per-row byte alignment):
 *    bit_pos = row * char_width + col
 *    byte    = bit_pos / 8,  mask = 0x80 >> (bit_pos % 8)
 * ======================================================================== */

void font_draw_char(font_id_t font, uint16_t x, uint16_t y,
                    char ch, uint16_t fg_color, uint16_t bg_color)
{
    const font_info_t *info = font_get_info(font);
    uint8_t c = (uint8_t)ch;

    /* Space may legitimately sit below first_char -- the medium table starts at
     * '!' and has no blank glyph. Paint the cell in the background colour
     * rather than indexing before the start of the font, which would read
     * whatever precedes it in flash and draw garbage. */
    if (c == ' ' && info->first_char > ' ') {
        lcd_fill_rect(x, y, info->char_width, info->char_height, bg_color);
        return;
    }

    if (c < info->first_char || c > info->last_char)
        return;

    /* Flash address for this glyph */
    uint32_t glyph_offset = (uint32_t)(c - info->first_char) * info->bytes_per_glyph;
    uint32_t addr = info->flash_base + glyph_offset;

    /* Read glyph bitmap from SPI flash */
    uint16_t read_len = info->bytes_per_glyph;
    if (read_len > GLYPH_BUF_SIZE)
        read_len = GLYPH_BUF_SIZE;

    spi_flash_read(addr, glyph_buf, read_len);

    /* Zero-fill any bytes beyond read_len needed for rendering.
     * Handles fonts where total pixel bits exceed stored bytes
     * (e.g., display font: 88x90 = 990 bytes rendered, 988 stored). */
    uint16_t total_bits = (uint16_t)info->char_width * info->char_height;
    uint16_t render_bytes = (total_bits + 7) >> 3;
    for (uint16_t i = read_len; i < render_bytes && i < GLYPH_BUF_SIZE; i++)
        glyph_buf[i] = 0;

    /* Set LCD drawing window */
    lcd_set_window(x, y,
                   (uint16_t)(x + info->char_width - 1),
                   (uint16_t)(y + info->char_height - 1));
    lcd_gram_write();

    if (info->column_major) {
        /* One byte per 8 vertical pixels, bit 0 topmost, pages stacking down --
         * the same layout the CJK faces use. Columns are stored contiguously
         * within a page, so a page's row of bytes is indexed by column. */
        for (uint8_t row = 0; row < info->char_height; row++) {
            uint8_t page = (uint8_t)(row >> 3);
            uint8_t mask = (uint8_t)(1U << (row & 7));
            const uint8_t *pagep = &glyph_buf[(uint16_t)page * info->char_width];

            for (uint8_t col = 0; col < info->char_width; col++) {
                uint16_t px = (pagep[col] & mask) ? fg_color : bg_color;
                lcd_write_data((uint8_t)(px >> 8));
                lcd_write_data((uint8_t)(px & 0xFF));
            }
        }
    } else {
        /* 1bpp tightly packed, MSB-first, row-major. */
        for (uint8_t row = 0; row < info->char_height; row++) {
            uint16_t row_bit = (uint16_t)row * info->char_width;
            for (uint8_t col = 0; col < info->char_width; col++) {
                uint16_t bit_pos = row_bit + col;
                uint16_t byte_idx = bit_pos >> 3;
                uint8_t bit_mask = (uint8_t)(0x80U >> (bit_pos & 7));
                uint16_t px = (glyph_buf[byte_idx] & bit_mask) ? fg_color : bg_color;
                lcd_write_data((uint8_t)(px >> 8));
                lcd_write_data((uint8_t)(px & 0xFF));
            }
        }
    }
}

/* ========================================================================
 *  font_draw_string - Render a null-terminated string at (x, y).
 *
 *  Characters advance by char_width pixels (no inter-character gap --
 *  the flash fonts include built-in spacing).
 * ======================================================================== */

void font_draw_string(font_id_t font, uint16_t x, uint16_t y,
                      const char *str, uint16_t fg_color, uint16_t bg_color)
{
    const font_info_t *info = font_get_info(font);

    while (*str) {
        if (x + info->char_width > LCD_WIDTH)
            break;
        font_draw_char(font, x, y, *str, fg_color, bg_color);
        x += info->char_width;
        str++;
    }
}

/* ========================================================================
 *  font_string_width - Return the total pixel width of a string.
 * ======================================================================== */

uint16_t font_string_width(font_id_t font, const char *str)
{
    const font_info_t *info = font_get_info(font);
    uint16_t count = 0;

    while (*str) {
        count++;
        str++;
    }
    return count * info->char_width;
}

/* ====================================================================
 *  GB2312 rendering
 *
 *  The CJK faces are stored column-major: byte N of a page covers column N,
 *  bit 0 is the topmost pixel of that page, and pages stack downward. This is
 *  the opposite convention from the ASCII fonts above, which are row-major and
 *  MSB-first, so they cannot share a renderer.
 *
 *  Every parameter below was confirmed on hardware by predicting a
 *  character's address from its GB2312 code, reading those bytes and checking
 *  the glyph came out as the character asked for. 0xD6D0, 0xB9FA, 0xB5E7 and
 *  0xCCA8 (中 国 电 台) render correctly from all three faces.
 *
 *  Two of the faces index hanzi from 0xB0A1. The 16x16 face instead starts at
 *  0xA1A1 and carries the symbol rows, and GB2312 has no rows 0xAA-0xAF -- the
 *  table reserves no space for them, so hanzi begin 9 rows in. Indexing as if
 *  those rows existed still produces real, well-formed hanzi, just the wrong
 *  ones, which is exactly why that error is worth a comment.
 *
 *  Note: font.h previously stated a single index formula
 *  (byte1 - 0xA1) * 94 + (byte2 - 0xA1) for all faces, and gave the 24 B/glyph
 *  face a base of 0x199E80. Neither survives testing -- that base is 4 rows
 *  (0x2340 bytes) below the one that actually works. The addresses in that
 *  comment came from literal pools and are broadly right; the formula did not.
 * ==================================================================== */

typedef struct {
    uint32_t flash_base;
    uint8_t  width;          /* drawn pixels */
    uint8_t  height;
    uint8_t  cols;           /* stored columns, may exceed width (spacing) */
    uint8_t  pages;          /* 8 rows each */
    uint16_t stride;         /* bytes per glyph */
    uint8_t  base_hi;        /* GB2312 lead byte of glyph 0 */
    uint8_t  sym_rows;       /* rows before the hanzi (0 if hanzi-only) */
} cjk_font_t;

static const cjk_font_t cjk_font_table[CJK_FONT_COUNT] = {
    [CJK_FONT_24] = { FLASH_ADDR_FONT_CJK,   24, 24, 25, 3, 75, 0xB0, 0 },
    [CJK_FONT_16] = { FLASH_ADDR_FONT_CJK16, 16, 16, 16, 2, 32, 0xA1, 9 },
    [CJK_FONT_12] = { FLASH_ADDR_FONT_CJK12, 12, 16, 12, 2, 24, 0xB0, 0 },
};

static const cjk_font_t *cjk_get(cjk_font_id_t font)
{
    if (font >= CJK_FONT_COUNT)
        return &cjk_font_table[CJK_FONT_16];
    return &cjk_font_table[font];
}

uint8_t cjk_font_width(cjk_font_id_t font)  { return cjk_get(font)->width;  }
uint8_t cjk_font_height(cjk_font_id_t font) { return cjk_get(font)->height; }

/* Glyph index for a GB2312 code point, or -1 if this face does not hold it. */
static int32_t cjk_index(const cjk_font_t *f, uint8_t hi, uint8_t lo)
{
    if (hi < 0xA1 || hi > 0xF7 || lo < 0xA1 || lo > 0xFE)
        return -1;
    /* Rows 0xAA-0xAF are not assigned by GB2312 and occupy no table space. */
    if (hi >= 0xAA && hi <= 0xAF)
        return -1;

    if (f->base_hi == 0xB0) {
        if (hi < 0xB0)
            return -1;                  /* hanzi-only face */
        return (int32_t)((uint32_t)(hi - 0xB0) * 94U + (uint32_t)(lo - 0xA1));
    }

    /* Based at 0xA1A1, with the hanzi packed straight after the symbol rows. */
    if (hi >= 0xB0)
        return (int32_t)((uint32_t)f->sym_rows * 94U +
                         (uint32_t)(hi - 0xB0) * 94U + (uint32_t)(lo - 0xA1));
    return (int32_t)((uint32_t)(hi - 0xA1) * 94U + (uint32_t)(lo - 0xA1));
}

uint8_t cjk_draw_char(cjk_font_id_t font, uint16_t x, uint16_t y,
                      uint8_t hi, uint8_t lo,
                      uint16_t fg_color, uint16_t bg_color)
{
    const cjk_font_t *f = cjk_get(font);

    int32_t idx = cjk_index(f, hi, lo);
    if (idx < 0)
        return 0;

    uint16_t need = f->stride;
    if (need > GLYPH_BUF_SIZE)
        need = GLYPH_BUF_SIZE;
    spi_flash_read(f->flash_base + (uint32_t)idx * f->stride, glyph_buf, need);

    lcd_set_window(x, y,
                   (uint16_t)(x + f->width - 1),
                   (uint16_t)(y + f->height - 1));
    lcd_gram_write();

    /* Walk rows for the LCD's benefit, but index the source column-major. */
    for (uint8_t row = 0; row < f->height; row++) {
        uint8_t page = (uint8_t)(row >> 3);
        uint8_t mask = (uint8_t)(1U << (row & 7));
        const uint8_t *pagep = &glyph_buf[(uint16_t)page * f->cols];

        for (uint8_t col = 0; col < f->width; col++) {
            uint16_t px = (pagep[col] & mask) ? fg_color : bg_color;
            lcd_write_data((uint8_t)(px >> 8));
            lcd_write_data((uint8_t)(px & 0xFF));
        }
    }

    return f->width;
}

void cjk_draw_string(cjk_font_id_t font, font_id_t ascii_font,
                     uint16_t x, uint16_t y, const char *str,
                     uint16_t fg_color, uint16_t bg_color)
{
    const font_info_t *ai = font_get_info(ascii_font);
    const cjk_font_t  *f  = cjk_get(font);

    while (*str) {
        uint8_t c = (uint8_t)*str;

        if (c >= 0xA1 && c <= 0xF7 && (uint8_t)str[1] >= 0xA1) {
            if (x + f->width > LCD_WIDTH)
                break;
            uint8_t adv = cjk_draw_char(font, x, y, c, (uint8_t)str[1],
                                        fg_color, bg_color);
            /* Skip the pair even when the face has no glyph for it, otherwise
             * the trail byte gets re-read as a fresh lead byte and the rest of
             * the string renders as garbage. */
            x += adv ? adv : f->width;
            str += 2;
        } else {
            if (x + ai->char_width > LCD_WIDTH)
                break;
            font_draw_char(ascii_font, x, y, *str, fg_color, bg_color);
            x += ai->char_width;
            str++;
        }
    }
}

/* ====================================================================
 *  Proportional text
 *
 *  font_draw_string() advances a full cell per character, which is right for
 *  fields whose digits must not shift as they count, and wrong for prose and
 *  for frequencies.
 *
 *  The glyphs are drawn inside a fixed cell with the ink left-aligned and a
 *  variable blank tail. In FONT_LARGE, measured on the real table, digits ink
 *  columns 1..11 of 13 while '.' inks only columns 1..4 -- so a period is
 *  followed by eight blank columns. "146.520" therefore renders as
 *  "146.   520", which is not how the stock firmware looks.
 *
 *  Only the TRAILING blank columns are trimmed. Leading columns are kept, so
 *  glyphs still sit where the designer put them within their cell and a column
 *  of digits stays vertically aligned; it is purely the gap after a narrow
 *  glyph that closes up. A blank glyph (space) has no ink at all, so it gets a
 *  third of a cell rather than collapsing to nothing.
 * ==================================================================== */

/* Width to advance for one glyph: last inked column + 1, plus one column of
 * separation. Returns 0 for characters the font does not contain. */
static uint8_t glyph_advance(const font_info_t *info, uint8_t c)
{
    if (c == ' ')
        return (uint8_t)(info->char_width / 3u + 1u);

    if (c < info->first_char || c > info->last_char)
        return 0;

    uint32_t addr = info->flash_base +
                    (uint32_t)(c - info->first_char) * info->bytes_per_glyph;

    uint16_t len = info->bytes_per_glyph;
    if (len > GLYPH_BUF_SIZE)
        len = GLYPH_BUF_SIZE;
    spi_flash_read(addr, glyph_buf, len);

    uint8_t pages = (uint8_t)((info->char_height + 7u) / 8u);
    int8_t last = -1;
    for (uint8_t col = 0; col < info->char_width; col++) {
        for (uint8_t p = 0; p < pages; p++) {
            if (glyph_buf[(uint16_t)p * info->char_width + col]) {
                last = (int8_t)col;
                break;
            }
        }
    }

    if (last < 0)
        return (uint8_t)(info->char_width / 3u + 1u);

    return (uint8_t)(last + 2);      /* +1 for the column itself, +1 gap */
}

/* ========================================================================
 *  font_string_width_prop - width the proportional renderer will actually use.
 *
 *  font_string_width multiplies by the cell width, which is right for the
 *  monospaced path and wrong by a growing margin for this one. Callers that
 *  decide whether a string fits were measuring one thing and drawing another,
 *  and dropped text that would have fitted.
 * ======================================================================== */

/* ========================================================================
 *  Scaled rendering.
 *
 *  WHY
 *
 *  This flash holds two ASCII faces, 6x16 and 13x24, and nothing between them.
 *  Asking for "one size smaller" therefore halved the width, which is why the
 *  status bar went from crowded to unreadable with no step in between.
 *
 *  These draw a glyph at num/den of its stored size, which turns two faces
 *  into a usable ladder.
 *
 *  Downscaling ORs the source pixels that fall inside each destination pixel
 *  rather than sampling one of them. Nearest-neighbour sampling of one-bit
 *  text drops whole strokes -- the vertical of an 'l' lands between samples
 *  and the letter disappears -- and a stroke that survives slightly too thick
 *  is legible where one that vanishes is not.
 * ======================================================================== */

static uint8_t glyph_pixel(const font_info_t *info, uint8_t col, uint8_t row)
{
    if (info->column_major) {
        const uint8_t page = (uint8_t)(row >> 3);
        const uint8_t mask = (uint8_t)(1U << (row & 7));
        return (glyph_buf[(uint16_t)page * info->char_width + col] & mask)
               ? 1u : 0u;
    }
    {
        const uint32_t bit = (uint32_t)row * info->char_width + col;
        return (glyph_buf[bit >> 3] & (uint8_t)(0x80U >> (bit & 7))) ? 1u : 0u;
    }
}

static uint8_t load_glyph(const font_info_t *info, uint8_t c)
{
    if (c < info->first_char || c > info->last_char)
        return 0;

    uint16_t read_len = info->bytes_per_glyph;
    if (read_len > GLYPH_BUF_SIZE)
        read_len = GLYPH_BUF_SIZE;

    spi_flash_read(info->flash_base
                   + (uint32_t)(c - info->first_char) * info->bytes_per_glyph,
                   glyph_buf, read_len);

    const uint16_t render_bytes =
        (uint16_t)(((uint16_t)info->char_width * info->char_height + 7) >> 3);
    for (uint16_t i = read_len; i < render_bytes && i < GLYPH_BUF_SIZE; i++)
        glyph_buf[i] = 0;

    return 1;
}

void font_draw_char_scaled(font_id_t font, uint16_t x, uint16_t y, char ch,
                           uint16_t fg_color, uint16_t bg_color,
                           uint8_t num, uint8_t den)
{
    const font_info_t *info = font_get_info(font);
    const uint8_t c = (uint8_t)ch;

    const uint16_t dw = (uint16_t)(((uint16_t)info->char_width  * num) / den);
    const uint16_t dh = (uint16_t)(((uint16_t)info->char_height * num) / den);

    if (!dw || !dh)
        return;

    if ((c == ' ' && info->first_char > ' ') || !load_glyph(info, c)) {
        lcd_fill_rect(x, y, dw, dh, bg_color);
        return;
    }

    lcd_set_window(x, y, (uint16_t)(x + dw - 1), (uint16_t)(y + dh - 1));
    lcd_gram_write();

    for (uint16_t dy = 0; dy < dh; dy++) {
        /* The source rows this destination row covers. Always at least one,
         * so an upscale maps to a single source row and a downscale ORs the
         * band it stands for. */
        uint16_t r0 = (uint16_t)(((uint32_t)dy * den) / num);
        uint16_t r1 = (uint16_t)(((uint32_t)(dy + 1) * den) / num);
        if (r1 <= r0) r1 = (uint16_t)(r0 + 1);
        if (r1 > info->char_height) r1 = info->char_height;

        for (uint16_t dx = 0; dx < dw; dx++) {
            uint16_t c0 = (uint16_t)(((uint32_t)dx * den) / num);
            uint16_t c1 = (uint16_t)(((uint32_t)(dx + 1) * den) / num);
            if (c1 <= c0) c1 = (uint16_t)(c0 + 1);
            if (c1 > info->char_width) c1 = info->char_width;

            uint8_t on = 0;
            for (uint16_t r = r0; r < r1 && !on; r++)
                for (uint16_t cc = c0; cc < c1 && !on; cc++)
                    on = glyph_pixel(info, (uint8_t)cc, (uint8_t)r);

            const uint16_t px = on ? fg_color : bg_color;
            lcd_write_data((uint8_t)(px >> 8));
            lcd_write_data((uint8_t)(px & 0xFF));
        }
    }
}

/*
 * One pixel of air between glyphs.
 *
 * The stored faces carry their own side bearing inside the cell. Scaling
 * shrinks that along with everything else, so at three quarters a 13 px cell
 * loses a quarter of its gap as well as a quarter of its letter, and the text
 * closes up. Adding the column back outside the scale keeps the spacing where
 * the face's designer put it.
 */
/*
 * Wider glyphs need more air, not the same air.
 *
 * A single column is right at six pixels and visibly tight by nine: the gap
 * the face's designer drew is a proportion of the letter, and scaling shrinks
 * it along with the letter. One pixel back is enough for the small end, two
 * for anything from nine pixels up.
 */
static uint8_t scaled_tracking(uint16_t dw)
{
    return (dw >= 9u) ? 2u : 1u;
}

void font_draw_string_scaled(font_id_t font, uint16_t x, uint16_t y,
                             const char *str, uint16_t fg_color,
                             uint16_t bg_color, uint8_t num, uint8_t den)
{
    const font_info_t *info = font_get_info(font);
    const uint16_t dw = (uint16_t)(((uint16_t)info->char_width * num) / den);
    const uint16_t dh = (uint16_t)(((uint16_t)info->char_height * num) / den);

    while (*str && (uint16_t)(x + dw) <= LCD_WIDTH) {
        font_draw_char_scaled(font, x, y, *str++, fg_color, bg_color, num, den);
        x = (uint16_t)(x + dw);

        const uint8_t tr = scaled_tracking(dw);
        if ((uint16_t)(x + tr) <= LCD_WIDTH)
            lcd_fill_rect(x, y, tr, dh, bg_color);
        x = (uint16_t)(x + tr);
    }
}

/*
 * Proportional, scaled.
 *
 * Without this the scaled sizes fall back to the monospaced path, which is
 * where the full-cell gap around a period comes from: '.' is drawn in a 13 px
 * cell because that is what the cell is, not because the glyph is that wide.
 */
void font_draw_string_scaled_prop(font_id_t font, uint16_t x, uint16_t y,
                                  const char *str, uint16_t fg_color,
                                  uint16_t bg_color, uint8_t num, uint8_t den)
{
    const font_info_t *info = font_get_info(font);
    const uint16_t dh = (uint16_t)(((uint16_t)info->char_height * num) / den);

    if (!info->column_major) {
        font_draw_string_scaled(font, x, y, str, fg_color, bg_color, num, den);
        return;
    }

    while (*str) {
        const uint8_t  c   = (uint8_t)*str++;
        const uint16_t cw  = (uint16_t)(((uint16_t)info->char_width * num) / den);
        const uint16_t adv = (uint16_t)(((uint16_t)glyph_advance(info, c) * num)
                                        / den) + scaled_tracking(cw);

        if ((uint16_t)(x + adv) > LCD_WIDTH)
            break;

        font_draw_char_scaled(font, x, y, (char)c, fg_color, bg_color, num, den);

        /* Blank the trimmed tail so a wider glyph drawn here before cannot
         * leave fragments behind when the text is redrawn in place. */
        if (adv < cw)
            lcd_fill_rect((uint16_t)(x + adv), y,
                          (uint16_t)(cw - adv), dh, bg_color);
        else if (adv > cw)
            lcd_fill_rect((uint16_t)(x + cw), y,
                          (uint16_t)(adv - cw), dh, bg_color);

        x = (uint16_t)(x + adv);
    }
}

uint16_t font_string_width_scaled_prop(font_id_t font, const char *str,
                                       uint8_t num, uint8_t den)
{
    const font_info_t *info = font_get_info(font);
    uint16_t w = 0;

    const uint16_t dw = (uint16_t)(((uint16_t)info->char_width * num) / den);
    const uint8_t  tr = scaled_tracking(dw);

    if (!info->column_major) {
        while (*str++) w = (uint16_t)(w + dw + tr);
        return w;
    }

    while (*str)
        w = (uint16_t)(w
            + ((uint16_t)glyph_advance(info, (uint8_t)*str++) * num) / den
            + tr);

    return w;
}

uint16_t font_string_width_prop(font_id_t font, const char *str)
{
    const font_info_t *info = font_get_info(font);
    uint16_t w = 0;

    if (!info->column_major)
        return font_string_width(font, str);

    while (*str)
        w = (uint16_t)(w + glyph_advance(info, (uint8_t)*str++));

    return w;
}

void font_draw_string_prop(font_id_t font, uint16_t x, uint16_t y,
                           const char *str, uint16_t fg_color,
                           uint16_t bg_color)
{
    const font_info_t *info = font_get_info(font);

    /* Only meaningful for the column-major fonts. The row-major path packs
     * bits differently and measuring it this way would be wrong, so fall back
     * rather than produce something subtly misaligned. */
    if (!info->column_major) {
        font_draw_string(font, x, y, str, fg_color, bg_color);
        return;
    }

    while (*str) {
        uint8_t c = (uint8_t)*str;
        uint8_t adv = glyph_advance(info, c);

        if (x + info->char_width > LCD_WIDTH)
            break;

        font_draw_char(font, x, y, (char)c, fg_color, bg_color);

        /* Blank the trimmed tail so a previous, wider glyph cannot leave
         * fragments behind when this text is redrawn in place. */
        if (adv < info->char_width)
            lcd_fill_rect((uint16_t)(x + adv), y,
                          (uint16_t)(info->char_width - adv),
                          info->char_height, bg_color);

        x += adv;
        str++;
    }
}
