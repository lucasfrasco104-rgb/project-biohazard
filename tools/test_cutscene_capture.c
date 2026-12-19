/*
 * Host tests for runtime/src/hp_mf_capture.h (pure capture logic).
 * Run: gcc -std=c11 -Wall -Wextra -I runtime/src \
 *        tools/test_cutscene_capture.c -o /tmp/test_cutscene_capture
 *      /tmp/test_cutscene_capture
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "hp_mf_capture.h"

static int checks;
#define CHECK(cond) do { checks++; assert(cond); } while (0)

int main(void)
{
    /* FNV-1a64 known vectors (offset basis / "a" / "foobar"). */
    CHECK(hp_mf_fnv1a64_update(HP_MF_FNV1A64_INIT, (const uint8_t *)"", 0)
          == 14695981039346656037ull);
    CHECK(hp_mf_fnv1a64_update(HP_MF_FNV1A64_INIT, (const uint8_t *)"a", 1)
          == 0xaf63dc4c8601ec8cull);
    CHECK(hp_mf_fnv1a64_update(HP_MF_FNV1A64_INIT,
                                (const uint8_t *)"foobar", 6)
          == 0x85944171f73967e8ull);
    /* Chunked hashing (short reads) equals one-shot. */
    uint8_t buf[70000];
    for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)(i * 31 + 7);
    uint64_t one = hp_mf_fnv1a64_update(HP_MF_FNV1A64_INIT, buf, 65536);
    uint64_t two = HP_MF_FNV1A64_INIT;
    two = hp_mf_fnv1a64_update(two, buf, 8);
    two = hp_mf_fnv1a64_update(two, buf + 8, 65536 - 8);
    CHECK(one == two);

    /* ASF GUID detection: exact GUID yes, MP4 ftyp / zeros no. */
    static const uint8_t asf[16] = {
        0x30, 0x26, 0xb2, 0x75, 0x8e, 0x66, 0xcf, 0x11,
        0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c
    };
    uint8_t other[16] = { 0, 0, 0, 24, 'f', 't', 'y', 'p' };
    CHECK(hp_mf_is_asf_guid(asf));
    CHECK(!hp_mf_is_asf_guid(other));
    uint8_t almost[16];
    memcpy(almost, asf, 16);
    almost[15] ^= 1;
    CHECK(!hp_mf_is_asf_guid(almost));

    /* Hash names: 16 lowercase hex + ext, no separators. */
    char name[40];
    CHECK(hp_mf_hash_name(0x0123456789abcdefull, "wmv", name, sizeof name) == 0);
    CHECK(strcmp(name, "0123456789abcdef.wmv") == 0);
    CHECK(hp_mf_hash_name(0, "mp4", name, sizeof name) == 0);
    CHECK(strcmp(name, "0000000000000000.mp4") == 0);
    CHECK(strchr(name, '/') == NULL);
    char tiny[8];
    CHECK(hp_mf_hash_name(1, "wmv", tiny, sizeof tiny) != 0);

    /* Decisions, in priority order. */
    const uint64_t plenty = 4ull << 30;
    CHECK(hp_mf_capture_decide(1, 0, 0, 100ull << 20, plenty)
          == HP_MF_CAPTURE_SKIP_DISABLED);
    CHECK(hp_mf_capture_decide(0, 1, 0, 100ull << 20, plenty)
          == HP_MF_CAPTURE_SKIP_MP4);
    CHECK(hp_mf_capture_decide(0, 0, 1, 100ull << 20, plenty)
          == HP_MF_CAPTURE_SKIP_ALREADY);
    CHECK(hp_mf_capture_decide(0, 0, 0, HP_MF_CAPTURE_CAP_BYTES + 1, plenty)
          == HP_MF_CAPTURE_SKIP_TOO_BIG);
    CHECK(hp_mf_capture_decide(0, 0, 0, 119ull << 20, 100ull << 20)
          == HP_MF_CAPTURE_SKIP_NO_SPACE);
    CHECK(hp_mf_capture_decide(0, 0, 0, 119ull << 20, plenty)
          == HP_MF_CAPTURE_YES);
    /* Unknown size / unknown free space never blocks by itself. */
    CHECK(hp_mf_capture_decide(0, 0, 0, 0, plenty) == HP_MF_CAPTURE_YES);
    CHECK(hp_mf_capture_decide(0, 0, 0, 119ull << 20, UINT64_MAX)
          == HP_MF_CAPTURE_YES);
    CHECK(hp_mf_capture_decide(0, 0, 0, 0, 100ull << 20)
          == HP_MF_CAPTURE_SKIP_NO_SPACE);

    /* Completeness: whole stream or nothing. */
    CHECK(hp_mf_capture_complete(119ull << 20, 119ull << 20));
    CHECK(hp_mf_capture_complete(119ull << 20, 0));
    CHECK(!hp_mf_capture_complete((119ull << 20) - 1, 119ull << 20));
    CHECK(!hp_mf_capture_complete(65536, 0));
    CHECK(!hp_mf_capture_complete(HP_MF_CAPTURE_CAP_BYTES + 1, 0));
    CHECK(hp_mf_capture_complete(HP_MF_CAPTURE_CAP_BYTES,
                                 HP_MF_CAPTURE_CAP_BYTES));

    printf("test_cutscene_capture: %d checks OK\n", checks);
    return 0;
}
