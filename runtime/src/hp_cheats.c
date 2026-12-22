/*
 * hp_cheats.c - see hp_cheats.h. Reads the HP_CHEAT_* env vars once
 * at game boot and logs the request honestly: with no verified
 * memory profile in the tree, writes stay OFF and no guest memory
 * is touched, no thread is started, and the all-off path is a
 * single getenv sweep. A future verified profile plugs into
 * hp_cheat_profiles[] and must pass hp_cheats_writes_allowed() plus
 * per-entry validation before any freeze loop may exist.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_cheats.h"
#include <stdlib.h>

void hp_cheats_init(void)
{
    static int done;
    if (done) return;
    done = 1;

    hp_cheats_config_t c = hp_cheats_parse(
        getenv("HP_CHEATS"),
        getenv("HP_CHEAT_HEALTH"),
        getenv("HP_CHEAT_AMMO"),
        getenv("HP_CHEAT_NO_RELOAD"),
        getenv("HP_CHEAT_ITEMS"),
        getenv("HP_CHEAT_HIGH_DAMAGE"));

    if (!c.raw_requested) return; /* all off: zero cost, no log */

    char req[96];
    hp_cheats_format_requested(c.raw_requested, req, sizeof req);
    const hp_cheat_profile_t *profile = hp_cheats_active_profile();
    if (hp_cheats_writes_allowed(&c, profile)) {
        /* Unreachable while the profile table is empty; kept as the
         * single explicit gate so a future profile cannot silently
         * start writing without passing validation + evidence. */
        w64_log("[cheats] requested=%s profile=%s writes=on",
                req, profile->name ? profile->name : "?");
        return;
    }
    w64_log("[cheats] requested=%s profile=unverified writes=off%s"
            " (no verified memory profile for this build; toggles"
            " recorded only, no guest memory written)",
            req, c.kill_switch ? " kill_switch=HP_CHEATS" : "");
}
