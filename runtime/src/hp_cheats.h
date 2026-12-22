/*
 * hp_cheats.h - cheat toggles plumbing (Cheats & Mods tab).
 *
 * HONEST STATE: there is NO verified guest-memory profile for this
 * game build in the tree, so this module NEVER writes guest memory.
 * The launcher toggles travel prefs -> intent extras -> HP_CHEAT_*
 * env vars; hp_cheats_init() reads them once, logs what was
 * requested, and stops there (writes=off). No thread is started and
 * the all-off path costs one getenv sweep at boot.
 *
 * The profile/freeze structures below are the plug-in point for a
 * future verified profile: entries describe module-relative values
 * (optionally through a short pointer chain) that a freeze loop
 * would hold at freeze_value, but only after every entry passes
 * hp_cheat_entry_valid() and the profile is marked verified with
 * evidence from the owner's own binary/log. The shipped table is
 * EMPTY on purpose: inventing offsets would be a fake cheat and a
 * crash/corruption risk. HP_CHEATS=0 is the master kill-switch and
 * forces every cheat off regardless of the individual toggles.
 *
 * Nothing here touches resolution/ResizeBuffers/swapchain, the game
 * binary, or any existing default.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    HP_CHEAT_HEALTH      = 1u << 0,
    HP_CHEAT_AMMO        = 1u << 1,
    HP_CHEAT_NO_RELOAD   = 1u << 2,
    HP_CHEAT_ITEMS       = 1u << 3,
    HP_CHEAT_HIGH_DAMAGE = 1u << 4,
    HP_CHEAT_ALL         = (1u << 5) - 1u
};

/* One env value counts as ON only for an explicit affirmative.
 * Anything else (unset, "0", garbage) is OFF: a typo must never
 * enable a cheat. */
static inline int hp_cheat_env_on(const char *v)
{
    if (!v || !*v) return 0;
    if (!strcmp(v, "1")) return 1;
    /* case-insensitive true/on/yes, without locale dependence */
    char b[8];
    size_t n = strlen(v);
    if (n >= sizeof b) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = v[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        b[i] = c;
    }
    b[n] = 0;
    return !strcmp(b, "true") || !strcmp(b, "on") || !strcmp(b, "yes");
}

/* Master gate: unset allows the individual toggles (each defaults
 * off); an explicit affirmative allows; anything else present
 * (notably HP_CHEATS=0) is the kill-switch. */
static inline int hp_cheats_master_allows(const char *v)
{
    if (!v || !*v) return 1;
    return hp_cheat_env_on(v);
}

typedef struct {
    uint32_t raw_requested; /* individual toggles as set */
    uint32_t requested;     /* after the kill-switch */
    int kill_switch;        /* HP_CHEATS present and not affirmative */
} hp_cheats_config_t;

static inline hp_cheats_config_t hp_cheats_parse(const char *master,
                                                 const char *health,
                                                 const char *ammo,
                                                 const char *no_reload,
                                                 const char *items,
                                                 const char *high_damage)
{
    hp_cheats_config_t c;
    c.raw_requested = 0;
    if (hp_cheat_env_on(health))      c.raw_requested |= HP_CHEAT_HEALTH;
    if (hp_cheat_env_on(ammo))        c.raw_requested |= HP_CHEAT_AMMO;
    if (hp_cheat_env_on(no_reload))   c.raw_requested |= HP_CHEAT_NO_RELOAD;
    if (hp_cheat_env_on(items))       c.raw_requested |= HP_CHEAT_ITEMS;
    if (hp_cheat_env_on(high_damage)) c.raw_requested |= HP_CHEAT_HIGH_DAMAGE;
    c.kill_switch = !hp_cheats_master_allows(master);
    c.requested = c.kill_switch ? 0 : c.raw_requested;
    return c;
}

/* "health,ammo" style list for the boot log; "none" when empty.
 * Returns the number of bytes written (excluding NUL). */
static inline int hp_cheats_format_requested(uint32_t bits, char *out,
                                             size_t cap)
{
    static const struct { uint32_t bit; const char *name; } names[] = {
        { HP_CHEAT_HEALTH, "health" },
        { HP_CHEAT_AMMO, "ammo" },
        { HP_CHEAT_NO_RELOAD, "no_reload" },
        { HP_CHEAT_ITEMS, "items" },
        { HP_CHEAT_HIGH_DAMAGE, "high_damage" },
    };
    if (!out || cap == 0) return 0;
    out[0] = 0;
    size_t o = 0;
    int first = 1;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (!(bits & names[i].bit)) continue;
        size_t nl = strlen(names[i].name);
        size_t need = nl + (first ? 0 : 1);
        if (o + need + 1 > cap) break;
        if (!first) out[o++] = ',';
        memcpy(out + o, names[i].name, nl);
        o += nl;
        out[o] = 0;
        first = 0;
    }
    if (first) {
        const char *none = "none";
        size_t nl = strlen(none);
        if (nl + 1 > cap) nl = cap - 1;
        memcpy(out, none, nl);
        out[nl] = 0;
        o = nl;
    }
    return (int)o;
}

/* ------------------------------------------------------------------ */
/* Future verified-profile plug-in point (table ships EMPTY).          */
/* ------------------------------------------------------------------ */

enum {
    HP_CHEAT_KIND_U8 = 0,
    HP_CHEAT_KIND_I32,
    HP_CHEAT_KIND_U32,
    HP_CHEAT_KIND_F32
};

#define HP_CHEAT_MAX_CHAIN 4
/* Pointer-chain offsets are struct fields, never wild jumps. */
#define HP_CHEAT_MAX_CHAIN_OFFSET 0x1000000

typedef struct {
    uint32_t cheat_bit;      /* exactly one HP_CHEAT_* bit */
    uint64_t module_rva;     /* offset inside the named module */
    int64_t chain[HP_CHEAT_MAX_CHAIN]; /* deref+offset hops, if any */
    int chain_len;           /* 0 = value lives at module_rva */
    uint32_t kind;           /* HP_CHEAT_KIND_* */
    double freeze_value;     /* value a freeze loop would hold */
    double min_valid;        /* sanity window for the live value: */
    double max_valid;        /* outside it, never write */
} hp_cheat_entry_t;

typedef struct {
    const char *name;        /* e.g. build/profile identifier */
    const char *module_name; /* module the RVAs belong to */
    const hp_cheat_entry_t *entries;
    int entry_count;
    int verified;            /* 1 only with on-device evidence */
} hp_cheat_profile_t;

/* No verified profile exists yet. A future profile is added here
 * only with offsets proven against the owner's own binary and a
 * phone log; until then this table stays empty and writes stay off. */
static const hp_cheat_profile_t hp_cheat_profiles[] = {
    { NULL, NULL, NULL, 0, 0 }
};
#define HP_CHEAT_PROFILE_COUNT 0

static inline const hp_cheat_profile_t *hp_cheats_active_profile(void)
{
    for (int i = 0; i < HP_CHEAT_PROFILE_COUNT; i++)
        if (hp_cheat_profiles[i].verified &&
            hp_cheat_profiles[i].entry_count > 0 &&
            hp_cheat_profiles[i].entries)
            return &hp_cheat_profiles[i];
    return NULL;
}

static inline uint32_t hp_cheat_kind_size(uint32_t kind)
{
    switch (kind) {
    case HP_CHEAT_KIND_U8:  return 1;
    case HP_CHEAT_KIND_I32:
    case HP_CHEAT_KIND_U32:
    case HP_CHEAT_KIND_F32: return 4;
    default: return 0;
    }
}

/* Guest user-space pointer sanity: non-null, not in the low guard
 * area, canonical low-half, aligned for the value kind. This is a
 * necessary gate before any future write, never sufficient alone. */
static inline int hp_cheat_ptr_valid(uint64_t p, uint32_t kind)
{
    uint32_t sz = hp_cheat_kind_size(kind);
    if (!sz) return 0;
    if (p < 0x10000ull) return 0;
    if (p >= 0x0000800000000000ull) return 0;
    if (sz > 1 && (p & (sz - 1u)) != 0) return 0;
    return 1;
}

static inline int hp_cheat_value_in_range(const hp_cheat_entry_t *e,
                                          double v)
{
    if (!e) return 0;
    if (v != v) return 0;                    /* NaN */
    if (e->min_valid > e->max_valid) return 0;
    return v >= e->min_valid && v <= e->max_valid;
}

/* Structural validation of one profile entry against the loaded
 * module it claims to belong to. Any doubt = invalid = no write. */
static inline int hp_cheat_entry_valid(const hp_cheat_entry_t *e,
                                       uint64_t module_base,
                                       uint64_t module_size)
{
    if (!e) return 0;
    if (!e->cheat_bit || (e->cheat_bit & ~HP_CHEAT_ALL) ||
        (e->cheat_bit & (e->cheat_bit - 1u))) return 0; /* one known bit */
    uint32_t sz = hp_cheat_kind_size(e->kind);
    if (!sz) return 0;
    if (!module_base || !module_size) return 0;
    if (e->module_rva >= module_size ||
        module_size - e->module_rva < sz) return 0;
    if (e->chain_len < 0 || e->chain_len > HP_CHEAT_MAX_CHAIN) return 0;
    for (int i = 0; i < e->chain_len; i++) {
        int64_t off = e->chain[i];
        if (off > HP_CHEAT_MAX_CHAIN_OFFSET ||
            off < -HP_CHEAT_MAX_CHAIN_OFFSET) return 0;
    }
    if (!hp_cheat_value_in_range(e, e->freeze_value)) return 0;
    return 1;
}

/* The single gate a future freeze loop must pass. Today it always
 * returns 0 because the profile table is empty/unverified. */
static inline int hp_cheats_writes_allowed(const hp_cheats_config_t *c,
                                           const hp_cheat_profile_t *p)
{
    if (!c || c->kill_switch || !c->requested) return 0;
    if (!p || !p->verified || !p->entries || p->entry_count <= 0)
        return 0;
    return 1;
}

/* hp_cheats.c: read envs once at boot, log, never write guest
 * memory without a verified profile. No-op cost when all off. */
void hp_cheats_init(void);
