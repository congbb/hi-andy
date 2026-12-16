/*******************************************************************************
 * Size: 9 px
 * Bpp: 4
 * Opts: --bpp 4 --size 9 --font Inter_18pt-Bold.ttf -r 0x30-0x39 --format lvgl --lv-font-name qd_n9 --no-compress -o qd_n9.c
 ******************************************************************************/

#ifdef LV_LVGL_H_INCLUDE_SIMPLE
#include "lvgl.h"
#else
#include "lvgl/lvgl.h"
#endif

#ifndef QD_N9
#define QD_N9 1
#endif

#if QD_N9

/*-----------------
 *    BITMAPS
 *----------------*/

/*Store the image of the glyphs*/
static LV_ATTRIBUTE_LARGE_CONST const uint8_t glyph_bitmap[] = {
    /* U+0030 "0" */
    0x7, 0xef, 0x70, 0x3f, 0x55, 0xf4, 0x8d, 0x0,
    0xc8, 0x9b, 0x0, 0xba, 0x8d, 0x0, 0xc8, 0x3f,
    0x55, 0xf4, 0x7, 0xef, 0x70,

    /* U+0031 "1" */
    0x1b, 0xf3, 0xa9, 0xf3, 0x11, 0xf3, 0x1, 0xf3,
    0x1, 0xf3, 0x1, 0xf3, 0x1, 0xf3,

    /* U+0032 "2" */
    0xa, 0xfe, 0x50, 0x6e, 0x28, 0xf0, 0x22, 0x4,
    0xf0, 0x0, 0x1d, 0x80, 0x1, 0xda, 0x0, 0x2d,
    0xc2, 0x20, 0x8f, 0xff, 0xf2,

    /* U+0033 "3" */
    0x9, 0xfe, 0x60, 0x5f, 0x26, 0xf1, 0x0, 0x5,
    0xf0, 0x0, 0xdf, 0x80, 0x0, 0x4, 0xf4, 0x7e,
    0x35, 0xf4, 0xa, 0xfe, 0x80,

    /* U+0034 "4" */
    0x0, 0x2f, 0xd0, 0x0, 0xae, 0xd0, 0x3, 0xf7,
    0xd0, 0xb, 0x86, 0xd0, 0x4f, 0x16, 0xd0, 0x9f,
    0xff, 0xfa, 0x12, 0x28, 0xe1,

    /* U+0035 "5" */
    0x3f, 0xff, 0xd0, 0x5e, 0x22, 0x10, 0x6e, 0xcd,
    0x40, 0x39, 0x28, 0xf0, 0x11, 0x2, 0xf2, 0x7e,
    0x28, 0xf0, 0xa, 0xfe, 0x40,

    /* U+0036 "6" */
    0x6, 0xee, 0x60, 0x3f, 0x66, 0xf1, 0x8d, 0x0,
    0x51, 0x9c, 0xcf, 0xa0, 0x9f, 0x22, 0xf5, 0x4f,
    0x33, 0xf4, 0x7, 0xef, 0x80,

    /* U+0037 "7" */
    0xbf, 0xff, 0xe1, 0x22, 0xcb, 0x0, 0x2f, 0x30,
    0xa, 0xc0, 0x1, 0xf5, 0x0, 0x8d, 0x0, 0x1f,
    0x60, 0x0,

    /* U+0038 "8" */
    0x9, 0xfe, 0x60, 0x5f, 0x25, 0xf1, 0x3f, 0x25,
    0xf1, 0xb, 0xff, 0x80, 0x7e, 0x13, 0xf3, 0x8e,
    0x13, 0xf5, 0x1a, 0xfe, 0x90,

    /* U+0039 "9" */
    0x9, 0xfe, 0x50, 0x6f, 0x37, 0xf1, 0x9b, 0x1,
    0xf5, 0x7e, 0x16, 0xf6, 0xb, 0xfa, 0xf4, 0x5a,
    0x37, 0xe0, 0xb, 0xfd, 0x40
};


/*---------------------
 *  GLYPH DESCRIPTION
 *--------------------*/

static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {
    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0} /* id = 0 reserved */,
    {.bitmap_index = 0, .adv_w = 96, .box_w = 6, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 21, .adv_w = 61, .box_w = 4, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 35, .adv_w = 90, .box_w = 6, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 56, .adv_w = 92, .box_w = 6, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 77, .adv_w = 97, .box_w = 6, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 98, .adv_w = 89, .box_w = 6, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 119, .adv_w = 93, .box_w = 6, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 140, .adv_w = 83, .box_w = 5, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 158, .adv_w = 93, .box_w = 6, .box_h = 7, .ofs_x = 0, .ofs_y = 0},
    {.bitmap_index = 179, .adv_w = 93, .box_w = 6, .box_h = 7, .ofs_x = 0, .ofs_y = 0}
};

/*---------------------
 *  CHARACTER MAPPING
 *--------------------*/



/*Collect the unicode lists and glyph_id offsets*/
static const lv_font_fmt_txt_cmap_t cmaps[] =
{
    {
        .range_start = 48, .range_length = 10, .glyph_id_start = 1,
        .unicode_list = NULL, .glyph_id_ofs_list = NULL, .list_length = 0, .type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY
    }
};

/*-----------------
 *    KERNING
 *----------------*/


/*Pair left and right glyphs for kerning*/
static const uint8_t kern_pair_glyph_ids[] =
{
    1, 8,
    3, 5,
    5, 2,
    5, 8,
    6, 2,
    8, 1,
    8, 4,
    8, 5,
    8, 6,
    8, 7,
    8, 8,
    8, 9,
    8, 10,
    10, 8
};

/* Kerning between the respective left and right glyphs
 * 4.4 format which needs to scaled with `kern_scale`*/
static const int8_t kern_pair_values[] =
{
    -3, -2, -6, -2, -1, -2, -2, -8,
    -1, -2, 3, -2, -1, -3
};

/*Collect the kern pair's data in one place*/
static const lv_font_fmt_txt_kern_pair_t kern_pairs =
{
    .glyph_ids = kern_pair_glyph_ids,
    .values = kern_pair_values,
    .pair_cnt = 14,
    .glyph_ids_size = 0
};

/*--------------------
 *  ALL CUSTOM DATA
 *--------------------*/

#if LVGL_VERSION_MAJOR == 8
/*Store all the custom data of the font*/
static  lv_font_fmt_txt_glyph_cache_t cache;
#endif

#if LVGL_VERSION_MAJOR >= 8
static const lv_font_fmt_txt_dsc_t font_dsc = {
#else
static lv_font_fmt_txt_dsc_t font_dsc = {
#endif
    .glyph_bitmap = glyph_bitmap,
    .glyph_dsc = glyph_dsc,
    .cmaps = cmaps,
    .kern_dsc = &kern_pairs,
    .kern_scale = 16,
    .cmap_num = 1,
    .bpp = 4,
    .kern_classes = 0,
    .bitmap_format = 0,
#if LVGL_VERSION_MAJOR == 8
    .cache = &cache
#endif
};



/*-----------------
 *  PUBLIC FONT
 *----------------*/

/*Initialize a public general font descriptor*/
#if LVGL_VERSION_MAJOR >= 8
const lv_font_t qd_n9 = {
#else
lv_font_t qd_n9 = {
#endif
    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,    /*Function pointer to get glyph's data*/
    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,    /*Function pointer to get glyph's bitmap*/
    .line_height = 7,          /*The maximum line height required by the font*/
    .base_line = 0,             /*Baseline measured from the bottom of the line*/
#if !(LVGL_VERSION_MAJOR == 6 && LVGL_VERSION_MINOR == 0)
    .subpx = LV_FONT_SUBPX_NONE,
#endif
#if LV_VERSION_CHECK(7, 4, 0) || LVGL_VERSION_MAJOR >= 8
    .underline_position = -1,
    .underline_thickness = 1,
#endif
    .dsc = &font_dsc,          /*The custom font data. Will be accessed by `get_glyph_bitmap/dsc` */
#if LV_VERSION_CHECK(8, 2, 0) || LVGL_VERSION_MAJOR >= 9
    .fallback = NULL,
#endif
    .user_data = NULL,
};



#endif /*#if QD_N9*/

