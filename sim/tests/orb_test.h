#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/**
 * @file orb_test.h
 * @brief Minimal unified C unit-test assertion macros for sim/tests/ (ctest-friendly).
 */

static int orb_test__passed = 0;
static int orb_test__failed = 0;
static int orb_test__checks = 0;

#define ORB_TEST_CHECK(cond) do { \
    orb_test__checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        orb_test__failed++; \
        return; \
    } \
} while (0)

#define ORB_TEST_CHECK_MSG(cond, fmt, ...) do { \
    orb_test__checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s (" fmt ")\n", __FILE__, __LINE__, #cond, ##__VA_ARGS__); \
        orb_test__failed++; \
        return; \
    } \
} while (0)

#define ORB_TEST_EQ_INT(actual, expected) do { \
    long long _a = (long long)(actual); \
    long long _e = (long long)(expected); \
    orb_test__checks++; \
    if (_a != _e) { \
        fprintf(stderr, "FAIL [%s:%d]: %s == %lld, expected %lld\n", \
                __FILE__, __LINE__, #actual, _a, _e); \
        orb_test__failed++; \
        return; \
    } \
} while (0)

#define ORB_TEST_EQ_STR(actual, expected) do { \
    const char *_a = (actual); \
    const char *_e = (expected); \
    orb_test__checks++; \
    if (!_a || !_e || strcmp(_a, _e) != 0) { \
        fprintf(stderr, "FAIL [%s:%d]: %s == \"%s\", expected \"%s\"\n", \
                __FILE__, __LINE__, #actual, _a ? _a : "(null)", _e ? _e : "(null)"); \
        orb_test__failed++; \
        return; \
    } \
} while (0)

#define ORB_TEST_NEAR(actual, expected, eps) do { \
    double _a = (double)(actual); \
    double _e = (double)(expected); \
    double _eps = (double)(eps); \
    orb_test__checks++; \
    if (isnan(_a) || isnan(_e) || fabs(_a - _e) > _eps) { \
        fprintf(stderr, "FAIL [%s:%d]: %s == %.6f, expected %.6f (+/- %.6f)\n", \
                __FILE__, __LINE__, #actual, _a, _e, _eps); \
        orb_test__failed++; \
        return; \
    } \
} while (0)

#define ORB_TEST_RUN(fn) do { \
    int _fail_before = orb_test__failed; \
    fn(); \
    if (orb_test__failed == _fail_before) { \
        orb_test__passed++; \
        printf("[PASS] %s\n", #fn); \
    } else { \
        printf("[FAIL] %s\n", #fn); \
    } \
} while (0)

#define ORB_TEST_SUMMARY(suite_name) do { \
    printf("%s: %d passed, %d failed (%d assertions)\n", \
           (suite_name), orb_test__passed, orb_test__failed, orb_test__checks); \
    return (orb_test__failed == 0) ? 0 : 1; \
} while (0)

/**
 * Locate a repository-relative file (e.g. "docs/probe-logs/live_probe.jsonl")
 * regardless of whether the test binary is launched from repo root, sim/, or sim/build/.
 */
static inline bool orb_test_find_repo_file(const char *rel_path, char *out, size_t out_cap)
{
    static const char *const prefixes[] = { "", "../", "../../", "../../../" };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        snprintf(out, out_cap, "%s%s", prefixes[i], rel_path);
        struct stat st;
        if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) {
            return true;
        }
    }
#ifdef ORB_REPO_ROOT
    snprintf(out, out_cap, "%s/%s", ORB_REPO_ROOT, rel_path);
    struct stat st;
    if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) {
        return true;
    }
#endif
    return false;
}
