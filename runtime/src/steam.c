/*
 * steam.c - steam_api64.dll offline shim for RE Engine (2019) (AppID 418370).
 */
#include "w64.h"
#include "hp_spike_prof.h"
#include "io_cache.h"
#include "hp_wave13.h"   /* wave13 item 3: save-write invalidation */
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void steam_save_dir(char *dir, size_t cap)
{
    const char *env = getenv("W64_SAVEDIR");
    if (env && *env) {
        snprintf(dir, cap, "%s", env);
    } else {
        snprintf(dir, cap, "%s/steam_saves", w64_userdir[0] ? w64_userdir : ".");
    }
    mkdir(dir, 0777);
}

static void steam_save_path(const char *rel, char *out, size_t cap)
{
    char dir[1100];
    steam_save_dir(dir, sizeof dir);
    char clean[256];
    size_t j = 0;
    if (rel) {
        while (*rel == '.' || *rel == '/' || *rel == '\\') rel++;
        for (size_t i = 0; rel[i] && j + 1 < sizeof clean; i++) {
            char ch = rel[i];
            if (ch == '/' || ch == '\\') ch = '_';
            if (ch == '.' && i > 0 && rel[i - 1] == '.') continue;
            clean[j++] = ch;
        }
    }
    clean[j] = 0;
    snprintf(out, cap, "%s/%s", dir, clean[0] ? clean : "unnamed");
}


/* ---- In-memory RemoteStorage read cache ----
 * Log evidence (0.5.13-exp): the game re-reads data000.bin (~5.4 MB) and
 * data00-1.bin (~57 KB) from FUSE/emulated storage 6+ times during menu /
 * continue flow, each time a full fopen+fread of the whole save. Cache the
 * file bytes in RAM (few slots, capped size) and serve repeats from
 * memory. Freshness: every hit re-stats the file and compares size+mtime,
 * so an external change (backup restore, another writer) invalidates the
 * slot; FileWrite/FileWriteAsync/FileDelete invalidate explicitly.
 * Race guard: size+mtime (1-second granularity, fixed-size saves) cannot
 * tell a same-second rewrite apart, so a fill that started before a write
 * could otherwise insert the old bytes AFTER the writer's invalidation
 * (no slot existed yet to drop) and resurrect the old save on later hits.
 * Every invalidation therefore bumps a global generation counter, and a
 * fill only inserts if the generation is unchanged since before it
 * stat'ed/read the file; otherwise it serves its snapshot to the caller
 * (the read raced the write) but caches nothing.
 *
 * Kill-switch (2026-12-17 CPU/IO audit): this cache is NOT gated by
 * HP_IO_CACHE -- that switch only controls io_cache.c (pak LRU; its
 * hp_savecache_* API has no caller), so "[io-cache] save_memcache=off"
 * in a log never meant save reads were uncached, and the io_cache
 * summary reported a dead cache. This was the one guest-buffer cache
 * serving by default with no off switch and no counters, i.e. it could
 * not be bisected. HP_STEAM_RSCACHE=0 now bypasses it (ranged slice
 * read, nothing cached); the default stays ON, exactly the previous
 * behaviour. Counters + a shutdown summary line make hits provable
 * from runtime.log instead of inferred. */
#define RS_CACHE_SLOTS 4
#define RS_CACHE_MAX_BYTES (16u * 1024u * 1024u)
typedef struct {
    char     path[1280];
    uint8_t *data;
    uint32_t size;
    int64_t  mtime;
    uint64_t tick;
} rs_slot_t;
static rs_slot_t       g_rs_cache[RS_CACHE_SLOTS];
static uint64_t        g_rs_tick;
static uint64_t        g_rs_gen; /* bumped by every invalidation, slot or not */
static pthread_mutex_t g_rs_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint64_t hits, fills, bypass_off, invalidations, bytes_saved;
} g_rs_st; /* guarded by g_rs_mu */

static int g_rs_enabled = 1;
static pthread_once_t g_rs_once = PTHREAD_ONCE_INIT;
static void rs_cache_cfg_init(void)
{
    const char *e = getenv("HP_STEAM_RSCACHE");
    g_rs_enabled = !(e && *e && atoi(e) == 0);
    w64_log("[steam] rs_memcache=%s slots=%d max=%u MiB "
            "(HP_STEAM_RSCACHE=0 off; HP_IO_CACHE does not gate this cache)",
            g_rs_enabled ? "on" : "off", RS_CACHE_SLOTS,
            RS_CACHE_MAX_BYTES >> 20);
}
static int rs_cache_enabled(void)
{
    pthread_once(&g_rs_once, rs_cache_cfg_init);
    return g_rs_enabled;
}

static void rs_cache_log_summary(const char *why)
{
    pthread_mutex_lock(&g_rs_mu);
    typeof(g_rs_st) ss = g_rs_st;
    int entries = 0;
    uint64_t cached = 0;
    for (int i = 0; i < RS_CACHE_SLOTS; i++)
        if (g_rs_cache[i].data) { entries++; cached += g_rs_cache[i].size; }
    pthread_mutex_unlock(&g_rs_mu);
    w64_log("[steam] rs_memcache summary why=%s enabled=%d hits=%llu "
            "fills=%llu bypass_off=%llu invalidations=%llu "
            "bytes_saved=%llu entries=%d cached=%llu B",
            why ? why : "?", rs_cache_enabled(),
            (unsigned long long)ss.hits, (unsigned long long)ss.fills,
            (unsigned long long)ss.bypass_off,
            (unsigned long long)ss.invalidations,
            (unsigned long long)ss.bytes_saved, entries,
            (unsigned long long)cached);
}

static void rs_cache_invalidate(const char *path)
{
    pthread_mutex_lock(&g_rs_mu);
    g_rs_gen++; /* also cancels fills still in flight (no slot to drop yet) */
    g_rs_st.invalidations++;
    for (int i = 0; i < RS_CACHE_SLOTS; i++) {
        if (g_rs_cache[i].data && !strcmp(g_rs_cache[i].path, path)) {
            free(g_rs_cache[i].data);
            g_rs_cache[i].data = NULL;
            g_rs_cache[i].path[0] = 0;
            g_rs_cache[i].size = 0;
        }
    }
    pthread_mutex_unlock(&g_rs_mu);
}

/* Memshed step 2: drop every cached save copy (own heap, recreatable
 * from disk on next read; enabled flag untouched). Bumps the
 * generation so a fill in flight cannot resurrect a slot after the
 * shed. Frees under g_rs_mu, the same mutex hits copy under, so no
 * reader can see a freed buffer. Returns real bytes freed. This cache
 * is ON by default and was previously never shed -- a real ~5.5 MiB
 * the old memshed steps could not reach. */
unsigned long hp_steam_rs_shed(void)
{
    unsigned long freed = 0;
    int entries = 0;
    pthread_mutex_lock(&g_rs_mu);
    g_rs_gen++;
    for (int i = 0; i < RS_CACHE_SLOTS; i++) {
        if (g_rs_cache[i].data) {
            freed += g_rs_cache[i].size;
            entries++;
            free(g_rs_cache[i].data);
            g_rs_cache[i].data = NULL;
            g_rs_cache[i].path[0] = 0;
            g_rs_cache[i].size = 0;
        }
    }
    pthread_mutex_unlock(&g_rs_mu);
    if (freed)
        w64_log("[steam] rs_memcache memshed shed entries=%d freed=%lu bytes", entries, freed);
    return freed;
}

/* Serve [off, off+want) of `path` into dst. Returns bytes copied, or
 * (uint32_t)-1 when the file cannot be opened/read at all (caller keeps
 * its old failure semantics). *hit: 1 = served from RAM, 0 = disk read
 * (fill attempted), 2 = HP_STEAM_RSCACHE=0 bypass (disk slice read,
 * nothing cached). */
static uint32_t rs_cache_read(const char *path, uint32_t off, void *dst,
                              uint32_t want, int *hit)
{
    *hit = 0;
    if (!rs_cache_enabled()) {
        struct stat st0;
        if (stat(path, &st0) != 0 || !S_ISREG(st0.st_mode))
            return (uint32_t)-1;
        FILE *fp0 = fopen(path, "rb");
        if (!fp0) return (uint32_t)-1;
        uint32_t n0 = 0;
        if (want && fseek(fp0, (long)off, SEEK_SET) == 0)
            n0 = (uint32_t)fread(dst, 1, want, fp0);
        fclose(fp0);
        pthread_mutex_lock(&g_rs_mu);
        g_rs_st.bypass_off++;
        pthread_mutex_unlock(&g_rs_mu);
        *hit = 2;
        return n0;
    }
    /* Capture the generation BEFORE stat/fopen/fread: any invalidation
     * from here on means a write/delete raced this read, and the bytes
     * below may be the pre-write snapshot. */
    pthread_mutex_lock(&g_rs_mu);
    uint64_t gen = g_rs_gen;
    pthread_mutex_unlock(&g_rs_mu);
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return (uint32_t)-1;
    pthread_mutex_lock(&g_rs_mu);
    for (int i = 0; i < RS_CACHE_SLOTS; i++) {
        rs_slot_t *sl = &g_rs_cache[i];
        if (!sl->data || strcmp(sl->path, path)) continue;
        if ((off_t)sl->size == st.st_size && sl->mtime == (int64_t)st.st_mtime) {
            uint32_t avail = off < sl->size ? sl->size - off : 0;
            uint32_t n = want < avail ? want : avail;
            if (n) memcpy(dst, sl->data + off, n);
            sl->tick = ++g_rs_tick;
            g_rs_st.hits++;
            g_rs_st.bytes_saved += n;
            *hit = 1;
            pthread_mutex_unlock(&g_rs_mu);
            return n;
        }
        /* Stale (size/mtime moved): drop and fall through to disk. */
        free(sl->data); sl->data = NULL; sl->path[0] = 0; sl->size = 0;
        break;
    }
    pthread_mutex_unlock(&g_rs_mu);

    FILE *fp = fopen(path, "rb");
    if (!fp) return (uint32_t)-1;
    /* Size guard BEFORE narrowing to uint32_t: a >4 GiB file would wrap
     * under the cap and get truncated into the cache. */
    if (st.st_size <= 0 || st.st_size > (off_t)RS_CACHE_MAX_BYTES) {
        /* Too big (or empty) to cache: plain ranged read, old behaviour. */
        uint32_t n = 0;
        if (want && fseek(fp, (long)off, SEEK_SET) == 0)
            n = (uint32_t)fread(dst, 1, want, fp);
        fclose(fp);
        return n;
    }
    uint32_t fsize = (uint32_t)st.st_size; /* safe: 0 < size <= 16 MiB */
    uint8_t *buf = (uint8_t *)malloc(fsize);
    if (!buf) { fclose(fp); return (uint32_t)-1; }
    uint32_t got = (uint32_t)fread(buf, 1, fsize, fp);
    fclose(fp);
    if (got != fsize) { /* shrank mid-read: serve what we got, don't cache */
        uint32_t avail = off < got ? got - off : 0;
        uint32_t n = want < avail ? want : avail;
        if (n) memcpy(dst, buf + off, n);
        free(buf);
        return n;
    }
    uint32_t avail = off < fsize ? fsize - off : 0;
    uint32_t n = want < avail ? want : avail;
    if (n) memcpy(dst, buf + off, n);
    pthread_mutex_lock(&g_rs_mu);
    if (gen != g_rs_gen) {
        /* A write/delete invalidated while this fill was reading: buf may
         * be the old save. Serve it to this caller only, cache nothing. */
        pthread_mutex_unlock(&g_rs_mu);
        free(buf);
        return n;
    }
    /* Dedup: never hold two slots for one path (a stale first match would
     * shadow a fresh second one in the hit scan). A matching slot means a
     * concurrent fill already cached these bytes; a mismatching one is
     * replaced in place. */
    int victim = -1;
    for (int i = 0; i < RS_CACHE_SLOTS; i++) {
        if (!g_rs_cache[i].data || strcmp(g_rs_cache[i].path, path)) continue;
        if (g_rs_cache[i].size == fsize &&
            g_rs_cache[i].mtime == (int64_t)st.st_mtime) {
            g_rs_cache[i].tick = ++g_rs_tick;
            pthread_mutex_unlock(&g_rs_mu);
            free(buf);
            return n;
        }
        victim = i;
        break;
    }
    if (victim < 0) {
        victim = 0;
        for (int i = 0; i < RS_CACHE_SLOTS; i++) {
            if (!g_rs_cache[i].data) { victim = i; break; }
            if (g_rs_cache[i].tick < g_rs_cache[victim].tick) victim = i;
        }
    }
    free(g_rs_cache[victim].data);
    snprintf(g_rs_cache[victim].path, sizeof g_rs_cache[victim].path, "%s", path);
    g_rs_cache[victim].data = buf;
    g_rs_cache[victim].size = fsize;
    g_rs_cache[victim].mtime = (int64_t)st.st_mtime;
    g_rs_cache[victim].tick = ++g_rs_tick;
    g_rs_st.fills++;
    pthread_mutex_unlock(&g_rs_mu);
    return n;
}

const char *w64_current_hostfn(void);

static int steam_fake(void)
{
    const char *m = getenv("W64_STEAM");
    return !(m && !strcmp(m, "off"));
}

static void SteamAPI_RestartAppIfNecessary_(CPU *c) { RET(0); }
static void SteamInternal_SteamAPI_Init_(CPU *c)
{
    w64_log("[steam] SteamInternal_SteamAPI_Init -> %s", steam_fake() ? "ok (fake)" : "no client");
    RET(steam_fake() ? 0 : 2);
}
static void SteamAPI_GetHSteamUser_(CPU *c) { RET(1); }
static void SteamAPI_Shutdown_(CPU *c) { rs_cache_log_summary("steam-shutdown"); hp_io_cache_log_summary("steam-shutdown"); RETV(); }
static void SteamAPI_RegisterCallback_(CPU *c) { RETV(); }
static void SteamAPI_UnregisterCallback_(CPU *c) { RETV(); }

/* ---- Async SteamAPICall_t table for ISteamRemoteStorage014 saves ---- */
typedef struct {
    uint64_t call_id;
    int      kind;      /* 1 = FileWriteAsync (1331), 2 = FileReadAsync (1332) */
    int32_t  eresult;
    uint32_t offset;
    uint32_t cub_read;
    uint8_t *read_buf;
} steam_apicall_t;

typedef struct {
    uint64_t cb_ptr;
    uint64_t call_id;
} steam_callres_t;

#define MAX_STEAM_CALLS 64
static steam_apicall_t g_apicalls[MAX_STEAM_CALLS];
static steam_callres_t g_callres[MAX_STEAM_CALLS];
static uint64_t        g_next_apicall = 1;
static pthread_mutex_t g_call_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t apicall_add(int kind, int32_t eresult, uint32_t offset, uint32_t cub_read, uint8_t *buf)
{
    pthread_mutex_lock(&g_call_mu);
    uint64_t id = g_next_apicall++;
    int slot = -1;
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_apicalls[i].call_id == 0) { slot = i; break; }
    }
    if (slot < 0) {
        slot = (int)(id % MAX_STEAM_CALLS);
        free(g_apicalls[slot].read_buf);
    }
    g_apicalls[slot].call_id = id;
    g_apicalls[slot].kind = kind;
    g_apicalls[slot].eresult = eresult;
    g_apicalls[slot].offset = offset;
    g_apicalls[slot].cub_read = cub_read;
    g_apicalls[slot].read_buf = buf;
    pthread_mutex_unlock(&g_call_mu);
    return id;
}

static int apicall_fill_result(uint64_t id, void *out, uint32_t cap)
{
    pthread_mutex_lock(&g_call_mu);
    int found = 0;
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_apicalls[i].call_id == id) {
            if (g_apicalls[i].kind == 1 && cap >= 4) {
                /* RemoteStorageFileWriteAsyncComplete_t */
                memcpy(out, &g_apicalls[i].eresult, 4);
                found = 1;
            } else if (g_apicalls[i].kind == 2 && cap >= 20) {
                /* RemoteStorageFileReadAsyncComplete_t */
                struct { uint64_t h; int32_t res; uint32_t off; uint32_t cub; } r = {
                    g_apicalls[i].call_id, g_apicalls[i].eresult, g_apicalls[i].offset, g_apicalls[i].cub_read
                };
                memcpy(out, &r, sizeof r);
                found = 2;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_call_mu);
    return found;
}

static void SteamAPI_RegisterCallResult_(CPU *c)
{
    uint64_t cb = A(0), id = A(1);
    if (!cb || !id) RETV();
    pthread_mutex_lock(&g_call_mu);
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_callres[i].cb_ptr == cb && g_callres[i].call_id == id) { pthread_mutex_unlock(&g_call_mu); RETV(); }
    }
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_callres[i].cb_ptr == 0) { g_callres[i].cb_ptr = cb; g_callres[i].call_id = id; break; }
    }
    pthread_mutex_unlock(&g_call_mu);
    RETV();
}

static void SteamAPI_UnregisterCallResult_(CPU *c)
{
    uint64_t cb = A(0), id = A(1);
    pthread_mutex_lock(&g_call_mu);
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_callres[i].cb_ptr == cb && (!id || g_callres[i].call_id == id)) {
            g_callres[i].cb_ptr = 0; g_callres[i].call_id = 0;
        }
    }
    pthread_mutex_unlock(&g_call_mu);
    RETV();
}

static void SteamAPI_RunCallbacks_(CPU *c)
{
    for (;;) {
        uint64_t cb = 0, id = 0;
        uint8_t payload[32] = {0};
        int found = 0;
        pthread_mutex_lock(&g_call_mu);
        for (int i = 0; i < MAX_STEAM_CALLS; i++) {
            if (g_callres[i].cb_ptr && g_callres[i].call_id) {
                cb = g_callres[i].cb_ptr;
                id = g_callres[i].call_id;
                g_callres[i].cb_ptr = 0;
                g_callres[i].call_id = 0;
                break;
            }
        }
        pthread_mutex_unlock(&g_call_mu);
        if (!cb) break;
        found = apicall_fill_result(id, payload, sizeof payload);
        if (found) {
            uint64_t vt = rd64(cb);
            /* MSVC reverses overloaded virtual Run() in CCallbackBase vtable:
             * vtable[0] = Run(void *pvParam, bool bIOFailure, SteamAPICall_t hSteamAPICall) */
            uint64_t run_fn = vt ? rd64(vt) : 0;
            if (run_fn) {
                w64_log("[steam] firing CallResult id=%llu kind=%d cb=%#llx fn=%#llx",
                        (unsigned long long)id, found, (unsigned long long)cb, (unsigned long long)run_fn);
                w64_call(c, run_fn, 4, cb, (uint64_t)(uintptr_t)payload, 0, id);
            }
        }
    }
    RETV();
}
static void SteamGameServer_RunCallbacks_(CPU *c) { RETV(); }
static void SteamGameServer_GetHSteamUser_(CPU *c) { RET(0); }
static void SteamGameServer_Shutdown_(CPU *c) { RETV(); }
static void SteamGameServer_GetSteamID_(CPU *c) { RET(0); }
static void SteamInternal_GameServer_Init_V2_(CPU *c) { RET(2); }

static void SteamInternal_ContextInit_(CPU *c)
{
    uint64_t d = A(0);
    if (rd64(d + 8) != 1) {
        wr64(d + 8, 1);
        w64_call(c, rd64(d), 1, d + 16);
    }
    RET(d + 16);
}

#define NMETH 160
typedef struct { char ver[64]; uint64_t vtbl[NMETH]; uint64_t self_vptr; } iface_t;
static iface_t *g_if[64];
static int g_nif;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_seen[1024];
static int g_nseen;

static void make_iface(CPU *c, const char *ver);

static void method(CPU *c)
{
    const char *n = w64_current_hostfn();
    uint64_t key = (uint64_t)(uintptr_t)n;
    int dup = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nseen; i++) if (g_seen[i] == key) { dup = 1; break; }
    if (!dup && g_nseen < 1024) g_seen[g_nseen++] = key;
    pthread_mutex_unlock(&g_mu);
    const char *h = strchr(n, '#');
    int k = h ? atoi(h + 1) : -1;
    size_t pl = h ? (size_t)(h - n) : strlen(n);
    char ifn[64];
    snprintf(ifn, sizeof ifn, "%.*s", (int)pl, n);
    const uint64_t steamid = 0x0110000100000001ull;
    uint64_t r = 0;
    /* Spike profiler: only the RemoteStorage data path (k=0..4) is
     * timed; the branch falls through to the single RET(r) below. */
    int spk_remote = hp_spike_prof_on() && k >= 0 && k <= 4 &&
        (!strncmp(ifn, "STEAMREMOTESTORAGE_INTERFACE_VERSION", 36) ||
         !strncmp(ifn, "SteamRemoteStorage", 18));
    uint64_t spk_t0 = spk_remote ? w64_now_ns() : 0;
    uint64_t spk_bytes = spk_remote ? AU(3) : 0;
    int sret = 0;
    if (!strncmp(ifn, "SteamClient", 11)) {
        if (k == 0 || k == 1 || k == 2 || k == 3) { RET(1); } /* CreateSteamPipe / BRelease / ConnectToGlobalUser */
        if (k == 9) { make_iface(c, A(2) ? AS(2) : "SteamUtils009"); return; }
        if (k == 5 || k == 6 || k == 8 || (k >= 10 && k <= 18) || (k >= 22 && k <= 29) || k == 33 || k == 34) {
            const char *ver = A(3) ? AS(3) : NULL;
            make_iface(c, (ver && *ver) ? ver : "SteamGeneric");
            return;
        }
    } else if (!strncmp(ifn, "SteamUser", 9)) {
        if (k == 0 || k == 1) r = 1;
        else if (k == 2) sret = 1;
        else if (k == 6) { /* GetUserDataFolder(char *pchBuffer, int cubBuffer) */
            char *dst = AP(1); int32_t cap = AI(2);
            if (dst && cap > 0) { snprintf(dst, (size_t)cap, "C:\\Users\\Player\\SteamData"); r = 1; }
        }
        else if (k == 18) r = 0;
        else if (k == 23 || k == 24) r = 1;
    } else if (!strncmp(ifn, "SteamFriends", 12)) {
        if (k == 0) r = (uintptr_t)"Player";
        else if (k == 2) r = 1;
    } else if (!strncmp(ifn, "SteamUtils", 10)) {
        if (k == 2) r = 1;
        else if (k == 3) r = (uint64_t)time(NULL);
        else if (k == 4) r = (uintptr_t)"US";
        else if (k == 7) r = 255;
        else if (k == 8) r = 418370;                          /* RE Engine (2019) Steam AppID */
        else if (k == 10) { /* IsAPICallCompleted(hSteamAPICall, pbFailed) */
            if (A(2)) wr8(A(2), 0);
            r = (A(1) != 0) ? 1 : 0;
        }
        else if (k == 11) r = 0; /* GetAPICallFailureReason */
        else if (k == 12) { /* GetAPICallResult(hSteamAPICall, pCallback, cubCallback, iCallbackExpected, pbFailed) */
            if (A(5)) wr8(A(5), 0);
            r = (A(2) && apicall_fill_result(A(1), AP(2), AU(3))) ? 1 : 0;
        }
        else if (k == 21) r = (uintptr_t)"english";
    } else if (!strncmp(ifn, "STEAMAPPS_INTERFACE_VERSION", 27) || !strncmp(ifn, "SteamApps", 9)) {
        if (k == 0 || k == 6 || k == 7) r = 1;                /* BIsSubscribed, BIsSubscribedApp, BIsDlcInstalled */
        else if (k == 4) r = (uintptr_t)"english";
        else if (k == 5) r = (uintptr_t)"english";
        else if (k == 15) r = 0;
        else if (k == 19) r = 1;
        else if (k == 20) sret = 1;
    } else if (!strncmp(ifn, "STEAMREMOTESTORAGE_INTERFACE_VERSION", 36) || !strncmp(ifn, "SteamRemoteStorage", 18)) {
        /* ISteamRemoteStorage014 offline persistence under <userdir>/steam_saves/ */
        char sp[1280];
        if (k == 0) { /* FileWrite(pchFile, pvData, cubData) */
            const char *fn = A(1) ? AS(1) : NULL;
            const void *buf = AP(2);
            int32_t sz = AI(3);
            if (fn && buf && sz >= 0) {
                steam_save_path(fn, sp, sizeof sp);
                /* Invalidate before AND after: the first bump discards
                 * fills already in flight, the second evicts/discards
                 * anything a concurrent reader filled from the torn,
                 * half-written file. The cache is never populated from
                 * the write buffer. */
                rs_cache_invalidate(sp); /* integra: um memcache so (guard geracao) */
                FILE *fp = fopen(sp, "wb");
                if (fp) {
                    if (sz > 0) fwrite(buf, 1, (size_t)sz, fp);
                    fclose(fp);
                    rs_cache_invalidate(sp);
                    hp_w13_invalidate_path(sp);
                    r = 1;
                    w64_log("[steam] RemoteStorage FileWrite(%s, %d B) -> ok (memcache invalidated)", fn, sz);
                }
                rs_cache_invalidate(sp); /* integra: um memcache so (guard geracao) */
            }
        } else if (k == 1) { /* FileRead(pchFile, pvData, cubDataToRead) */
            const char *fn = A(1) ? AS(1) : NULL;
            void *buf = AP(2);
            int32_t sz = AI(3);
            if (fn && buf && sz > 0) {
                steam_save_path(fn, sp, sizeof sp);
                int hit = 0;
                uint32_t n = rs_cache_read(sp, 0, buf, (uint32_t)sz, &hit);
                if (n != (uint32_t)-1) {
                    r = n;
                    w64_log("[steam] RemoteStorage FileRead(%s, %d B) -> %llu%s", fn, sz,
                            (unsigned long long)r, hit == 1 ? " (memcache hit)" : hit == 2 ? " (memcache off)" : " (memcache fill)");
                }
            }
        } else if (k == 2) { /* FileWriteAsync(pchFile, pvData, cubData) -> SteamAPICall_t */
            const char *fn = A(1) ? AS(1) : NULL;
            const void *buf = AP(2);
            uint32_t sz = AU(3);
            int32_t er = 2; /* k_EResultFail */
            if (fn && (buf || sz == 0)) {
                steam_save_path(fn, sp, sizeof sp);
                rs_cache_invalidate(sp); /* integra: um memcache so (guard geracao) */
                char tmp[1300];
                snprintf(tmp, sizeof tmp, "%s.tmp", sp);
                FILE *fp = fopen(tmp, "wb");
                if (fp) {
                    size_t wn = sz > 0 ? fwrite(buf, 1, sz, fp) : 0;
                    fclose(fp);
                    if (wn == sz && rename(tmp, sp) == 0) { er = 1; rs_cache_invalidate(sp); } /* k_EResultOK */
                    else unlink(tmp);
                    hp_w13_invalidate_path(sp);
                    hp_w13_invalidate_path(tmp);
                }
                rs_cache_invalidate(sp); /* integra: um memcache so (guard geracao) */
            }
            r = apicall_add(1, er, 0, sz, NULL);
            w64_log("[steam] RemoteStorage FileWriteAsync(%s, %u B) -> call=%llu res=%d",
                    fn ? fn : "(null)", sz, (unsigned long long)r, er);
        } else if (k == 3) { /* FileReadAsync(pchFile, nOffset, cubToRead) -> SteamAPICall_t */
            const char *fn = A(1) ? AS(1) : NULL;
            uint32_t off = AU(2), sz = AU(3);
            int32_t er = 9; /* k_EResultFileNotFound */
            uint32_t got = 0;
            uint8_t *rbuf = NULL;
            if (fn) {
                steam_save_path(fn, sp, sizeof sp);
                if (sz == 0) {
                    struct stat st2;
                    er = (stat(sp, &st2) == 0) ? 1 : 9;
                } else {
                    rbuf = (uint8_t *)malloc(sz);
                    if (rbuf) {
                        int hit = 0;
                        uint32_t n = rs_cache_read(sp, off, rbuf, sz, &hit);
                        if (n != (uint32_t)-1) {
                            got = n;
                            er = 1; /* k_EResultOK */
                        } else {
                            free(rbuf); rbuf = NULL;
                        }
                    }
                }
                if (er != 1) { free(rbuf); rbuf = NULL; got = 0; }
            }
            r = apicall_add(2, er, off, got, rbuf);
            w64_log("[steam] RemoteStorage FileReadAsync(%s, off=%u, req=%u) -> call=%llu got=%u res=%d",
                    fn ? fn : "(null)", off, sz, (unsigned long long)r, got, er);
        } else if (k == 4) { /* FileReadAsyncComplete(hReadCall, pvBuffer, cubToRead) -> bool */
            uint64_t cid = A(1);
            void *dst = AP(2);
            uint32_t cap = AU(3);
            pthread_mutex_lock(&g_call_mu);
            for (int i = 0; i < MAX_STEAM_CALLS; i++) {
                if (g_apicalls[i].call_id == cid && g_apicalls[i].kind == 2) {
                    uint32_t cp = g_apicalls[i].cub_read < cap ? g_apicalls[i].cub_read : cap;
                    if (dst && g_apicalls[i].read_buf && cp > 0) memcpy(dst, g_apicalls[i].read_buf, cp);
                    free(g_apicalls[i].read_buf);
                    g_apicalls[i].read_buf = NULL;
                    g_apicalls[i].call_id = 0;
                    r = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&g_call_mu);
            w64_log("[steam] RemoteStorage FileReadAsyncComplete(call=%llu, cap=%u) -> %llu",
                    (unsigned long long)cid, cap, (unsigned long long)r);
        } else if (k == 5) { /* FileForget */
            r = 1;
        } else if (k == 6) { /* FileDelete */
            const char *fn = A(1) ? AS(1) : NULL;
            /* Single unlink: the integra merge duplicated this line and
             * the second unlink always failed, overwriting r with 0
             * (FileDelete reported failure after deleting). */
            if (fn) { steam_save_path(fn, sp, sizeof sp); r = (unlink(sp) == 0) ? 1 : 0; rs_cache_invalidate(sp); hp_w13_invalidate_path(sp); }
        } else if (k == 13 || k == 14) { /* FileExists / FilePersisted */
            const char *fn = A(1) ? AS(1) : NULL;
            struct stat st;
            if (fn) { steam_save_path(fn, sp, sizeof sp); r = (stat(sp, &st) == 0) ? 1 : 0; }
            if (!dup) w64_log("[steam] RemoteStorage #%d(%s) -> %llu", k, fn ? fn : "(null)", (unsigned long long)r);
        } else if (k == 15) { /* GetFileSize */
            const char *fn = A(1) ? AS(1) : NULL;
            struct stat st;
            if (fn) { steam_save_path(fn, sp, sizeof sp); r = (stat(sp, &st) == 0) ? (uint64_t)st.st_size : 0; }
        } else if (k == 16) { /* GetFileTimestamp */
            const char *fn = A(1) ? AS(1) : NULL;
            struct stat st;
            if (fn) { steam_save_path(fn, sp, sizeof sp); r = (stat(sp, &st) == 0) ? (uint64_t)st.st_mtime : 0; }
        } else if (k == 18) { /* GetFileCount */
            char dirp[1100];
            steam_save_dir(dirp, sizeof dirp);
            DIR *dp = opendir(dirp);
            int cnt = 0;
            if (dp) {
                struct dirent *de;
                while ((de = readdir(dp)) != NULL) if (de->d_name[0] != '.') cnt++;
                closedir(dp);
            }
            r = (uint64_t)cnt;
        } else if (k == 19) { /* GetFileNameAndSize(iFile, pnFileSizeInBytes) */
            static char s_fname[256];
            int want = AI(1), idx = 0;
            char dirp[1100];
            steam_save_dir(dirp, sizeof dirp);
            DIR *dp = opendir(dirp);
            if (dp) {
                struct dirent *de;
                while ((de = readdir(dp)) != NULL) {
                    if (de->d_name[0] == '.') continue;
                    if (idx++ == want) {
                        snprintf(s_fname, sizeof s_fname, "%s", de->d_name);
                        char fp2[1400]; struct stat st;
                        snprintf(fp2, sizeof fp2, "%s/%s", dirp, de->d_name);
                        if (A(2)) wr32(A(2), (stat(fp2, &st) == 0) ? (uint32_t)st.st_size : 0);
                        r = (uintptr_t)s_fname;
                        break;
                    }
                }
                closedir(dp);
            }
        } else if (k == 20) { /* GetQuota(pnTotalBytes, pnAvailableBytes) */
            if (A(1)) wr64(A(1), 100ull * 1024 * 1024);
            if (A(2)) wr64(A(2), 100ull * 1024 * 1024);
            r = 1;
        } else if (k == 21 || k == 22) { /* IsCloudEnabledForAccount / IsCloudEnabledForApp */
            r = 1;
        }
    }
    if (spk_t0) hp_spike_add(HP_SPIKE_REMOTE, (w64_now_ns() - spk_t0) / 1000ull, spk_bytes);
    if (sret) { wr64(c->rdx, steamid); r = c->rdx; }
    if (!dup) w64_log("[steam] %s -> %#llx%s", n, (unsigned long long)r, sret ? " (CSteamID)" : "");
    RET(r);
}

static void make_iface(CPU *c, const char *ver)
{
    if (!steam_fake()) RET(0);
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nif; i++) if (!strcmp(g_if[i]->ver, ver)) { pthread_mutex_unlock(&g_mu); RET((uintptr_t)&g_if[i]->self_vptr); }
    iface_t *f = calloc(1, sizeof *f);
    snprintf(f->ver, sizeof f->ver, "%s", ver);
    for (int k = 0; k < NMETH; k++) {
        char *nm = malloc(96);
        snprintf(nm, 96, "%s#%d", ver, k);
        f->vtbl[k] = w64_hostfn(nm, method);
    }
    f->self_vptr = (uint64_t)(uintptr_t)f->vtbl;
    if (g_nif < 64) g_if[g_nif++] = f;
    pthread_mutex_unlock(&g_mu);
    w64_log("[steam] interface %s -> fake", ver);
    RET((uintptr_t)&f->self_vptr);
}

static void SteamAPI_InitSafe_(CPU *c) { w64_log("[steam] SteamAPI_InitSafe -> %d", steam_fake()); RET(steam_fake() ? 1 : 0); }
static void SteamAPI_Init_(CPU *c) { w64_log("[steam] SteamAPI_Init -> %d", steam_fake()); RET(steam_fake() ? 1 : 0); }
static void SteamAPI_InitFlat_(CPU *c)
{
    /* SteamAPI_InitFlat(SteamErrMsg *pOutErrMsg) -> ESteamAPIInitResult (0 = OK, 2 = NoSteamClient) */
    if (A(0)) wr8(A(0), 0);
    w64_log("[steam] SteamAPI_InitFlat -> %s", steam_fake() ? "ok (fake)" : "no client");
    RET(steam_fake() ? 0 : 2);
}
static void SteamAPI_IsSteamRunning_(CPU *c) { RET(steam_fake() ? 1 : 0); }
static void SteamAPI_GetHSteamPipe_(CPU *c) { RET(steam_fake() ? 1 : 0); }
static void Steam_GetHSteamUserCurrent_(CPU *c) { RET(steam_fake() ? 1 : 0); }
static void SteamAPI_GetSteamInstallPath_(CPU *c) { RET((uintptr_t)"C:\\Steam"); }
static void SteamAPI_NoOp_(CPU *c) { RETV(); }
static void SteamAPI_Ret0_(CPU *c) { RET(0); }
static void SteamClient_(CPU *c) { make_iface(c, "SteamClient017"); }
static void SteamInternal_CreateInterface_(CPU *c) { make_iface(c, A(0) ? AS(0) : "SteamClient021"); }
static void SteamInternal_FindOrCreateUserInterface_(CPU *c) { make_iface(c, A(1) ? AS(1) : "?"); }
static void SteamInternal_FindOrCreateGameServerInterface_(CPU *c) { RET(0); }

static const w64_export_t steam_exports[] = {
    { "steam_api64.dll", "SteamAPI_RestartAppIfNecessary", SteamAPI_RestartAppIfNecessary_ },
    { "steam_api64.dll", "SteamInternal_SteamAPI_Init", SteamInternal_SteamAPI_Init_ },
    { "steam_api64.dll", "SteamAPI_InitFlat", SteamAPI_InitFlat_ },
    { "steam_api64.dll", "SteamAPI_Init", SteamAPI_Init_ },
    { "steam_api64.dll", "SteamAPI_InitSafe", SteamAPI_InitSafe_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_Init", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_RunFrame", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_GetNextCallback", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_FreeLastCallback", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_GetAPICallResult", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamAPI_ReleaseCurrentThreadMemory", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_IsSteamRunning", SteamAPI_IsSteamRunning_ },
    { "steam_api64.dll", "SteamAPI_GetHSteamUser", SteamAPI_GetHSteamUser_ },
    { "steam_api64.dll", "SteamAPI_GetHSteamPipe", SteamAPI_GetHSteamPipe_ },
    { "steam_api64.dll", "Steam_GetHSteamUserCurrent", Steam_GetHSteamUserCurrent_ },
    { "steam_api64.dll", "SteamAPI_GetSteamInstallPath", SteamAPI_GetSteamInstallPath_ },
    { "steam_api64.dll", "SteamClient", SteamClient_ },
    { "steam_api64.dll", "SteamAPI_RunCallbacks", SteamAPI_RunCallbacks_ },
    { "steam_api64.dll", "Steam_RunCallbacks", SteamAPI_RunCallbacks_ },
    { "steam_api64.dll", "Steam_RegisterInterfaceFuncs", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_SetBreakpadAppID", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_SetMiniDumpComment", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_SetTryCatchCallbacks", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_UseBreakpadCrashHandler", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_WriteMiniDump", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_Shutdown", SteamAPI_Shutdown_ },
    { "steam_api64.dll", "SteamAPI_RegisterCallback", SteamAPI_RegisterCallback_ },
    { "steam_api64.dll", "SteamAPI_UnregisterCallback", SteamAPI_UnregisterCallback_ },
    { "steam_api64.dll", "SteamAPI_RegisterCallResult", SteamAPI_RegisterCallResult_ },
    { "steam_api64.dll", "SteamAPI_UnregisterCallResult", SteamAPI_UnregisterCallResult_ },
    { "steam_api64.dll", "SteamInternal_ContextInit", SteamInternal_ContextInit_ },
    { "steam_api64.dll", "SteamInternal_CreateInterface", SteamInternal_CreateInterface_ },
    { "steam_api64.dll", "SteamInternal_FindOrCreateUserInterface", SteamInternal_FindOrCreateUserInterface_ },
    { "steam_api64.dll", "SteamInternal_FindOrCreateGameServerInterface", SteamInternal_FindOrCreateGameServerInterface_ },
    { "steam_api64.dll", "SteamGameServer_RunCallbacks", SteamGameServer_RunCallbacks_ },
    { "steam_api64.dll", "SteamGameServer_GetHSteamUser", SteamGameServer_GetHSteamUser_ },
    { "steam_api64.dll", "SteamGameServer_GetHSteamPipe", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamGameServer_BSecure", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamGameServer_InitSafe", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamGameServer_Shutdown", SteamGameServer_Shutdown_ },
    { "steam_api64.dll", "SteamGameServer_GetSteamID", SteamGameServer_GetSteamID_ },
    { "steam_api64.dll", "SteamInternal_GameServer_Init_V2", SteamInternal_GameServer_Init_V2_ },
    { 0 }
};
__attribute__((constructor(102))) static void steam_init(void) { w64_register(steam_exports); }
