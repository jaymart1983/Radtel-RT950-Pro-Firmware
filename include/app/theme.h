/*
 * theme.h - one place that decides how the interface looks.
 *
 * WHY THIS EXISTS
 *
 * Sizes, colours and positions were spread across every drawing function, so
 * "make the status bar text bigger" meant finding the font id, then the
 * battery icon's height, then the width of the digits inside it, then the
 * y offset of the text beside it, then the top of the first radio row -- five
 * edits in four functions, any one of which could be missed. It was missed.
 *
 * So the tokens live here and the drawing code asks for them.
 *
 * SIZES
 *
 * This flash holds two ASCII faces, 6x16 and 13x24, and nothing between them,
 * so a built-in size step is more than double and there is no way to make one
 * thing slightly smaller. The ladder below fills that in by drawing the large
 * face at a fraction of its stored size (see font_draw_char_scaled), which
 * turns two faces into seven usable sizes.
 *
 * Sizes are held in RAM and set from the TEXT SIZE list on the radio, because
 * choosing between seven of them by editing a header and reflashing costs a
 * minute and a flash cycle per guess.
 *
 * The OEM has more real faces than we currently use: the CJK tables carry
 * fullwidth Latin in GB2312 row 0xA3, and there is a 32x48 display face. Those
 * are worth adopting, but the addressing has to be proved against a named
 * glyph on the radio first -- font geometry has produced convincing wrong
 * output here three separate times.
 */

#ifndef APP_THEME_H
#define APP_THEME_H

#include <stdint.h>
#include "app/font.h"

/* ---- the size ladder ---- */

#define TH_SZ_MIN   1
#define TH_SZ_MAX   11
#define TH_SZ_COUNT (TH_SZ_MAX - TH_SZ_MIN + 1)

/* Glyph cell of a size, in pixels. */
uint8_t th_w(uint8_t size);
uint8_t th_h(uint8_t size);

/* Draw a string at a size. Scaled sizes go through the scaling renderer. */
void th_draw(uint8_t size, uint16_t x, uint16_t y, const char *str,
             uint16_t fg, uint16_t bg);

/*
 * Proportional draw. Only the unscaled sizes can advance by ink width, so the
 * scaled ones fall back to the cell -- stated here rather than discovered from
 * a layout that shifts when a size changes.
 */
void th_draw_prop(uint8_t size, uint16_t x, uint16_t y, const char *str,
                  uint16_t fg, uint16_t bg);

uint16_t th_text_w(uint8_t size, const char *str);

/* Width as th_draw_prop will actually draw it. Measure with this whenever the
 * string is drawn proportionally: the cell based form above overstates it. */
uint16_t th_text_w_prop(uint8_t size, const char *str);

/* How many characters of that size fit in w pixels. */
static inline uint16_t th_fit(uint8_t size, uint16_t w)
{
    uint8_t cw = th_w(size);
    return cw ? (uint16_t)(w / cw) : 0u;
}

/* ---- the elements whose size can be set ---- */

typedef enum {
    TH_EL_INFO = 0,     /* the top information bar */
    TH_EL_MAIN,         /* radio headline */
    TH_EL_SUB,          /* the lines under it */
    TH_EL_LIST,         /* menu names and values */
    TH_EL_BOTTOM,       /* the action bar */
    TH_EL_COUNT,
} th_el_t;

extern uint8_t th_size[TH_EL_COUNT];
extern const char *const th_el_name[TH_EL_COUNT];

#define TH_W(el)   th_w(th_size[el])
#define TH_H(el)   th_h(th_size[el])

/* ---- spacing ---- */

#define THEME_GUTTER  4         /* left inset for full width content */

/* ---- colours ---- */

#define TH_BG        0x0000
#define TH_FG        0xFFFF
#define TH_DIM       0x6B4D     /* the radios you are not on */
#define TH_SEL_BG    0xFFFF     /* selection inverts */
#define TH_SEL_FG    0x0000
#define TH_HDR_BG    0x4A69     /* menu header: grey, so white means "here" */
#define TH_BAND      0x2124     /* faint fill marking the selected radio */
#define TH_BAR       0xC618     /* signal bar */
#define TH_BAR_TRACK 0x2124
#define TH_BATT_OK   0x2FE6
#define TH_BATT_MID  0xFE60
#define TH_BATT_LOW  0xF9C6

/*
 * Values carry colour; names do not.
 *
 * A settings list is two columns of the same white text, and telling which
 * half you are reading takes a moment every time. Blue for a value, green for
 * one changed since the menu opened, each in a dark form for the white
 * highlight and a light form for everything else -- one blue cannot be legible
 * on both black and white.
 */
#define TH_VALUE       0x3D9F   /* blue on dark */
#define TH_VALUE_INV   0x0011   /* blue on the white highlight */
#define TH_CHANGED     0x07E8   /* green on dark */
#define TH_CHANGED_INV 0x0280   /* green on the white highlight */

#endif /* APP_THEME_H */
