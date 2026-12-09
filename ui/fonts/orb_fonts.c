#include "orb_fonts.h"

#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#endif

#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Zero-Copy LVGL Binary Font (.bin from lv_font_conv --format bin) Reader
 *
 * Reads directly from read-only memory (ESP32-S3 esp_partition_mmap Flash XIP
 * or simulator mapped/buffered assets/fonts/ files) without copying glyph
 * bitmaps or glyph descriptors into RAM/PSRAM.
 *
 * Per-glyph rendering delegates directly to LVGL's own
 * lv_font_get_bitmap_fmt_txt() (supporting plain 1/2/4/8bpp and RLE-compressed
 * bitmaps with prefilter) via a lightweight 1-glyph stack descriptor.
 * ============================================================================ */

#define ORBA_MAGIC   0x4142524Fu /* "ORBA" little-endian */
#define ORBA_VERSION 1u

static inline uint16_t rd_u16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline int16_t rd_i16_le(const uint8_t *p)
{
    return (int16_t)rd_u16_le(p);
}

static inline uint32_t rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

typedef struct {
    const uint8_t *data;
    size_t         size;
    size_t         byte_pos;
    uint8_t        bit_pos; /* 0..7 MSB-first within current byte */
} mem_bit_reader_t;

static inline uint32_t bit_read_u(mem_bit_reader_t *r, uint8_t n_bits)
{
    uint32_t val = 0;
    while (n_bits > 0) {
        if (r->byte_pos >= r->size) {
            return val << n_bits;
        }
        uint8_t avail = (uint8_t)(8u - r->bit_pos);
        uint8_t take = n_bits < avail ? n_bits : avail;
        uint8_t shift = (uint8_t)(avail - take);
        uint8_t mask = (uint8_t)((1u << take) - 1u);
        uint8_t bits = (uint8_t)((r->data[r->byte_pos] >> shift) & mask);
        val = (val << take) | bits;
        r->bit_pos = (uint8_t)(r->bit_pos + take);
        if (r->bit_pos >= 8u) {
            r->bit_pos = 0;
            r->byte_pos++;
        }
        n_bits = (uint8_t)(n_bits - take);
    }
    return val;
}

static inline int32_t bit_read_s(mem_bit_reader_t *r, uint8_t n_bits)
{
    if (n_bits == 0) return 0;
    uint32_t u = bit_read_u(r, n_bits);
    if (u & (1u << (n_bits - 1u))) {
        u |= (~0u << n_bits);
    }
    return (int32_t)u;
}

typedef struct {
    const uint8_t *data_ptr;
    uint32_t       range_start;
    uint16_t       range_length;
    uint16_t       glyph_id_start;
    uint16_t       entries_count;
    uint8_t        format_type;
} orb_bin_cmap_t;

typedef struct {
    const uint8_t *buf;
    size_t         buf_size;

    /* Parsed 'head' metrics */
    uint16_t default_adv_w;
    uint16_t kern_scale;
    uint8_t  index_to_loc_fmt; /* 0: uint16_t, 1: uint32_t */
    uint8_t  glyph_id_fmt;     /* 0: uint8_t,  1: uint16_t */
    uint8_t  adv_w_fmt;        /* 0: integer,  1: 4-bit fractional (x16) */
    uint8_t  bpp;
    uint8_t  xy_bits;
    uint8_t  wh_bits;
    uint8_t  adv_w_bits;
    uint8_t  hdr_nbits;
    uint8_t  compression_id;

    /* 'cmap' subtables (small metadata array; pointers reference mmap directly) */
    orb_bin_cmap_t *cmaps;
    uint32_t        cmap_num;

    /* 'loca' table inside mmap */
    const uint8_t *loca_entries;
    uint32_t       loca_count;

    /* 'glyf' table inside mmap */
    const uint8_t *glyf_base;
    uint32_t       glyf_len;

    /* 'kern' table inside mmap (optional, format 0 pairs or format 3 classes) */
    uint8_t        kern_type; /* 0 = pairs, 3 = classes, 0xFF = none */
    uint32_t       kern_pair_cnt;
    const uint8_t *kern_pair_ids;
    const int8_t  *kern_pair_vals;

    uint16_t       kern_cls_map_len;
    uint8_t        kern_cls_rows;
    uint8_t        kern_cls_cols;
    const uint8_t *kern_cls_left;
    const uint8_t *kern_cls_right;
    const int8_t  *kern_cls_vals;

    bool loaded;
} orb_binfont_dsc_t;

static orb_binfont_dsc_t s_dsc[ORB_FONT_ID_COUNT];

static const char *const s_font_filenames[ORB_FONT_ID_COUNT] = {
    "orb_font_ui_20.bin",
    "orb_font_ui_26.bin",
    "orb_font_ui_36.bin",
    "orb_font_display_76.bin",
};

/* Stub callbacks used before external binary fonts are mounted; immediately
 * return false so LVGL resolves via font->fallback (&lv_font_montserrat_14). */
static bool stub_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc_out,
                               uint32_t letter, uint32_t letter_next)
{
    LV_UNUSED(font);
    LV_UNUSED(dsc_out);
    LV_UNUSED(letter);
    LV_UNUSED(letter_next);
    return false;
}

static const void *stub_get_glyph_bitmap(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    LV_UNUSED(g_dsc);
    LV_UNUSED(draw_buf);
    return NULL;
}

static void binfont_release_glyph(const lv_font_t *font, lv_font_glyph_dsc_t *g_dsc)
{
    LV_UNUSED(font);
    LV_UNUSED(g_dsc);
}

#define ORB_FONT_STUB_INIT(lh, bl, fb) {       \
    .get_glyph_dsc    = stub_get_glyph_dsc,    \
    .get_glyph_bitmap = stub_get_glyph_bitmap, \
    .release_glyph    = binfont_release_glyph, \
    .line_height      = (lh),                  \
    .base_line        = (bl),                  \
    .subpx            = LV_FONT_SUBPX_NONE,    \
    .kerning          = LV_FONT_KERNING_NORMAL,\
    .static_bitmap    = 0,                     \
    .underline_position  = -2,                 \
    .underline_thickness = 1,                  \
    .dsc              = NULL,                  \
    .fallback         = (fb),                  \
    .user_data        = NULL,                  \
}

lv_font_t orb_font_ui_20      = ORB_FONT_STUB_INIT(24, 4,  &lv_font_montserrat_14);
lv_font_t orb_font_ui_26      = ORB_FONT_STUB_INIT(30, 5,  &orb_font_ui_20);
lv_font_t orb_font_ui_36      = ORB_FONT_STUB_INIT(42, 7,  &orb_font_ui_20);
lv_font_t orb_font_display_76 = ORB_FONT_STUB_INIT(78, 12, &orb_font_ui_20);

static lv_font_t *const s_font_objs[ORB_FONT_ID_COUNT] = {
    &orb_font_ui_20,
    &orb_font_ui_26,
    &orb_font_ui_36,
    &orb_font_display_76,
};

/* ---- Lookup Helpers ---- */

static uint32_t binfont_get_gid(const orb_binfont_dsc_t *d, uint32_t letter)
{
    if (letter == 0 || !d || !d->loaded) return 0;

    for (uint32_t i = 0; i < d->cmap_num; i++) {
        const orb_bin_cmap_t *cm = &d->cmaps[i];
        if (letter < cm->range_start) continue;
        uint32_t rcp = letter - cm->range_start;
        if (rcp >= cm->range_length) continue;

        if (cm->format_type == LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY) {
            return cm->glyph_id_start + rcp;
        }
        if (cm->format_type == LV_FONT_FMT_TXT_CMAP_FORMAT0_FULL) {
            if (rcp >= cm->entries_count) continue;
            uint8_t ofs = cm->data_ptr[rcp];
            if (ofs == 0 && rcp != 0) continue;
            return cm->glyph_id_start + ofs;
        }
        if (cm->format_type == LV_FONT_FMT_TXT_CMAP_SPARSE_TINY ||
            cm->format_type == LV_FONT_FMT_TXT_CMAP_SPARSE_FULL) {
            /* Binary search sorted uint16_t unicode_list in mmap buffer */
            uint32_t lo = 0;
            uint32_t hi = cm->entries_count;
            uint16_t key = (uint16_t)rcp;
            while (lo < hi) {
                uint32_t mid = lo + ((hi - lo) >> 1);
                uint16_t v = rd_u16_le(cm->data_ptr + mid * 2u);
                if (v < key) {
                    lo = mid + 1u;
                } else if (v > key) {
                    hi = mid;
                } else {
                    if (cm->format_type == LV_FONT_FMT_TXT_CMAP_SPARSE_TINY) {
                        return cm->glyph_id_start + mid;
                    }
                    const uint8_t *ofs_list = cm->data_ptr + (size_t)cm->entries_count * 2u;
                    return cm->glyph_id_start + rd_u16_le(ofs_list + mid * 2u);
                }
            }
        }
    }
    return 0;
}

static int8_t binfont_get_kern(const orb_binfont_dsc_t *d, uint32_t gid_l, uint32_t gid_r)
{
    if (d->kern_type == 0u && d->kern_pair_cnt > 0u) {
        uint32_t lo = 0;
        uint32_t hi = d->kern_pair_cnt;
        if (d->glyph_id_fmt == 0u) {
            while (lo < hi) {
                uint32_t mid = lo + ((hi - lo) >> 1);
                uint32_t ml = d->kern_pair_ids[mid * 2u];
                uint32_t mr = d->kern_pair_ids[mid * 2u + 1u];
                if (ml < gid_l || (ml == gid_l && mr < gid_r)) lo = mid + 1u;
                else if (ml > gid_l || mr > gid_r) hi = mid;
                else return d->kern_pair_vals[mid];
            }
        } else {
            while (lo < hi) {
                uint32_t mid = lo + ((hi - lo) >> 1);
                uint32_t ml = rd_u16_le(d->kern_pair_ids + mid * 4u);
                uint32_t mr = rd_u16_le(d->kern_pair_ids + mid * 4u + 2u);
                if (ml < gid_l || (ml == gid_l && mr < gid_r)) lo = mid + 1u;
                else if (ml > gid_l || mr > gid_r) hi = mid;
                else return d->kern_pair_vals[mid];
            }
        }
    } else if (d->kern_type == 3u) {
        if (gid_l < d->kern_cls_map_len && gid_r < d->kern_cls_map_len) {
            uint8_t lc = d->kern_cls_left[gid_l];
            uint8_t rc = d->kern_cls_right[gid_r];
            if (lc > 0u && rc > 0u && lc <= d->kern_cls_rows && rc <= d->kern_cls_cols) {
                return d->kern_cls_vals[(uint32_t)(lc - 1u) * d->kern_cls_cols + (uint32_t)(rc - 1u)];
            }
        }
    }
    return 0;
}

static inline uint32_t binfont_loca_offset(const orb_binfont_dsc_t *d, uint32_t gid)
{
    if (d->index_to_loc_fmt == 0u) {
        return rd_u16_le(d->loca_entries + (size_t)gid * 2u);
    }
    return rd_u32_le(d->loca_entries + (size_t)gid * 4u);
}

static bool binfont_decode_glyph_hdr(const orb_binfont_dsc_t *d, uint32_t gid,
                                     uint32_t *adv_w_fp4, int16_t *ofs_x, int16_t *ofs_y,
                                     uint16_t *box_w, uint16_t *box_h,
                                     const uint8_t **glyf_ptr, uint32_t *glyf_bytes)
{
    if (gid == 0 || gid >= d->loca_count) return false;

    uint32_t cur_ofs = binfont_loca_offset(d, gid);
    uint32_t nxt_ofs = (gid + 1u < d->loca_count) ? binfont_loca_offset(d, gid + 1u) : d->glyf_len;
    if (cur_ofs >= d->glyf_len || nxt_ofs < cur_ofs || nxt_ofs > d->glyf_len) {
        return false;
    }

    const uint8_t *gp = d->glyf_base + cur_ofs;
    uint32_t gbytes = nxt_ofs - cur_ofs;

    mem_bit_reader_t br = { .data = gp, .size = gbytes, .byte_pos = 0, .bit_pos = 0 };

    uint32_t adv = (d->adv_w_bits == 0u) ? d->default_adv_w : bit_read_u(&br, d->adv_w_bits);
    if (d->adv_w_fmt == 0u) adv *= 16u;

    int32_t ox = bit_read_s(&br, d->xy_bits);
    int32_t oy = bit_read_s(&br, d->xy_bits);
    uint32_t bw = bit_read_u(&br, d->wh_bits);
    uint32_t bh = bit_read_u(&br, d->wh_bits);

    *adv_w_fp4  = adv;
    *ofs_x      = (int16_t)ox;
    *ofs_y      = (int16_t)oy;
    *box_w      = (uint16_t)bw;
    *box_h      = (uint16_t)bh;
    *glyf_ptr   = gp;
    *glyf_bytes = gbytes;
    return true;
}

/* ---- LVGL Font Callbacks ---- */

static bool binfont_get_glyph_dsc_cb(const lv_font_t *font, lv_font_glyph_dsc_t *dsc_out,
                                     uint32_t unicode_letter, uint32_t unicode_letter_next)
{
    const orb_binfont_dsc_t *d = (const orb_binfont_dsc_t *)font->dsc;
    if (!d || !d->loaded) return false;

    bool is_tab = (unicode_letter == '\t');
    if (is_tab) unicode_letter = ' ';

    uint32_t gid = binfont_get_gid(d, unicode_letter);
    if (gid == 0u) return false;

    uint32_t adv_w_fp4 = 0;
    int16_t  ofs_x = 0, ofs_y = 0;
    uint16_t box_w = 0, box_h = 0;
    const uint8_t *gp = NULL;
    uint32_t gbytes = 0;
    if (!binfont_decode_glyph_hdr(d, gid, &adv_w_fp4, &ofs_x, &ofs_y, &box_w, &box_h, &gp, &gbytes)) {
        return false;
    }

    int8_t kvalue = 0;
    if (d->kern_type != 0xFFu && unicode_letter_next != 0u) {
        uint32_t gid_next = binfont_get_gid(d, unicode_letter_next);
        if (gid_next != 0u) {
            kvalue = binfont_get_kern(d, gid, gid_next);
        }
    }

    int32_t kv = ((int32_t)kvalue * (int32_t)d->kern_scale) >> 4;
    int32_t adv_w = (int32_t)(is_tab ? (adv_w_fp4 * 2u) : adv_w_fp4) + kv;
    if (adv_w < 0) adv_w = 0;
    adv_w = (adv_w + (1 << 3)) >> 4;

    dsc_out->adv_w          = (uint16_t)adv_w;
    dsc_out->box_w          = is_tab ? (uint16_t)(box_w * 2u) : box_w;
    dsc_out->box_h          = box_h;
    dsc_out->ofs_x          = ofs_x;
    dsc_out->ofs_y          = ofs_y;
    dsc_out->stride         = 0;
    dsc_out->format         = (lv_font_glyph_format_t)d->bpp;
    dsc_out->is_placeholder = false;
    dsc_out->gid.index      = gid;
    return true;
}

static const void *binfont_get_glyph_bitmap_cb(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    const lv_font_t *font = g_dsc->resolved_font;
    if (!font || !font->dsc) return NULL;
    const orb_binfont_dsc_t *d = (const orb_binfont_dsc_t *)font->dsc;
    uint32_t gid = g_dsc->gid.index;
    if (gid == 0u || !d->loaded) return NULL;

    uint32_t adv_w_fp4 = 0;
    int16_t  ofs_x = 0, ofs_y = 0;
    uint16_t box_w = 0, box_h = 0;
    const uint8_t *gp = NULL;
    uint32_t gbytes = 0;
    if (!binfont_decode_glyph_hdr(d, gid, &adv_w_fp4, &ofs_x, &ofs_y, &box_w, &box_h, &gp, &gbytes)) {
        return NULL;
    }
    if ((uint32_t)box_w * (uint32_t)box_h == 0u) return NULL;

    uint32_t byte_ofs = (uint32_t)(d->hdr_nbits >> 3);
    uint8_t  bit_rem  = (uint8_t)(d->hdr_nbits & 7u);
    if (byte_ofs >= gbytes) return NULL;

    uint32_t bmp_size = gbytes - byte_ofs;
    const uint8_t *bmp_ptr = gp + byte_ofs;

    /* For non-byte-aligned glyph headers (e.g. 36px has hdr_nbits=35), left-shift
     * this single glyph's compressed bytes into a small temporary buffer so
     * LVGL's RLE decoder sees MSB-aligned bytes. */
    uint8_t  stack_tmp[1024];
    uint8_t *heap_tmp = NULL;
    if (bit_rem != 0u) {
        uint8_t *dst = stack_tmp;
        if (bmp_size > sizeof(stack_tmp)) {
            heap_tmp = (uint8_t *)malloc(bmp_size);
            if (!heap_tmp) return NULL;
            dst = heap_tmp;
        }
        uint8_t rshift = (uint8_t)(8u - bit_rem);
        for (uint32_t i = 0; i + 1u < bmp_size; i++) {
            dst[i] = (uint8_t)((bmp_ptr[i] << bit_rem) | (bmp_ptr[i + 1u] >> rshift));
        }
        dst[bmp_size - 1u] = (uint8_t)(bmp_ptr[bmp_size - 1u] << bit_rem);
        bmp_ptr = dst;
    }

    /* Delegate decompression / A8 conversion directly to LVGL's fmt_txt engine */
    lv_font_fmt_txt_glyph_dsc_t tmp_gdsc[2];
    memset(tmp_gdsc, 0, sizeof(tmp_gdsc));
    tmp_gdsc[1].bitmap_index = 0;
    tmp_gdsc[1].adv_w        = adv_w_fp4;
    tmp_gdsc[1].box_w        = box_w;
    tmp_gdsc[1].box_h        = box_h;
    tmp_gdsc[1].ofs_x        = ofs_x;
    tmp_gdsc[1].ofs_y        = ofs_y;

    lv_font_fmt_txt_dsc_t tmp_fdsc;
    memset(&tmp_fdsc, 0, sizeof(tmp_fdsc));
    tmp_fdsc.glyph_bitmap  = bmp_ptr;
    tmp_fdsc.glyph_dsc     = tmp_gdsc;
    tmp_fdsc.bpp           = d->bpp;
    tmp_fdsc.bitmap_format = d->compression_id;
    tmp_fdsc.stride        = 0;

    lv_font_t tmp_font = *font;
    tmp_font.dsc = &tmp_fdsc;

    lv_font_glyph_dsc_t tmp_req = *g_dsc;
    tmp_req.resolved_font  = &tmp_font;
    tmp_req.gid.index      = 1u;
    tmp_req.req_raw_bitmap = 0u;

    const void *res = lv_font_get_bitmap_fmt_txt(&tmp_req, draw_buf);
    if (heap_tmp) free(heap_tmp);
    return res;
}

/* ---- Binary Font Parser ---- */

static bool check_table_tag(const uint8_t *buf, size_t buf_size, uint32_t ofs,
                            const char tag[4], uint32_t *out_len)
{
    if (ofs + 8u > buf_size) return false;
    uint32_t len = rd_u32_le(buf + ofs);
    if (memcmp(buf + ofs + 4u, tag, 4u) != 0) return false;
    if (len < 8u || ofs + len > buf_size) return false;
    *out_len = len;
    return true;
}

static void free_binfont_dsc(orb_binfont_dsc_t *d)
{
    if (d->cmaps) {
        free(d->cmaps);
        d->cmaps = NULL;
    }
    memset(d, 0, sizeof(*d));
    d->kern_type = 0xFFu;
}

bool orb_fonts_load_buffer(orb_font_id_t id, const uint8_t *data, size_t size)
{
    if (id < 0 || id >= ORB_FONT_ID_COUNT || !data || size < 48u) {
        return false;
    }

    orb_binfont_dsc_t *d = &s_dsc[id];
    free_binfont_dsc(d);

    /* 1. 'head' table */
    uint32_t head_len = 0;
    if (!check_table_tag(data, size, 0u, "head", &head_len) || head_len < 48u) {
        return false;
    }

    const uint8_t *h = data + 8u;
    uint16_t tables_count     = rd_u16_le(h + 4u);
    uint16_t ascent           = rd_u16_le(h + 8u);
    int16_t  descent          = rd_i16_le(h + 10u);
    uint16_t default_adv_w    = rd_u16_le(h + 22u);
    uint16_t kern_scale       = rd_u16_le(h + 24u);
    uint8_t  index_to_loc_fmt = h[26u];
    uint8_t  glyph_id_fmt     = h[27u];
    uint8_t  adv_w_fmt        = h[28u];
    uint8_t  bpp              = h[29u];
    uint8_t  xy_bits          = h[30u];
    uint8_t  wh_bits          = h[31u];
    uint8_t  adv_w_bits       = h[32u];
    uint8_t  compression_id   = h[33u];
    uint8_t  subpx_mode       = h[34u];
    int16_t  underline_pos    = rd_i16_le(h + 36u);
    uint16_t underline_thick  = rd_u16_le(h + 38u);

    if (index_to_loc_fmt > 1u || glyph_id_fmt > 1u ||
        (bpp != 1u && bpp != 2u && bpp != 4u && bpp != 8u)) {
        return false;
    }

    /* 2. 'cmap' table */
    uint32_t cmap_start = head_len;
    uint32_t cmap_len = 0;
    if (!check_table_tag(data, size, cmap_start, "cmap", &cmap_len) || cmap_len < 12u) {
        return false;
    }
    uint32_t cmap_num = rd_u32_le(data + cmap_start + 8u);
    if (cmap_num == 0u || 12u + cmap_num * 16u > cmap_len) {
        return false;
    }

    orb_bin_cmap_t *cmaps = (orb_bin_cmap_t *)calloc(cmap_num, sizeof(orb_bin_cmap_t));
    if (!cmaps) return false;

    for (uint32_t i = 0; i < cmap_num; i++) {
        const uint8_t *e = data + cmap_start + 12u + i * 16u;
        uint32_t data_ofs     = rd_u32_le(e + 0u);
        uint32_t range_start  = rd_u32_le(e + 4u);
        uint16_t range_length = rd_u16_le(e + 8u);
        uint16_t gid_start    = rd_u16_le(e + 10u);
        uint16_t entries_cnt  = rd_u16_le(e + 12u);
        uint8_t  fmt_type     = e[14u];

        size_t need_bytes = 0;
        if (fmt_type == LV_FONT_FMT_TXT_CMAP_FORMAT0_FULL) {
            need_bytes = entries_cnt;
        } else if (fmt_type == LV_FONT_FMT_TXT_CMAP_SPARSE_TINY) {
            need_bytes = (size_t)entries_cnt * 2u;
        } else if (fmt_type == LV_FONT_FMT_TXT_CMAP_SPARSE_FULL) {
            need_bytes = (size_t)entries_cnt * 4u;
        } else if (fmt_type != LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY) {
            free(cmaps);
            return false;
        }
        if (need_bytes > 0u && (size_t)data_ofs + need_bytes > cmap_len) {
            free(cmaps);
            return false;
        }

        cmaps[i].data_ptr       = (need_bytes > 0u) ? (data + cmap_start + data_ofs) : NULL;
        cmaps[i].range_start    = range_start;
        cmaps[i].range_length   = range_length;
        cmaps[i].glyph_id_start = gid_start;
        cmaps[i].entries_count  = entries_cnt;
        cmaps[i].format_type    = fmt_type;
    }

    /* 3. 'loca' table */
    uint32_t loca_start = cmap_start + cmap_len;
    uint32_t loca_len = 0;
    if (!check_table_tag(data, size, loca_start, "loca", &loca_len) || loca_len < 12u) {
        free(cmaps);
        return false;
    }
    uint32_t loca_count = rd_u32_le(data + loca_start + 8u);
    size_t loca_entry_sz = (index_to_loc_fmt == 0u) ? 2u : 4u;
    if (12u + (size_t)loca_count * loca_entry_sz > loca_len) {
        free(cmaps);
        return false;
    }

    /* 4. 'glyf' table */
    uint32_t glyf_start = loca_start + loca_len;
    uint32_t glyf_len = 0;
    if (!check_table_tag(data, size, glyf_start, "glyf", &glyf_len)) {
        free(cmaps);
        return false;
    }

    /* 5. Optional 'kern' table */
    d->kern_type = 0xFFu;
    if (tables_count >= 4u) {
        uint32_t kern_start = glyf_start + glyf_len;
        uint32_t kern_len = 0;
        if (check_table_tag(data, size, kern_start, "kern", &kern_len) && kern_len >= 12u) {
            uint8_t kfmt = data[kern_start + 8u];
            if (kfmt == 0u && kern_len >= 16u) {
                uint32_t cnt = rd_u32_le(data + kern_start + 12u);
                size_t ids_sz = (glyph_id_fmt == 0u) ? (size_t)cnt * 2u : (size_t)cnt * 4u;
                if (16u + ids_sz + cnt <= kern_len) {
                    d->kern_type      = 0u;
                    d->kern_pair_cnt  = cnt;
                    d->kern_pair_ids  = data + kern_start + 16u;
                    d->kern_pair_vals = (const int8_t *)(data + kern_start + 16u + ids_sz);
                }
            } else if (kfmt == 3u && kern_len >= 16u) {
                uint16_t map_len = rd_u16_le(data + kern_start + 12u);
                uint8_t  rows    = data[kern_start + 14u];
                uint8_t  cols    = data[kern_start + 15u];
                size_t   vals_sz = (size_t)rows * (size_t)cols;
                if (16u + (size_t)map_len * 2u + vals_sz <= kern_len) {
                    d->kern_type        = 3u;
                    d->kern_cls_map_len = map_len;
                    d->kern_cls_rows    = rows;
                    d->kern_cls_cols    = cols;
                    d->kern_cls_left    = data + kern_start + 16u;
                    d->kern_cls_right   = data + kern_start + 16u + map_len;
                    d->kern_cls_vals    = (const int8_t *)(data + kern_start + 16u + (size_t)map_len * 2u);
                }
            }
        }
    }

    d->buf              = data;
    d->buf_size         = size;
    d->default_adv_w    = default_adv_w;
    d->kern_scale       = kern_scale;
    d->index_to_loc_fmt = index_to_loc_fmt;
    d->glyph_id_fmt     = glyph_id_fmt;
    d->adv_w_fmt        = adv_w_fmt;
    d->bpp              = bpp;
    d->xy_bits          = xy_bits;
    d->wh_bits          = wh_bits;
    d->adv_w_bits       = adv_w_bits;
    d->hdr_nbits        = (uint8_t)(adv_w_bits + 2u * xy_bits + 2u * wh_bits);
    d->compression_id   = compression_id;
    d->cmaps            = cmaps;
    d->cmap_num         = cmap_num;
    d->loca_entries     = data + loca_start + 12u;
    d->loca_count       = loca_count;
    d->glyf_base        = data + glyf_start;
    d->glyf_len         = glyf_len;
    d->loaded           = true;

    lv_font_t *f = s_font_objs[id];
    f->get_glyph_dsc       = binfont_get_glyph_dsc_cb;
    f->get_glyph_bitmap    = binfont_get_glyph_bitmap_cb;
    f->release_glyph       = binfont_release_glyph;
    f->line_height         = (int32_t)ascent - (int32_t)descent;
    f->base_line           = -(int32_t)descent;
    f->subpx               = subpx_mode;
    f->kerning             = LV_FONT_KERNING_NORMAL;
    f->static_bitmap       = 0;
    f->underline_position  = (int8_t)underline_pos;
    f->underline_thickness = (int8_t)underline_thick;
    f->dsc                 = d;

    orb_fonts_apply_fallbacks();
    return true;
}

/* ---- ORBA v1 Pack Loader ---- */

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
#ifdef ESP_PLATFORM
    return esp_rom_crc32_le(0u, data, (uint32_t)len);
#else
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
#endif
}

bool orb_fonts_init_from_pack(const uint8_t *pack_data, size_t pack_size)
{
    if (!pack_data || pack_size < 20u) return false;

    uint32_t magic      = rd_u32_le(pack_data + 0u);
    uint32_t version    = rd_u32_le(pack_data + 4u);
    uint32_t file_count = rd_u32_le(pack_data + 8u);
    uint32_t total_size = rd_u32_le(pack_data + 12u);
    uint32_t expect_crc = rd_u32_le(pack_data + 16u);

    if (magic != ORBA_MAGIC || version != ORBA_VERSION) return false;
    if (total_size < 20u || total_size > pack_size) return false;
    if (20u + (size_t)file_count * 40u > total_size) return false;

    uint32_t actual_crc = crc32_ieee(pack_data + 20u, total_size - 20u);
    if (actual_crc != expect_crc) return false;

    for (uint32_t i = 0; i < file_count; i++) {
        const uint8_t *e = pack_data + 20u + (size_t)i * 40u;
        char name[33];
        memcpy(name, e, 32u);
        name[32] = '\0';
        uint32_t ofs = rd_u32_le(e + 32u);
        uint32_t sz  = rd_u32_le(e + 36u);
        if (ofs > total_size || sz > total_size - ofs) return false;

        for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
            if (strcmp(name, s_font_filenames[id]) == 0) {
                (void)orb_fonts_load_buffer((orb_font_id_t)id, pack_data + ofs, sz);
                break;
            }
        }
    }

    orb_fonts_apply_fallbacks();
    return orb_fonts_is_ready();
}

void orb_fonts_apply_fallbacks(void)
{
    orb_font_ui_20.fallback      = &lv_font_montserrat_14;
    orb_font_ui_26.fallback      = &orb_font_ui_20;
    orb_font_ui_36.fallback      = &orb_font_ui_20;
    orb_font_display_76.fallback = &orb_font_ui_20;
}

bool orb_fonts_is_ready(void)
{
    for (int i = 0; i < ORB_FONT_ID_COUNT; i++) {
        if (!s_dsc[i].loaded) return false;
    }
    return true;
}

const char *orb_fonts_filename(orb_font_id_t id)
{
    if (id < 0 || id >= ORB_FONT_ID_COUNT) return NULL;
    return s_font_filenames[id];
}

void orb_fonts_deinit(void)
{
    for (int i = 0; i < ORB_FONT_ID_COUNT; i++) {
        free_binfont_dsc(&s_dsc[i]);
        lv_font_t *f = s_font_objs[i];
        f->get_glyph_dsc    = stub_get_glyph_dsc;
        f->get_glyph_bitmap = stub_get_glyph_bitmap;
        f->dsc              = NULL;
    }
    orb_fonts_apply_fallbacks();
}
