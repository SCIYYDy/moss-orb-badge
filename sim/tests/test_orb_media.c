#include "media/orb_media.h"
#include "orb_platform_fs.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int s_tests_passed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define CHECK_NEAR(a, b, eps) CHECK(fabs((double)(a) - (double)(b)) <= (eps))

static void test_crc32_ieee_vector(void)
{
    const char *vec = "123456789";
    uint32_t crc = orb_media_crc32(vec, strlen(vec));
    CHECK(crc == 0xCBF43926u);

    /* Streaming update must match single-shot */
    uint32_t st = orb_media_crc32_init();
    st = orb_media_crc32_update(st, vec, 4);
    st = orb_media_crc32_update(st, vec + 4, 5);
    CHECK(orb_media_crc32_final(st) == 0xCBF43926u);

    s_tests_passed++;
    printf("[PASS] test_crc32_ieee_vector\n");
}

static void test_meta_json_defaults_and_unknown_fields(void)
{
    /* Empty object -> exact finalized v5 defaults */
    orb_media_meta_t m;
    CHECK(orb_media_parse_meta_json("{}", 2, &m) == ORB_MEDIA_OK);
    CHECK(m.fx.enabled == true);
    CHECK(m.fx.wind.on == false);
    CHECK(m.fx.wind.mode == ORB_FX_WIND_FIELD);
    CHECK_NEAR(m.fx.wind.amp, 4.0f, 1e-3);
    CHECK_NEAR(m.fx.wind.wavelength, 150.0f, 1e-3);
    CHECK_NEAR(m.fx.wind.speed, 0.8f, 1e-3);
    CHECK_NEAR(m.fx.wind.anchor, 0.6f, 1e-3);
    CHECK(m.fx.ribbons.on == true);
    CHECK(m.fx.ribbons.alg == ORB_FX_RIBBON_V5);
    CHECK_NEAR(m.fx.ribbons.feather, 1.5f, 1e-3);
    CHECK_NEAR(m.fx.ribbons.amp, 8.0f, 1e-3);
    CHECK_NEAR(m.fx.ribbons.radius, 12.0f, 1e-3);
    CHECK_NEAR(m.fx.ribbons.wavelength, 200.0f, 1e-3);
    CHECK_NEAR(m.fx.ribbons.speed, 0.5f, 1e-3);
    CHECK(m.fx.ribbons.stroke_count == 0);
    CHECK(m.fx.sheen.on == true);
    CHECK(m.fx.sheen.style == ORB_FX_SHEEN_HOLO);
    CHECK_NEAR(m.fx.sheen.strength, 0.26f, 1e-3);
    CHECK_NEAR(m.fx.sheen.width, 0.45f, 1e-3);
    CHECK(m.fx.sheen.gyro == true);
    CHECK(m.fx.sheen.auto_sweep == true);
    CHECK(m.fx.fog.on == true);
    CHECK_NEAR(m.fx.fog.density, 0.5f, 1e-3);
    CHECK(m.fx.fog.color_rgb == 0xFFF6ECu);
    CHECK(m.fx.particles.on == true);
    CHECK(m.fx.particles.type == ORB_FX_PARTICLE_DUST);
    CHECK(m.fx.particles.color_rgb == 0xFFD68Cu);
    CHECK(m.fx.particles.count == 40);
    CHECK(m.fx.particles.dir == ORB_FX_DIR_UP);
    CHECK(m.fx.parallax.on == true);
    CHECK_NEAR(m.fx.parallax.depth, 1.0f, 1e-3);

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
    CHECK(orb_media_parse_meta_json(sample, strlen(sample), &m) == ORB_MEDIA_OK);
    CHECK(strcmp(m.source, "generate") == 0);
    CHECK(strcmp(m.title, "月下竹林剑客") == 0);
    CHECK(strcmp(m.preset, "xianxia") == 0);
    CHECK(m.fx.wind.mode == ORB_FX_WIND_ROW);
    CHECK_NEAR(m.fx.wind.amp, 6.5f, 1e-3);
    CHECK_NEAR(m.fx.wind.wavelength, 150.0f, 1e-3); /* default preserved */
    CHECK(m.fx.ribbons.alg == ORB_FX_RIBBON_V5);
    CHECK_NEAR(m.fx.ribbons.feather, 1.25f, 1e-3);
    CHECK(m.fx.ribbons.stroke_count == 1);
    CHECK(m.fx.ribbons.strokes[0].count == 3);
    CHECK_NEAR(m.fx.ribbons.strokes[0].pts[0].x, 218.0f, 1e-3);
    CHECK_NEAR(m.fx.ribbons.strokes[0].pts[2].y, 134.0f, 1e-3);
    CHECK(m.fx.sheen.style == ORB_FX_SHEEN_GOLD);
    CHECK(m.fx.sheen.gyro == false);
    CHECK(m.fx.sheen.auto_sweep == true); /* default preserved */
    CHECK(m.fx.fog.color_rgb == 0x112233u);
    CHECK(m.fx.particles.type == ORB_FX_PARTICLE_EMBER);
    CHECK(m.fx.particles.color_rgb == 0xFF5A1Fu);
    CHECK(m.fx.particles.count == 24);
    CHECK(m.fx.particles.dir == ORB_FX_DIR_DOWN);

    /* Round-trip serialize -> parse */
    char buf[4096];
    size_t n = orb_media_format_meta_json(&m, buf, sizeof(buf));
    CHECK(n > 0 && n < sizeof(buf));
    orb_media_meta_t m2;
    CHECK(orb_media_parse_meta_json(buf, n, &m2) == ORB_MEDIA_OK);
    CHECK(strcmp(m2.title, m.title) == 0);
    CHECK(strcmp(m2.preset, "xianxia") == 0);
    CHECK(m2.fx.ribbons.alg == ORB_FX_RIBBON_V5);
    CHECK_NEAR(m2.fx.ribbons.feather, 1.25f, 1e-3);
    CHECK(m2.fx.ribbons.stroke_count == 1);
    CHECK(m2.fx.ribbons.strokes[0].count == 3);
    CHECK(m2.fx.particles.count == 24);

    s_tests_passed++;
    printf("[PASS] test_meta_json_defaults_and_unknown_fields\n");
}

static void test_single_and_multiframe_roundtrip(void)
{
    /* Fake JPEG payloads with deterministic patterns */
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

    /* Single frame write + verify + read */
    CHECK(orb_media_write_single("/media/single.orbm", &meta, f0, sizeof(f0)) == ORB_MEDIA_OK);
    CHECK(orb_media_verify_file("/media/single.orbm") == ORB_MEDIA_OK);

    orb_media_reader_t r;
    CHECK(orb_media_open(&r, "/media/single.orbm", true) == ORB_MEDIA_OK);
    CHECK(r.header.frame_count == 1);
    CHECK(r.header.fps_x100 == 0);
    CHECK(r.header.width == 512 && r.header.height == 512);
    CHECK(strcmp(r.meta.preset, "cyber") == 0);
    CHECK(r.meta.fx.ribbons.stroke_count == 1);

    uint8_t out[4096];
    size_t got = 0;
    CHECK(orb_media_read_frame(&r, 0, out, sizeof(out), &got) == ORB_MEDIA_OK);
    CHECK(got == sizeof(f0) && memcmp(out, f0, sizeof(f0)) == 0);
    CHECK(orb_media_read_frame(&r, 1, out, sizeof(out), &got) == ORB_MEDIA_ERR_RANGE);
    orb_media_close(&r);

    /* Multi-frame write (3 frames @ 15.00 fps) */
    orb_media_frame_slice_t slices[3] = {
        { f0, sizeof(f0) },
        { f1, sizeof(f1) },
        { f2, sizeof(f2) },
    };
    CHECK(orb_media_write_frames("/media/anim.orbm", 1500, &meta, slices, 3) == ORB_MEDIA_OK);
    CHECK(orb_media_verify_file("/media/anim.orbm") == ORB_MEDIA_OK);
    CHECK(orb_media_open(&r, "/media/anim.orbm", true) == ORB_MEDIA_OK);
    CHECK(r.header.frame_count == 3);
    CHECK(r.header.fps_x100 == 1500);
    CHECK(orb_media_read_frame(&r, 0, out, sizeof(out), &got) == ORB_MEDIA_OK);
    CHECK(got == sizeof(f0) && memcmp(out, f0, sizeof(f0)) == 0);
    CHECK(orb_media_read_frame(&r, 1, out, sizeof(out), &got) == ORB_MEDIA_OK);
    CHECK(got == sizeof(f1) && memcmp(out, f1, sizeof(f1)) == 0);
    CHECK(orb_media_read_frame(&r, 2, out, sizeof(out), &got) == ORB_MEDIA_OK);
    CHECK(got == sizeof(f2) && memcmp(out, f2, sizeof(f2)) == 0);
    orb_media_close(&r);

    s_tests_passed++;
    printf("[PASS] test_single_and_multiframe_roundtrip\n");
}

static void test_rewrite_meta_and_atomic_replace(void)
{
    uint8_t payload[512];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(0xA5u ^ i);

    orb_media_meta_t m;
    orb_media_meta_defaults(&m);
    snprintf(m.title, sizeof(m.title), "初始挂画");

    CHECK(orb_media_save_current_single(&m, payload, sizeof(payload)) == ORB_MEDIA_OK);
    CHECK(orb_platform_fs_exists(ORB_MEDIA_CURRENT_PATH));
    CHECK(!orb_platform_fs_exists(ORB_MEDIA_INCOMING_PATH));

    /* Update metadata with 2 ribbon strokes via atomic rewrite */
    m.fx.wind.mode = ORB_FX_WIND_ROW;
    m.fx.ribbons.stroke_count = 2;
    m.fx.ribbons.strokes[0].count = 2;
    m.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){10, 20};
    m.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){200, 90};
    m.fx.ribbons.strokes[1].count = 3;
    m.fx.ribbons.strokes[1].pts[0] = (orb_media_pt_t){50, 60};
    m.fx.ribbons.strokes[1].pts[1] = (orb_media_pt_t){150, 160};
    m.fx.ribbons.strokes[1].pts[2] = (orb_media_pt_t){250, 180};

    CHECK(orb_media_update_current_meta(&m) == ORB_MEDIA_OK);
    CHECK(orb_media_verify_file(ORB_MEDIA_CURRENT_PATH) == ORB_MEDIA_OK);

    orb_media_reader_t r;
    CHECK(orb_media_open(&r, ORB_MEDIA_CURRENT_PATH, true) == ORB_MEDIA_OK);
    CHECK(r.meta.fx.wind.mode == ORB_FX_WIND_ROW);
    CHECK(r.meta.fx.ribbons.stroke_count == 2);
    CHECK(r.meta.fx.ribbons.strokes[1].count == 3);

    uint8_t out[512];
    size_t got = 0;
    CHECK(orb_media_read_frame(&r, 0, out, sizeof(out), &got) == ORB_MEDIA_OK);
    CHECK(got == sizeof(payload) && memcmp(out, payload, sizeof(payload)) == 0);
    orb_media_close(&r);

    s_tests_passed++;
    printf("[PASS] test_rewrite_meta_and_atomic_replace\n");
}

static bool always_reject_validator(const char *path, void *ctx)
{
    (void)path;
    (void)ctx;
    return false;
}

static void test_corruption_and_atomic_rollback(void)
{
    /* Flip 1 bit in current.orbm copy -> CRC check must fail */
    size_t sz = 0;
    CHECK(orb_platform_fs_size(ORB_MEDIA_CURRENT_PATH, &sz));
    uint8_t *buf = (uint8_t *)malloc(sz);
    CHECK(buf != NULL);

    orb_fs_file_t *f = orb_platform_fs_open(ORB_MEDIA_CURRENT_PATH, "rb");
    CHECK(f != NULL);
    CHECK(orb_platform_fs_read(f, buf, sz) == sz);
    orb_platform_fs_close(f);

    /* Corrupt payload byte */
    buf[sz - 12] ^= 0x01u;
    f = orb_platform_fs_open("/media/corrupt_crc.orbm", "wb");
    CHECK(f != NULL);
    CHECK(orb_platform_fs_write(f, buf, sz) == sz);
    orb_platform_fs_close(f);
    CHECK(orb_media_verify_file("/media/corrupt_crc.orbm") == ORB_MEDIA_ERR_CRC);

    /* Corrupt magic */
    buf[sz - 12] ^= 0x01u;
    buf[0] = 'X';
    f = orb_platform_fs_open("/media/corrupt_magic.orbm", "wb");
    CHECK(f != NULL);
    CHECK(orb_platform_fs_write(f, buf, sz) == sz);
    orb_platform_fs_close(f);
    CHECK(orb_media_verify_file("/media/corrupt_magic.orbm") == ORB_MEDIA_ERR_MAGIC);

    /* Corrupt version */
    buf[0] = 'O';
    buf[4] = 2;
    f = orb_platform_fs_open("/media/corrupt_ver.orbm", "wb");
    CHECK(f != NULL);
    CHECK(orb_platform_fs_write(f, buf, sz) == sz);
    orb_platform_fs_close(f);
    CHECK(orb_media_verify_file("/media/corrupt_ver.orbm") == ORB_MEDIA_ERR_VERSION);

    /* Truncated file */
    f = orb_platform_fs_open("/media/trunc.orbm", "wb");
    CHECK(f != NULL);
    CHECK(orb_platform_fs_write(f, buf, 16) == 16);
    orb_platform_fs_close(f);
    CHECK(orb_media_verify_file("/media/trunc.orbm") == ORB_MEDIA_ERR_FORMAT);

    /* Atomic replace rejection must preserve valid current.orbm & remove incoming */
    CHECK(!orb_platform_fs_write_atomic(ORB_MEDIA_INCOMING_PATH,
                                        ORB_MEDIA_CURRENT_PATH,
                                        "BADDATA", 7,
                                        always_reject_validator, NULL));
    CHECK(!orb_platform_fs_exists(ORB_MEDIA_INCOMING_PATH));
    CHECK(orb_media_verify_file(ORB_MEDIA_CURRENT_PATH) == ORB_MEDIA_OK);

    free(buf);
    s_tests_passed++;
    printf("[PASS] test_corruption_and_atomic_rollback\n");
}

int main(int argc, char **argv)
{
    char tmpdir[] = "/tmp/orb_media_test_XXXXXX";
    CHECK(mkdtemp(tmpdir) != NULL);
    orb_platform_fs_sim_set_root(tmpdir);
    CHECK(orb_platform_fs_init());

    test_crc32_ieee_vector();
    test_meta_json_defaults_and_unknown_fields();
    test_single_and_multiframe_roundtrip();
    test_rewrite_meta_and_atomic_replace();
    test_corruption_and_atomic_rollback();

    /* Optional external .orbm file verification (e.g. produced by make_orbm.py) */
    if (argc > 1) {
        const char *ext_path = argv[1];
        CHECK(orb_media_verify_file(ext_path) == ORB_MEDIA_OK);
        orb_media_reader_t r;
        CHECK(orb_media_open(&r, ext_path, true) == ORB_MEDIA_OK);
        CHECK(r.header.width == 512 && r.header.height == 512);
        CHECK(r.header.frame_count >= 1);
        uint8_t *jbuf = (uint8_t *)malloc(r.index[0].size);
        CHECK(jbuf != NULL);
        size_t got = 0;
        CHECK(orb_media_read_frame(&r, 0, jbuf, r.index[0].size, &got) == ORB_MEDIA_OK);
        CHECK(got >= 4 && jbuf[0] == 0xFF && jbuf[1] == 0xD8); /* Valid JPEG SOI */
        free(jbuf);
        orb_media_close(&r);
        s_tests_passed++;
        printf("[PASS] external_orbm_verify (%s)\n", ext_path);
    }

    printf("All %d orb_media unit tests passed!\n", s_tests_passed);
    return 0;
}
