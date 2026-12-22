/*
 * hp_dir_merge.h - merged game_dir + game_overlay directory listing
 * (Cheats & Mods: imported .pak mods live only in the overlay).
 *
 * Path translation already prefers an overlay file when opening by
 * name (w64_host_path), but enumeration (FindFirstFile/FindNextFile,
 * NtQueryDirectoryFile) listed ONE host directory, so a patch .pak
 * that exists only in <userdir>/game_overlay was invisible to a
 * guest scanning C:\Game for re_chunk_000.pak.patch_*.pak. The
 * helpers here compute the counterpart directory (game <-> overlay,
 * same relative subpath) and merge two listings with case-insensitive
 * dedupe where the overlay entry wins (it is the file an open by
 * that name would actually get). Outside the game tree there is no
 * counterpart and callers keep their exact old behaviour.
 *
 * Pure logic (no I/O): k32_file.c does the readdir/stat work and
 * this header is host-testable (tools/test_cheats_mods.c).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

typedef struct {
    char name[256];
    struct stat st;
    int has_stat;     /* 0: stat failed at listing time */
    int from_overlay; /* 1: overlay entry (wins dedupe) */
} hp_dir_entry_t;

static inline int hp_dir_name_ieq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    for (;; a++, b++) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
}

/* Merge base (game dir) + overlay listings into out[cap].
 * - Within one source, the first of a case-insensitive duplicate
 *   pair wins (NTFS could not hold both names anyway).
 * - An overlay entry replaces a same-name base entry in place
 *   (stable position, overlay stat/name win); new overlay names
 *   append in overlay order.
 * Returns the merged count, or -1 when cap is too small (caller
 * falls back; a truncated listing must never be served). */
static inline int hp_dir_merge(const hp_dir_entry_t *base, int n_base,
                               const hp_dir_entry_t *overlay, int n_overlay,
                               hp_dir_entry_t *out, int cap)
{
    if (n_base < 0 || n_overlay < 0 || cap < 0) return -1;
    if ((n_base > 0 && !base) || (n_overlay > 0 && !overlay) ||
        (cap > 0 && !out))
        return -1;
    int n = 0;
    for (int i = 0; i < n_base; i++) {
        int dup = 0;
        for (int j = 0; j < n; j++)
            if (hp_dir_name_ieq(out[j].name, base[i].name)) { dup = 1; break; }
        if (dup) continue;
        if (n >= cap) return -1;
        out[n] = base[i];
        out[n].from_overlay = 0;
        n++;
    }
    for (int i = 0; i < n_overlay; i++) {
        int at = -1;
        for (int j = 0; j < n; j++)
            if (hp_dir_name_ieq(out[j].name, overlay[i].name)) { at = j; break; }
        if (at >= 0) {
            if (out[at].from_overlay) continue; /* first overlay wins */
            out[at] = overlay[i];
            out[at].from_overlay = 1;
            continue;
        }
        if (n >= cap) return -1;
        out[n] = overlay[i];
        out[n].from_overlay = 1;
        n++;
    }
    return n;
}

/* If dir is the game dir (or a subdir of it), write the matching
 * overlay dir to out and set *dir_is_overlay=0. If dir is the
 * overlay dir (or a subdir), write the matching game dir and set
 * *dir_is_overlay=1. Returns 1 on a counterpart, 0 otherwise
 * (outside C:\Game: enumeration behaviour is unchanged).
 * Prefix matches require a '/' boundary, so "/x/game2" never
 * matches gamedir "/x/game". Trailing slashes on inputs are
 * tolerated. Overlay root is <userdir>/game_overlay. */
static inline int hp_overlay_counterpart(const char *dir,
                                         const char *gamedir,
                                         const char *userdir,
                                         char *out, size_t cap,
                                         int *dir_is_overlay)
{
    if (!dir || !*dir || !gamedir || !*gamedir ||
        !userdir || !*userdir || !out || cap == 0)
        return 0;
    /* Host defaults ("." / "./user") must not turn every relative
     * listing into a merge; on Android both roots are absolute. */
    if (dir[0] != '/' || gamedir[0] != '/' || userdir[0] != '/')
        return 0;
    char overlay_root[1200];
    size_t ul = strlen(userdir);
    while (ul > 1 && userdir[ul - 1] == '/') ul--;
    const char *suffix = "/game_overlay";
    size_t sl = strlen(suffix);
    if (ul + sl + 1 > sizeof overlay_root) return 0;
    memcpy(overlay_root, userdir, ul);
    memcpy(overlay_root + ul, suffix, sl + 1);

    size_t gl = strlen(gamedir);
    while (gl > 1 && gamedir[gl - 1] == '/') gl--;
    size_t ol = strlen(overlay_root);
    size_t dl = strlen(dir);
    while (dl > 1 && dir[dl - 1] == '/') dl--;

    /* Same tree on both sides would merge a dir with itself. */
    if (gl == ol && !strncmp(gamedir, overlay_root, gl)) return 0;

    /* Both roots can match when they are nested (userdir inside
     * the game dir puts game_overlay under gamedir; a gamedir
     * inside game_overlay is the mirror). The longest matching
     * root is the real owner of dir, so it decides the side. */
    int game_match = dl >= gl && !strncmp(dir, gamedir, gl) &&
                     (dl == gl || dir[gl] == '/');
    int overlay_match = dl >= ol && !strncmp(dir, overlay_root, ol) &&
                        (dl == ol || dir[ol] == '/');
    const char *rel = NULL;
    const char *other_root = NULL;
    size_t other_len = 0;
    int is_overlay = 0;
    if (game_match && (!overlay_match || gl > ol)) {
        rel = dir + gl;
        other_root = overlay_root;
        other_len = ol;
        is_overlay = 0;
    } else if (overlay_match) {
        rel = dir + ol;
        other_root = gamedir;
        other_len = gl;
        is_overlay = 1;
    } else {
        return 0;
    }
    size_t rel_len = dl - (size_t)(rel - dir);
    if (other_len + rel_len + 1 > cap) return 0;
    memcpy(out, other_root, other_len);
    memcpy(out + other_len, rel, rel_len);
    out[other_len + rel_len] = 0;
    if (dir_is_overlay) *dir_is_overlay = is_overlay;
    return 1;
}
