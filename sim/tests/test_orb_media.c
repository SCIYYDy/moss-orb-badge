#include "orb_test.h"
#include "media/orb_media.h"
#include "orb_platform_fs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void put_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* Write a handcrafted raw ORBM file with valid IEEE CRC32 to test header/index edge cases */
static bool write_raw_with_crc(const char *path, const uint8_t *body, size_t body_len)
{
    orb_fs_file_t *f = orb_platform_fs_open(path, "wb");
    if (!f) return false;
    bool ok = (body_len == 0) || (orb_platform_fs_write(f, body, body_len) == body_len);
    uint8_t crc_raw[4];
    put_u32_le(crc_raw, orb_media_crc32(body, body_len));
    ok = ok && (orb_platform_fs_write(f, crc_raw, 4) == 4);
    ok = orb_platform_fs_close(f) && ok;
    return ok;
}

static void test_crc32_ieee_vector(void)
{
    const char *vec = "123456789";
    uint32_t crc = orb_media_crc32(vec, strlen(vec));
    ORB_TEST_CHECK(crc == 0xCBF43926u);

    /* Streaming update must match single-shot */
    uint32_t st = orb_media_crc32_init();
    st = orb_media_crc32_update(st, vec, 4);
    st = orb_media_crc32_update(st, vec + 4, 5);
    ORB_TEST_CHECK(orb_media_crc32_final(st) == 0xCBF43926u);
}

static void test_meta_json_defaults_and_unknown_fields(void)
{
    /* Empty object -> exact finalized v5 defaults */
    orb_media_meta_t m;
    ORB_TEST_EQ_INT(orb_media_parse_meta_json("{}", 2, &m), ORB_MEDIA_OK);
    ORB_TEST_CHECK(m.fx.enabled == true);
    ORB_TEST_CHECK(m.fx.wind.on == false);
    ORB_TEST_EQ_INT(m.fx.wind.mode, ORB_FX_WIND_FIELD);
    ORB_TEST_NEAR(m.fx.wind.amp, 4.0f, 1e-3);
    ORB_TEST_NEAR(m.fx.wind.wavelength, 150.0f, 1e-3);
    ORB_TEST_NEAR(m.fx.wind.speed, 0.8f, 1e-3);
    ORB_TEST_NEAR(m.fx.wind.anchor, 0.6f, 1e-3);
    ORB_TEST_CHECK(m.fx.ribbons.on == true);
    ORB_TEST_EQ_INT(m.fx.ribbons.alg, ORB_FX_RIBBON_V5);
    ORB_TEST_NEAR(m.fx.ribbons.feather, 1.5f, 1e-3);
    ORB_TEST_NEAR(m.fx.ribbons.amp, 8.0f, 1e-3);
    ORB_TEST_NEAR(m.fx.ribbons.radius, 12.0f, 1e-3);
    ORB_TEST_NEAR(m.fx.ribbons.wavelength, 200.0f, 1e-3);
    ORB_TEST_NEAR(m.fx.ribbons.speed, 0.5f, 1e-3);
    ORB_TEST_EQ_INT(m.fx.ribbons.stroke_count, 0);
    ORB_TEST_CHECK(m.fx.sheen.on == true);
    ORB_TEST_EQ_INT(m.fx.sheen.style, ORB_FX_SHEEN_HOLO);
    ORB_TEST_NEAR(m.fx.sheen.strength, 0.26f, 1e-3);
    ORB_TEST_NEAR(m.fx.sheen.width, 0.45f, 1e-3);
    ORB_TEST_CHECK(m.fx.sheen.gyro == true);
    ORB_TEST_CHECK(m.fx.sheen.auto_sweep == true);
    ORB_TEST_CHECK(m.fx.fog.on == true);
    ORB_TEST_NEAR(m.fx.fog.density, 0.5f, 1e-3);
    ORB_TEST_CHECK(m.fx.fog.color_rgb == 0xFFF6ECu);
    ORB_TEST_CHECK(m.fx.particles.on == true);
    ORB_TEST_EQ_INT(m.fx.particles.type, ORB_FX_PARTICLE_DUST);
    ORB_TEST_CHECK(m.fx.particles.color_rgb == 0xFFD68Cu);
    ORB_TEST_EQ_INT(m.fx.particles.count, 40);
    ORB_TEST_EQ_INT(m.fx.particles.dir, ORB_FX_DIR_UP);
    ORB_TEST_CHECK(m.fx.parallax.on == true);
    ORB_TEST_NEAR(m.fx.parallax.depth, 1.0f, 1e-3);

    /* Partial JSON with unknown nested keys & strokes */
    const char *sample =
        "{"
        "\"source\":\"generate\","
        "\"title\":\"月下竹林剑客\","
        "\"preset\":\"xianxia\","
        "\"future_field\":{\"a\":[1,2,{\"nested\":true}],\"b\":\"ignored\"},"
        "\"fx\":{"
            "\"enabled\":true,"
            "\"wind\":{\"mode\":\"row\",\"amp\":6.5,\"extra\":123},"
            "\"ribbons\":{\"alg\":\"v5\",\"feather\":1.25,\"strokes\":[[[218,109],[273,127],[452,134]]]},"
            "\"sheen\":{\"style\":\"gold\",\"gyro\":false},"
            "\"fog\":{\"color\":\"#112233\"},"
            "\"particles\":{\"type\":\"ember\",\"color\":\"#ff5a1f\",\"count\":24,\"dir\":\"down\"},"
            "\"unknown_fx\":[true,false,null]"
        "}"
        "}";
    ORB_TEST_EQ_INT(orb_media_parse_meta_json(sample, strlen(sample), &m), ORB_MEDIA_OK);
    ORB_TEST_EQ_STR(m.source, "generate");
    ORB_TEST_EQ_STR(m.title, "月下竹林剑客");
    ORB_TEST_EQ_STR(m.preset, "xianxia");
    ORB_TEST_EQ_INT(m.fx.wind.mode, ORB_FX_WIND_ROW);
    ORB_TEST_NEAR(m.fx.wind.amp, 6.5f, 1e-3);
    ORB_TEST_NEAR(m.fx.wind.wavelength, 150.0f, 1e-3);
    ORB_TEST_EQ_INT(m.fx.ribbons.alg, ORB_FX_RIBBON_V5);
    ORB_TEST_NEAR(m.fx.ribbons.feather, 1.25f, 1e-3);
    ORB_TEST_EQ_INT(m.fx.ribbons.stroke_count, 1);
    ORB_TEST_EQ_INT(m.fx.ribbons.strokes[0].count, 3);
    ORB_TEST_NEAR(m.fx.ribbons.strokes[0].pts[0].x, 218.0f, 1e-3);
    ORB_TEST_NEAR(m.fx.ribbons.strokes[0].pts[2].y, 134.0f, 1e-3);
    ORB_TEST_EQ_INT(m.fx.sheen.style, ORB_FX_SHEEN_GOLD);
    ORB_TEST_CHECK(m.fx.sheen.gyro == false);
    ORB_TEST_CHECK(m.fx.sheen.auto_sweep == true);
    ORB_TEST_CHECK(m.fx.fog.color_rgb == 0x112233u);
    ORB_TEST_EQ_INT(m.fx.particles.type, ORB_FX_PARTICLE_EMBER);
    ORB_TEST_CHECK(m.fx.particles.color_rgb == 0xFF5A1Fu);
    ORB_TEST_EQ_INT(m.fx.particles.count, 24);
    ORB_TEST_EQ_INT(m.fx.particles.dir, ORB_FX_DIR_DOWN);

    /* Round-trip serialize -> parse */
    char buf[4096];
    size_t n = orb_media_format_meta_json(&m, buf, sizeof(buf));
    ORB_TEST_CHECK(n > 0 && n < sizeof(buf));
    orb_media_meta_t m2;
    ORB_TEST_EQ_INT(orb_media_parse_meta_json(buf, n, &m2), ORB_MEDIA_OK);
    ORB_TEST_EQ_STR(m2.title, m.title);
    ORB_TEST_EQ_STR(m2.preset, "xianxia");
    ORB_TEST_EQ_INT(m2.fx.ribbons.alg, ORB_FX_RIBBON_V5);
    ORB_TEST_NEAR(m2.fx.ribbons.feather, 1.25f, 1e-3);
    ORB_TEST_EQ_INT(m2.fx.ribbons.stroke_count, 1);
    ORB_TEST_EQ_INT(m2.fx.ribbons.strokes[0].count, 3);
    ORB_TEST_EQ_INT(m2.fx.particles.count, 24);
}

static void test_single_and_multiframe_roundtrip(void)
{
    uint8_t f0[1024], f1[1536], f2[2048];
    for (size_t i = 0; i < sizeof(f0); i++) f0[i] = (uint8_t)(i * 3u + 1u);
    for (size_t i = 0; i < sizeof(f1); i++) f1[i] = (uint8_t)(i * 7u + 5u);
    for (size_t i = 0; i < sizeof(f2); i++) f2[i] = (uint8_t)(i * 11u + 9u);

    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    snprintf(meta.source, sizeof(meta.source), "generate");
    snprintf(meta.title, sizeof(meta.title), "赛博霓虹少女");
    snprintf(meta.preset, sizeof(meta.preset), "cyber");
    meta.fx.ribbons.stroke_count = 1;
    meta.fx.ribbons.strokes[0].count = 2;
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){100.0f, 120.0f};
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){300.0f, 160.0f};

    ORB_TEST_EQ_INT(orb_media_write_single("/media/single.orbm", &meta, f0, sizeof(f0)), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/single.orbm"), ORB_MEDIA_OK);

    orb_media_reader_t r;
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/single.orbm", true), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(r.header.frame_count, 1);
    ORB_TEST_EQ_INT(r.header.fps_x100, 0);
    ORB_TEST_EQ_INT(r.header.width, 512);
    ORB_TEST_EQ_INT(r.header.height, 512);
    ORB_TEST_EQ_STR(r.meta.preset, "cyber");
    ORB_TEST_EQ_INT(r.meta.fx.ribbons.stroke_count, 1);

    uint8_t out[4096];
    size_t got = 0;
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 0, out, sizeof(out), &got), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(got, sizeof(f0));
    ORB_TEST_EQ_INT(memcmp(out, f0, sizeof(f0)), 0);
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 1, out, sizeof(out), &got), ORB_MEDIA_ERR_RANGE);
    /* Output buffer smaller than frame size -> ORB_MEDIA_ERR_RANGE */
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 0, out, sizeof(f0) - 1, &got), ORB_MEDIA_ERR_RANGE);
    orb_media_close(&r);

    orb_media_frame_slice_t slices[3] = {
        { f0, sizeof(f0) },
        { f1, sizeof(f1) },
        { f2, sizeof(f2) },
    };
    ORB_TEST_EQ_INT(orb_media_write_frames("/media/anim.orbm", 1500, &meta, slices, 3), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/anim.orbm"), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/anim.orbm", true), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(r.header.frame_count, 3);
    ORB_TEST_EQ_INT(r.header.fps_x100, 1500);
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 0, out, sizeof(out), &got), ORB_MEDIA_OK);
    ORB_TEST_CHECK(got == sizeof(f0) && memcmp(out, f0, sizeof(f0)) == 0);
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 1, out, sizeof(out), &got), ORB_MEDIA_OK);
    ORB_TEST_CHECK(got == sizeof(f1) && memcmp(out, f1, sizeof(f1)) == 0);
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 2, out, sizeof(out), &got), ORB_MEDIA_OK);
    ORB_TEST_CHECK(got == sizeof(f2) && memcmp(out, f2, sizeof(f2)) == 0);
    orb_media_close(&r);
}

static void test_rewrite_meta_and_atomic_replace(void)
{
    uint8_t payload[512];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(0xA5u ^ i);

    orb_media_meta_t m;
    orb_media_meta_defaults(&m);
    snprintf(m.title, sizeof(m.title), "初始挂画");

    ORB_TEST_EQ_INT(orb_media_save_current_single(&m, payload, sizeof(payload)), ORB_MEDIA_OK);
    ORB_TEST_CHECK(orb_platform_fs_exists(ORB_MEDIA_CURRENT_PATH));
    ORB_TEST_CHECK(!orb_platform_fs_exists(ORB_MEDIA_INCOMING_PATH));

    m.fx.wind.mode = ORB_FX_WIND_ROW;
    m.fx.ribbons.stroke_count = 2;
    m.fx.ribbons.strokes[0].count = 2;
    m.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){10, 20};
    m.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){200, 90};
    m.fx.ribbons.strokes[1].count = 3;
    m.fx.ribbons.strokes[1].pts[0] = (orb_media_pt_t){50, 60};
    m.fx.ribbons.strokes[1].pts[1] = (orb_media_pt_t){150, 160};
    m.fx.ribbons.strokes[1].pts[2] = (orb_media_pt_t){250, 180};

    ORB_TEST_EQ_INT(orb_media_update_current_meta(&m), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(orb_media_verify_file(ORB_MEDIA_CURRENT_PATH), ORB_MEDIA_OK);

    orb_media_reader_t r;
    ORB_TEST_EQ_INT(orb_media_open(&r, ORB_MEDIA_CURRENT_PATH, true), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(r.meta.fx.wind.mode, ORB_FX_WIND_ROW);
    ORB_TEST_EQ_INT(r.meta.fx.ribbons.stroke_count, 2);
    ORB_TEST_EQ_INT(r.meta.fx.ribbons.strokes[1].count, 3);

    uint8_t out[512];
    size_t got = 0;
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 0, out, sizeof(out), &got), ORB_MEDIA_OK);
    ORB_TEST_CHECK(got == sizeof(payload) && memcmp(out, payload, sizeof(payload)) == 0);
    orb_media_close(&r);
}

static bool always_reject_validator(const char *path, void *ctx)
{
    (void)path;
    (void)ctx;
    return false;
}

static void test_corruption_and_atomic_rollback(void)
{
    size_t sz = 0;
    ORB_TEST_CHECK(orb_platform_fs_size(ORB_MEDIA_CURRENT_PATH, &sz));
    uint8_t *buf = (uint8_t *)malloc(sz);
    ORB_TEST_CHECK(buf != NULL);

    orb_fs_file_t *f = orb_platform_fs_open(ORB_MEDIA_CURRENT_PATH, "rb");
    ORB_TEST_CHECK(f != NULL);
    ORB_TEST_EQ_INT(orb_platform_fs_read(f, buf, sz), sz);
    orb_platform_fs_close(f);

    /* Corrupt payload byte -> CRC mismatch */
    buf[sz - 12] ^= 0x01u;
    f = orb_platform_fs_open("/media/corrupt_crc.orbm", "wb");
    ORB_TEST_CHECK(f != NULL);
    ORB_TEST_EQ_INT(orb_platform_fs_write(f, buf, sz), sz);
    orb_platform_fs_close(f);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/corrupt_crc.orbm"), ORB_MEDIA_ERR_CRC);
    orb_media_reader_t r;
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/corrupt_crc.orbm", true), ORB_MEDIA_ERR_CRC);

    /* Corrupt magic */
    buf[sz - 12] ^= 0x01u;
    buf[0] = 'X';
    f = orb_platform_fs_open("/media/corrupt_magic.orbm", "wb");
    ORB_TEST_CHECK(f != NULL);
    ORB_TEST_EQ_INT(orb_platform_fs_write(f, buf, sz), sz);
    orb_platform_fs_close(f);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/corrupt_magic.orbm"), ORB_MEDIA_ERR_MAGIC);

    /* Corrupt version */
    buf[0] = 'O';
    buf[4] = 2;
    f = orb_platform_fs_open("/media/corrupt_ver.orbm", "wb");
    ORB_TEST_CHECK(f != NULL);
    ORB_TEST_EQ_INT(orb_platform_fs_write(f, buf, sz), sz);
    orb_platform_fs_close(f);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/corrupt_ver.orbm"), ORB_MEDIA_ERR_VERSION);

    /* Truncated file (16 bytes) */
    f = orb_platform_fs_open("/media/trunc.orbm", "wb");
    ORB_TEST_CHECK(f != NULL);
    ORB_TEST_EQ_INT(orb_platform_fs_write(f, buf, 16), 16);
    orb_platform_fs_close(f);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/trunc.orbm"), ORB_MEDIA_ERR_FORMAT);

    /* Empty (0-byte) file & non-existent file */
    f = orb_platform_fs_open("/media/empty.orbm", "wb");
    ORB_TEST_CHECK(f != NULL);
    orb_platform_fs_close(f);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/empty.orbm"), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/empty.orbm", true), ORB_MEDIA_ERR_IO);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/does_not_exist.orbm"), ORB_MEDIA_ERR_IO);

    /* Truncated mid-payload (missing trailing bytes) */
    buf[4] = 1;
    f = orb_platform_fs_open("/media/trunc_mid.orbm", "wb");
    ORB_TEST_CHECK(f != NULL);
    ORB_TEST_EQ_INT(orb_platform_fs_write(f, buf, sz - 8), sz - 8);
    orb_platform_fs_close(f);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/trunc_mid.orbm"), ORB_MEDIA_ERR_FORMAT);

    /* Atomic replace rejection preserves valid current.orbm & removes incoming */
    ORB_TEST_CHECK(!orb_platform_fs_write_atomic(ORB_MEDIA_INCOMING_PATH,
                                                 ORB_MEDIA_CURRENT_PATH,
                                                 "BADDATA", 7,
                                                 always_reject_validator, NULL));
    ORB_TEST_CHECK(!orb_platform_fs_exists(ORB_MEDIA_INCOMING_PATH));
    ORB_TEST_EQ_INT(orb_media_verify_file(ORB_MEDIA_CURRENT_PATH), ORB_MEDIA_OK);

    free(buf);
}

static void test_zero_frames_and_frame_count_bounds(void)
{
    uint8_t dummy[32] = { 0xFF, 0xD8, 0xFF, 0xD9 };
    orb_media_frame_slice_t sl = { dummy, sizeof(dummy) };

    /* Writer rejects N=0 and N=ORBM_MAX_FRAMES+1 */
    ORB_TEST_EQ_INT(orb_media_write_frames("/media/zero_w.orbm", 0, NULL, &sl, 0), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_write_frames("/media/zero_null.orbm", 0, NULL, NULL, 0), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_write_frames("/media/toomany.orbm", 1500, NULL, &sl, ORBM_MAX_FRAMES + 1),
                    ORB_MEDIA_ERR_FORMAT);

    /* Handcrafted ORBM binary with N=0 and valid CRC32 (padded >= 32B so size gate passes to header check) */
    uint8_t body[ORBM_HEADER_SIZE + 16];
    memset(body, 0, sizeof(body));
    body[0] = 'O'; body[1] = 'R'; body[2] = 'B'; body[3] = 'M';
    put_u16_le(body + 4, ORBM_VERSION);
    put_u16_le(body + 6, 0u);              /* N = 0 frames */
    put_u16_le(body + 8, ORBM_CANVAS_W);
    put_u16_le(body + 10, ORBM_CANVAS_H);
    put_u16_le(body + 12, 0u);
    put_u32_le(body + 16, 2u);
    body[20] = '{'; body[21] = '}';
    ORB_TEST_CHECK(write_raw_with_crc("/media/zero_frames.orbm", body, sizeof(body)));

    orb_media_reader_t r;
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/zero_frames.orbm"), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/zero_frames.orbm", true), ORB_MEDIA_ERR_FORMAT);

    /* Handcrafted ORBM binary with N = ORBM_MAX_FRAMES + 1 */
    put_u16_le(body + 6, (uint16_t)(ORBM_MAX_FRAMES + 1u));
    put_u16_le(body + 12, 1500u);
    ORB_TEST_CHECK(write_raw_with_crc("/media/excess_frames.orbm", body, sizeof(body)));
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/excess_frames.orbm"), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/excess_frames.orbm", false), ORB_MEDIA_ERR_FORMAT);
}

static void test_oversized_frame_bounds(void)
{
    /* Writer rejects 0-byte frame and (ORBM_MAX_FRAME_BYTES + 1)-byte frame */
    uint8_t *big = (uint8_t *)malloc(ORBM_MAX_FRAME_BYTES + 1u);
    ORB_TEST_CHECK(big != NULL);
    memset(big, 0x42, ORBM_MAX_FRAME_BYTES + 1u);
    big[0] = 0xFF; big[1] = 0xD8;

    ORB_TEST_EQ_INT(orb_media_write_single("/media/empty_frame.orbm", NULL, big, 0),
                    ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_write_single("/media/oversized_w.orbm", NULL, big, ORBM_MAX_FRAME_BYTES + 1u),
                    ORB_MEDIA_ERR_FORMAT);

    /* Exact upper boundary (256 KiB) succeeds end-to-end */
    ORB_TEST_EQ_INT(orb_media_write_single("/media/exact_max.orbm", NULL, big, ORBM_MAX_FRAME_BYTES),
                    ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/exact_max.orbm"), ORB_MEDIA_OK);
    orb_media_reader_t r;
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/exact_max.orbm", true), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(r.index[0].size, ORBM_MAX_FRAME_BYTES);
    uint8_t *rd = (uint8_t *)malloc(ORBM_MAX_FRAME_BYTES);
    ORB_TEST_CHECK(rd != NULL);
    size_t got = 0;
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 0, rd, ORBM_MAX_FRAME_BYTES, &got), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(got, ORBM_MAX_FRAME_BYTES);
    ORB_TEST_EQ_INT(memcmp(rd, big, ORBM_MAX_FRAME_BYTES), 0);
    free(rd);
    orb_media_close(&r);

    /* Handcrafted ORBM binary containing a 256 KiB + 1 frame with valid CRC32 -> rejected! */
    const uint32_t over_sz = ORBM_MAX_FRAME_BYTES + 1u;
    const uint32_t meta_len = 2u;
    const uint32_t idx_off = ORBM_HEADER_SIZE + meta_len;
    const uint32_t data_off = idx_off + 8u;
    const size_t body_len = (size_t)data_off + (size_t)over_sz;
    uint8_t *raw = (uint8_t *)calloc(1, body_len);
    ORB_TEST_CHECK(raw != NULL);
    raw[0] = 'O'; raw[1] = 'R'; raw[2] = 'B'; raw[3] = 'M';
    put_u16_le(raw + 4, ORBM_VERSION);
    put_u16_le(raw + 6, 1u);
    put_u16_le(raw + 8, ORBM_CANVAS_W);
    put_u16_le(raw + 10, ORBM_CANVAS_H);
    put_u16_le(raw + 12, 0u);
    put_u32_le(raw + 16, meta_len);
    raw[20] = '{'; raw[21] = '}';
    put_u32_le(raw + idx_off, data_off);
    put_u32_le(raw + idx_off + 4, over_sz);
    memcpy(raw + data_off, big, over_sz);

    ORB_TEST_CHECK(write_raw_with_crc("/media/oversized_raw.orbm", raw, body_len));
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/oversized_raw.orbm"), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/oversized_raw.orbm", true), ORB_MEDIA_ERR_FORMAT);

    free(raw);
    free(big);
}

static void test_corrupted_headers_index_and_meta(void)
{
    orb_media_reader_t r;

    /* Helper template: 20B header + 2B "{}" + 8B index + 16B payload = 46B body */
    uint8_t base[46];
    memset(base, 0, sizeof(base));
    base[0] = 'O'; base[1] = 'R'; base[2] = 'B'; base[3] = 'M';
    put_u16_le(base + 4, ORBM_VERSION);
    put_u16_le(base + 6, 1u);
    put_u16_le(base + 8, ORBM_CANVAS_W);
    put_u16_le(base + 10, ORBM_CANVAS_H);
    put_u16_le(base + 12, 0u);
    put_u32_le(base + 16, 2u);
    base[20] = '{'; base[21] = '}';
    put_u32_le(base + 22, 30u); /* valid data_min */
    put_u32_le(base + 26, 16u); /* valid size */

    /* Sanity: baseline handcrafted file is valid */
    ORB_TEST_CHECK(write_raw_with_crc("/media/hand_ok.orbm", base, sizeof(base)));
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/hand_ok.orbm"), ORB_MEDIA_OK);

    /* 1. Wrong dimensions (466x466 instead of 512x512) */
    uint8_t bad[46];
    memcpy(bad, base, sizeof(bad));
    put_u16_le(bad + 8, 466u);
    put_u16_le(bad + 10, 466u);
    ORB_TEST_CHECK(write_raw_with_crc("/media/bad_dim.orbm", bad, sizeof(bad)));
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/bad_dim.orbm"), ORB_MEDIA_ERR_FORMAT);

    /* 2. Frame index offset pointing into header/meta (< data_min) */
    memcpy(bad, base, sizeof(bad));
    put_u32_le(bad + 22, 12u);
    ORB_TEST_CHECK(write_raw_with_crc("/media/bad_off_low.orbm", bad, sizeof(bad)));
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/bad_off_low.orbm"), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/bad_off_low.orbm", true), ORB_MEDIA_ERR_FORMAT);

    /* 3. Frame index uint32 wraparound offset (0xFFFFFFF8 + 16) */
    memcpy(bad, base, sizeof(bad));
    put_u32_le(bad + 22, 0xFFFFFFF8u);
    ORB_TEST_CHECK(write_raw_with_crc("/media/bad_off_wrap.orbm", bad, sizeof(bad)));
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/bad_off_wrap.orbm"), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/bad_off_wrap.orbm", true), ORB_MEDIA_ERR_FORMAT);

    /* 4. Frame index size == 0 */
    memcpy(bad, base, sizeof(bad));
    put_u32_le(bad + 26, 0u);
    ORB_TEST_CHECK(write_raw_with_crc("/media/bad_sz_zero.orbm", bad, sizeof(bad)));
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/bad_sz_zero.orbm"), ORB_MEDIA_ERR_FORMAT);

    /* 5. Oversized meta_len (> ORBM_MAX_META_BYTES) */
    memcpy(bad, base, sizeof(bad));
    put_u32_le(bad + 16, ORBM_MAX_META_BYTES + 1u);
    ORB_TEST_CHECK(write_raw_with_crc("/media/bad_meta_len.orbm", bad, sizeof(bad)));
    ORB_TEST_EQ_INT(orb_media_verify_file("/media/bad_meta_len.orbm"), ORB_MEDIA_ERR_FORMAT);

    /* 6. Corrupted metadata JSON syntax with valid CRC32 -> orb_media_open returns ORB_MEDIA_ERR_META */
    uint8_t bad_json[52];
    memset(bad_json, 0, sizeof(bad_json));
    bad_json[0] = 'O'; bad_json[1] = 'R'; bad_json[2] = 'B'; bad_json[3] = 'M';
    put_u16_le(bad_json + 4, ORBM_VERSION);
    put_u16_le(bad_json + 6, 1u);
    put_u16_le(bad_json + 8, ORBM_CANVAS_W);
    put_u16_le(bad_json + 10, ORBM_CANVAS_H);
    put_u32_le(bad_json + 16, 8u);
    memcpy(bad_json + 20, "{broken!", 8);
    put_u32_le(bad_json + 28, 36u);
    put_u32_le(bad_json + 32, 16u);
    ORB_TEST_CHECK(write_raw_with_crc("/media/bad_meta_json.orbm", bad_json, sizeof(bad_json)));
    ORB_TEST_EQ_INT(orb_media_open(&r, "/media/bad_meta_json.orbm", true), ORB_MEDIA_ERR_META);

    /* 7. Multi-frame invalid FPS (0 or 3100 > 3000) */
    uint8_t f0[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    orb_media_frame_slice_t sl2[2] = { { f0, sizeof(f0) }, { f0, sizeof(f0) } };
    ORB_TEST_EQ_INT(orb_media_write_frames("/media/bad_fps0.orbm", 0, NULL, sl2, 2), ORB_MEDIA_ERR_FORMAT);
    ORB_TEST_EQ_INT(orb_media_write_frames("/media/bad_fps_hi.orbm", 3100, NULL, sl2, 2), ORB_MEDIA_ERR_FORMAT);
}

static const char *s_ext_orbm_path = NULL;

static void test_external_orbm_verify(void)
{
    ORB_TEST_EQ_INT(orb_media_verify_file(s_ext_orbm_path), ORB_MEDIA_OK);
    orb_media_reader_t r;
    ORB_TEST_EQ_INT(orb_media_open(&r, s_ext_orbm_path, true), ORB_MEDIA_OK);
    ORB_TEST_EQ_INT(r.header.width, 512);
    ORB_TEST_EQ_INT(r.header.height, 512);
    ORB_TEST_CHECK(r.header.frame_count >= 1);
    uint8_t *jbuf = (uint8_t *)malloc(r.index[0].size);
    ORB_TEST_CHECK(jbuf != NULL);
    size_t got = 0;
    ORB_TEST_EQ_INT(orb_media_read_frame(&r, 0, jbuf, r.index[0].size, &got), ORB_MEDIA_OK);
    ORB_TEST_CHECK(got >= 4 && jbuf[0] == 0xFF && jbuf[1] == 0xD8); /* Valid JPEG SOI */
    free(jbuf);
    orb_media_close(&r);
}

int main(int argc, char **argv)
{
    char tmpdir[] = "/tmp/orb_media_test_XXXXXX";
    if (!mkdtemp(tmpdir)) {
        fprintf(stderr, "mkdtemp failed\n");
        return 1;
    }
    orb_platform_fs_sim_set_root(tmpdir);
    if (!orb_platform_fs_init()) {
        fprintf(stderr, "orb_platform_fs_init failed\n");
        return 1;
    }

    ORB_TEST_RUN(test_crc32_ieee_vector);
    ORB_TEST_RUN(test_meta_json_defaults_and_unknown_fields);
    ORB_TEST_RUN(test_single_and_multiframe_roundtrip);
    ORB_TEST_RUN(test_rewrite_meta_and_atomic_replace);
    ORB_TEST_RUN(test_corruption_and_atomic_rollback);
    ORB_TEST_RUN(test_zero_frames_and_frame_count_bounds);
    ORB_TEST_RUN(test_oversized_frame_bounds);
    ORB_TEST_RUN(test_corrupted_headers_index_and_meta);

    if (argc > 1) {
        s_ext_orbm_path = argv[1];
        ORB_TEST_RUN(test_external_orbm_verify);
    }

    ORB_TEST_SUMMARY("test_orb_media");
}
