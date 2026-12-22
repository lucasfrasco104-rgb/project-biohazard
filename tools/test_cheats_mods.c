/*
 * test_cheats_mods.c - host harness for the Cheats & Mods native
 * logic: hp_cheats.h (env parse, kill-switch, profile/freeze
 * validation, empty-table writes gate) and hp_dir_merge.h
 * (game+overlay merge/dedupe, counterpart paths). Build:
 *   cc -O1 -g -fsanitize=address,undefined -Wall \
 *      -o /tmp/test_cheats_mods tools/test_cheats_mods.c \
 *      && /tmp/test_cheats_mods
 */
#define _GNU_SOURCE
#include "../runtime/src/hp_cheats.h"
#include "../runtime/src/hp_dir_merge.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

/* ---------------- cheats env parse / kill-switch ---------------- */

static void test_cheats_parse(void)
{
    hp_cheats_config_t c;

    c = hp_cheats_parse(NULL, NULL, NULL, NULL, NULL, NULL);
    CHECK(c.raw_requested == 0 && c.requested == 0 && !c.kill_switch,
          "all unset = all off");

    c = hp_cheats_parse(NULL, "1", "0", "1", NULL, "true");
    CHECK(c.requested == (HP_CHEAT_HEALTH | HP_CHEAT_NO_RELOAD |
                          HP_CHEAT_HIGH_DAMAGE),
          "individual toggles parse, got %#x", c.requested);
    CHECK(!c.kill_switch, "unset master allows");

    c = hp_cheats_parse("0", "1", "1", "1", "1", "1");
    CHECK(c.raw_requested == HP_CHEAT_ALL, "raw keeps the request");
    CHECK(c.requested == 0 && c.kill_switch,
          "HP_CHEATS=0 kill-switch forces all off");

    c = hp_cheats_parse("1", "1", NULL, NULL, NULL, NULL);
    CHECK(c.requested == HP_CHEAT_HEALTH && !c.kill_switch,
          "HP_CHEATS=1 allows");

    c = hp_cheats_parse("garbage", "1", NULL, NULL, NULL, NULL);
    CHECK(c.requested == 0 && c.kill_switch,
          "garbage master is a kill-switch, never an enable");

    c = hp_cheats_parse(NULL, "2", "yes", "ON", "off", "");
    CHECK(c.requested == (HP_CHEAT_AMMO | HP_CHEAT_NO_RELOAD),
          "only explicit affirmatives enable, got %#x", c.requested);

    char buf[96];
    hp_cheats_format_requested(0, buf, sizeof buf);
    CHECK(!strcmp(buf, "none"), "format none, got %s", buf);
    hp_cheats_format_requested(HP_CHEAT_HEALTH | HP_CHEAT_ITEMS,
                               buf, sizeof buf);
    CHECK(!strcmp(buf, "health,items"), "format list, got %s", buf);
    hp_cheats_format_requested(HP_CHEAT_ALL, buf, sizeof buf);
    CHECK(!strcmp(buf, "health,ammo,no_reload,items,high_damage"),
          "format all, got %s", buf);
}

/* ---------------- profile / freeze validation ---------------- */

static void test_cheats_profile(void)
{
    /* Shipped state: empty table, no active profile, no writes. */
    CHECK(HP_CHEAT_PROFILE_COUNT == 0, "profile table ships empty");
    CHECK(hp_cheats_active_profile() == NULL, "no active profile");
    hp_cheats_config_t on = hp_cheats_parse(NULL, "1", "1", "1", "1", "1");
    CHECK(!hp_cheats_writes_allowed(&on, hp_cheats_active_profile()),
          "writes stay off without a verified profile");
    CHECK(!hp_cheats_writes_allowed(&on, NULL), "NULL profile = no writes");

    hp_cheat_entry_t e = {
        .cheat_bit = HP_CHEAT_HEALTH,
        .module_rva = 0x12340,
        .chain = { 0x10, -0x8, 0, 0 },
        .chain_len = 2,
        .kind = HP_CHEAT_KIND_F32,
        .freeze_value = 100.0,
        .min_valid = 0.0,
        .max_valid = 1000.0,
    };
    CHECK(hp_cheat_entry_valid(&e, 0x140000000ull, 0x1000000),
          "well-formed entry validates");

    hp_cheat_entry_t bad = e;
    bad.module_rva = 0x1000000; /* == module size */
    CHECK(!hp_cheat_entry_valid(&bad, 0x140000000ull, 0x1000000),
          "rva outside module rejected");
    bad = e; bad.cheat_bit = HP_CHEAT_HEALTH | HP_CHEAT_AMMO;
    CHECK(!hp_cheat_entry_valid(&bad, 0x140000000ull, 0x1000000),
          "multi-bit entry rejected");
    bad = e; bad.cheat_bit = 1u << 9;
    CHECK(!hp_cheat_entry_valid(&bad, 0x140000000ull, 0x1000000),
          "unknown bit rejected");
    bad = e; bad.chain_len = HP_CHEAT_MAX_CHAIN + 1;
    CHECK(!hp_cheat_entry_valid(&bad, 0x140000000ull, 0x1000000),
          "over-long chain rejected");
    bad = e; bad.chain[0] = HP_CHEAT_MAX_CHAIN_OFFSET + 1;
    CHECK(!hp_cheat_entry_valid(&bad, 0x140000000ull, 0x1000000),
          "wild chain offset rejected");
    bad = e; bad.freeze_value = 5000.0;
    CHECK(!hp_cheat_entry_valid(&bad, 0x140000000ull, 0x1000000),
          "freeze value outside sanity window rejected");
    bad = e; bad.kind = 99;
    CHECK(!hp_cheat_entry_valid(&bad, 0x140000000ull, 0x1000000),
          "unknown kind rejected");
    CHECK(!hp_cheat_entry_valid(&e, 0, 0x1000000),
          "unloaded module rejected");
    CHECK(!hp_cheat_entry_valid(NULL, 0x140000000ull, 0x1000000),
          "NULL entry rejected");

    CHECK(hp_cheat_ptr_valid(0x1a2b3c40ull, HP_CHEAT_KIND_F32),
          "aligned user pointer ok");
    CHECK(!hp_cheat_ptr_valid(0, HP_CHEAT_KIND_F32), "null rejected");
    CHECK(!hp_cheat_ptr_valid(0x1000ull, HP_CHEAT_KIND_F32),
          "low guard area rejected");
    CHECK(!hp_cheat_ptr_valid(0x1a2b3c42ull, HP_CHEAT_KIND_F32),
          "misaligned f32 rejected");
    CHECK(hp_cheat_ptr_valid(0x1a2b3c42ull, HP_CHEAT_KIND_U8),
          "u8 needs no alignment");
    CHECK(!hp_cheat_ptr_valid(0xffff800000000000ull, HP_CHEAT_KIND_U32),
          "kernel-half pointer rejected");

    CHECK(hp_cheat_value_in_range(&e, 50.0), "in-range value ok");
    CHECK(!hp_cheat_value_in_range(&e, -1.0), "below window rejected");
    CHECK(!hp_cheat_value_in_range(&e, 1001.0), "above window rejected");
    CHECK(!hp_cheat_value_in_range(&e, NAN), "NaN rejected");
    CHECK(!hp_cheat_value_in_range(&e, INFINITY), "inf rejected");

    /* A verified profile would pass the gate; unverified never. */
    hp_cheat_profile_t prof = { "test", "game.exe", &e, 1, 0 };
    CHECK(!hp_cheats_writes_allowed(&on, &prof),
          "unverified profile = no writes");
    prof.verified = 1;
    CHECK(hp_cheats_writes_allowed(&on, &prof),
          "verified profile + request = writes allowed (future)");
    hp_cheats_config_t off = hp_cheats_parse(NULL, NULL, NULL, NULL, NULL, NULL);
    CHECK(!hp_cheats_writes_allowed(&off, &prof),
          "nothing requested = no writes");
    hp_cheats_config_t killed = hp_cheats_parse("0", "1", NULL, NULL, NULL, NULL);
    CHECK(!hp_cheats_writes_allowed(&killed, &prof),
          "kill-switch beats a verified profile");
}

/* ---------------- directory merge / dedupe ---------------- */

static hp_dir_entry_t ent(const char *name, long size)
{
    hp_dir_entry_t e;
    memset(&e, 0, sizeof e);
    snprintf(e.name, sizeof e.name, "%s", name);
    e.st.st_size = size;
    e.has_stat = 1;
    return e;
}

static void test_dir_merge(void)
{
    hp_dir_entry_t base[] = {
        ent("re_chunk_000.pak", 100),
        ent("re_chunk_000.pak.patch_001.pak", 10),
        ent("re7_config.ini", 5),
    };
    hp_dir_entry_t overlay[] = {
        ent("re_chunk_000.pak.patch_002.pak", 20), /* mod, overlay only */
        ent("RE7_CONFIG.INI", 7),                  /* overlay wins */
        ent("re_chunk_000.pak.patch_002.pak", 99), /* dup: first wins */
    };
    hp_dir_entry_t out[8];
    int n = hp_dir_merge(base, 3, overlay, 3, out, 8);
    CHECK(n == 4, "merged count 4, got %d", n);
    CHECK(!strcmp(out[0].name, "re_chunk_000.pak") && !out[0].from_overlay,
          "base entry kept");
    CHECK(!strcmp(out[2].name, "RE7_CONFIG.INI") && out[2].from_overlay &&
          out[2].st.st_size == 7,
          "overlay replaces same-name base entry in place");
    CHECK(!strcmp(out[3].name, "re_chunk_000.pak.patch_002.pak") &&
          out[3].from_overlay && out[3].st.st_size == 20,
          "overlay-only mod patch appended, first dup wins");

    /* Case-insensitive dup inside base: first wins. */
    hp_dir_entry_t dup_base[] = { ent("A.pak", 1), ent("a.PAK", 2) };
    n = hp_dir_merge(dup_base, 2, NULL, 0, out, 8);
    CHECK(n == 1 && out[0].st.st_size == 1, "base dup first wins");

    /* Empty sides and overflow. */
    n = hp_dir_merge(NULL, 0, overlay, 3, out, 8);
    CHECK(n == 2, "overlay-only listing, got %d", n);
    n = hp_dir_merge(base, 3, NULL, 0, out, 8);
    CHECK(n == 3, "base-only listing, got %d", n);
    CHECK(hp_dir_merge(base, 3, overlay, 3, out, 3) == -1,
          "too-small cap fails instead of truncating");
    CHECK(hp_dir_merge(base, -1, NULL, 0, out, 8) == -1,
          "negative count rejected");
}

static void test_counterpart(void)
{
    char out[1400];
    int is_overlay = -1;
    const char *game = "/data/game";
    const char *user = "/data/user";

    CHECK(hp_overlay_counterpart("/data/game", game, user,
                                 out, sizeof out, &is_overlay) &&
          !strcmp(out, "/data/user/game_overlay") && is_overlay == 0,
          "game root -> overlay root, got %s", out);
    CHECK(hp_overlay_counterpart("/data/game/sub/dir", game, user,
                                 out, sizeof out, &is_overlay) &&
          !strcmp(out, "/data/user/game_overlay/sub/dir") && is_overlay == 0,
          "game subdir -> overlay subdir, got %s", out);
    CHECK(hp_overlay_counterpart("/data/user/game_overlay", game, user,
                                 out, sizeof out, &is_overlay) &&
          !strcmp(out, "/data/game") && is_overlay == 1,
          "overlay root -> game root, got %s", out);
    CHECK(hp_overlay_counterpart("/data/user/game_overlay/sub", game, user,
                                 out, sizeof out, &is_overlay) &&
          !strcmp(out, "/data/game/sub") && is_overlay == 1,
          "overlay subdir -> game subdir, got %s", out);
    CHECK(!hp_overlay_counterpart("/data/game2", game, user,
                                  out, sizeof out, &is_overlay),
          "prefix without boundary is outside");
    CHECK(!hp_overlay_counterpart("/data/user/other", game, user,
                                  out, sizeof out, &is_overlay),
          "user dir outside overlay is outside");
    CHECK(!hp_overlay_counterpart("/elsewhere", game, user,
                                  out, sizeof out, &is_overlay),
          "unrelated dir has no counterpart");
    CHECK(hp_overlay_counterpart("/data/game/", game, user,
                                 out, sizeof out, &is_overlay) &&
          !strcmp(out, "/data/user/game_overlay"),
          "trailing slash tolerated, got %s", out);
    CHECK(!hp_overlay_counterpart(".", ".", "./user",
                                  out, sizeof out, &is_overlay),
          "relative host defaults never merge");
    CHECK(!hp_overlay_counterpart("/data/game", game, user,
                                  out, 8, &is_overlay),
          "too-small output rejected");
    /* Nested roots: longest match owns dir. userdir inside the
     * game dir puts the overlay under gamedir; a dir in the
     * overlay is overlay-side, not a game subdir. */
    CHECK(hp_overlay_counterpart("/data/game/user/game_overlay/sub",
                                 "/data/game", "/data/game/user",
                                 out, sizeof out, &is_overlay) &&
          !strcmp(out, "/data/game/sub") && is_overlay == 1,
          "overlay nested in game -> game subdir, got %s", out);
    CHECK(hp_overlay_counterpart("/data/game/user/other",
                                 "/data/game", "/data/game/user",
                                 out, sizeof out, &is_overlay) &&
          !strcmp(out, "/data/game/user/game_overlay/user/other") &&
          is_overlay == 0,
          "game subdir beside nested overlay, got %s", out);
    /* Mirror: gamedir inside the overlay tree. */
    CHECK(hp_overlay_counterpart("/data/user/game_overlay/game/sub",
                                 "/data/user/game_overlay/game",
                                 "/data/user",
                                 out, sizeof out, &is_overlay) &&
          !strcmp(out, "/data/user/game_overlay/sub") &&
          is_overlay == 0,
          "game nested in overlay -> overlay subdir, got %s", out);
}

int main(void)
{
    test_cheats_parse();
    test_cheats_profile();
    test_dir_merge();
    test_counterpart();
    if (failures) {
        printf("%d FAILURES\n", failures);
        return 1;
    }
    printf("ALL OK\n");
    return 0;
}
