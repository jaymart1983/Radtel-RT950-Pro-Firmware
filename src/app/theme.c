/*
 * theme.c - the size ladder, and the sizes each element is drawn at.
 *
 * See theme.h for why these are variables rather than constants.
 */

#include "app/theme.h"

/*
 * The ladder.
 *
 * Mostly derived from the large face rather than the small one, because
 * scaling has more to work with when it starts from more pixels: the 13x24
 * face reduced to 9x18 still has recognisable letterforms, while the 6x16 one
 * enlarged to the same size is a block of stairs.
 *
 * Size 2 is the stored small face rather than a scaled large one. At that size
 * the real glyphs, drawn by a human for 6 pixels, beat anything an algorithm
 * gets to by throwing pixels away.
 */
typedef struct {
    font_id_t font;
    uint8_t   num, den;
} th_face_t;

static const th_face_t faces[TH_SZ_COUNT] = {
    { FONT_LARGE,  1, 2 },      /*  1:  6 x 12  */
    { FONT_MEDIUM, 1, 1 },      /*  2:  6 x 16  */
    { FONT_LARGE,  5, 8 },      /*  3:  8 x 15  */
    { FONT_LARGE,  3, 4 },      /*  4:  9 x 18  */
    { FONT_LARGE,  7, 8 },      /*  5: 11 x 21  */
    { FONT_LARGE,  1, 1 },      /*  6: 13 x 24  */
    { FONT_LARGE,  9, 8 },      /*  7: 14 x 27  */
    { FONT_LARGE,  5, 4 },      /*  8: 16 x 30  */
    { FONT_LARGE,  3, 2 },      /*  9: 19 x 36  */
    { FONT_LARGE,  7, 4 },      /* 10: 22 x 42  */
    { FONT_LARGE,  2, 1 },      /* 11: 26 x 48  */
};

uint8_t th_size[TH_EL_COUNT] = {
    [TH_EL_INFO]   = 4,         /*  9 x 18 */
    [TH_EL_MAIN]   = 7,         /* 14 x 27 */
    [TH_EL_SUB]    = 4,         /*  9 x 18 */
    [TH_EL_LIST]   = 6,         /* 13 x 24 */
    [TH_EL_BOTTOM] = 6,
};

const char *const th_el_name[TH_EL_COUNT] = {
    "Info bar",
    "Radio name",
    "Radio lines",
    "Menu text",
    "Action bar",
};

static const th_face_t *face_of(uint8_t size)
{
    if (size < TH_SZ_MIN) size = TH_SZ_MIN;
    if (size > TH_SZ_MAX) size = TH_SZ_MAX;
    return &faces[size - TH_SZ_MIN];
}

uint8_t th_w(uint8_t size)
{
    const th_face_t *f = face_of(size);
    uint8_t w = (uint8_t)((font_get_info(f->font)->char_width * f->num) / f->den);

    /* The scaled renderer puts air after every glyph, so the cell a caller has
     * to budget for is wider than the scaled glyph. Leaving it out made every
     * fit check optimistic by a pixel or two per character. */
    if (f->num == f->den)
        return w;
    return (uint8_t)(w + ((w >= 9u) ? 2u : 1u));
}

uint8_t th_h(uint8_t size)
{
    const th_face_t *f = face_of(size);
    return (uint8_t)((font_get_info(f->font)->char_height * f->num) / f->den);
}

uint16_t th_text_w(uint8_t size, const char *str)
{
    uint16_t n = 0;
    while (str[n]) n++;
    return (uint16_t)(n * th_w(size));
}

void th_draw(uint8_t size, uint16_t x, uint16_t y, const char *str,
             uint16_t fg, uint16_t bg)
{
    const th_face_t *f = face_of(size);

    if (f->num == f->den)
        font_draw_string(f->font, x, y, str, fg, bg);
    else
        font_draw_string_scaled(f->font, x, y, str, fg, bg, f->num, f->den);
}

void th_draw_prop(uint8_t size, uint16_t x, uint16_t y, const char *str,
                  uint16_t fg, uint16_t bg)
{
    const th_face_t *f = face_of(size);

    if (f->num == f->den)
        font_draw_string_prop(f->font, x, y, str, fg, bg);
    else
        font_draw_string_scaled_prop(f->font, x, y, str, fg, bg, f->num, f->den);
}

uint16_t th_text_w_prop(uint8_t size, const char *str)
{
    const th_face_t *f = face_of(size);

    if (f->num == f->den)
        return font_string_width_prop(f->font, str);
    return font_string_width_scaled_prop(f->font, str, f->num, f->den);
}
