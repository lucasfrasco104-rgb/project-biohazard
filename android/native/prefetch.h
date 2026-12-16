/*
 * prefetch.h - async page-cache warm-up (night-sprint item A1).
 *
 * hp_prefetch_start() spawns one detached, low-priority thread that issues
 * posix_fadvise(POSIX_FADV_WILLNEED) for the files the boot path is about
 * to read anyway: JIT cache, game .pak heads, DXVK/pipeline/Mesa caches
 * and save files. It only hints the kernel; it never reads file contents
 * into the process, never writes, and never blocks the caller.
 */
#ifndef HP_PREFETCH_H
#define HP_PREFETCH_H

#ifdef __cplusplus
extern "C" {
#endif

/* One-shot: extra calls are no-ops. Reads w64_gamedir / w64_userdir and
 * W64_SAVEDIR at call time. Kill-switch: HP_PREFETCH=0. Budgets:
 * HP_PREFETCH_MAX_MB (JIT+DXVK caches, default 448) and
 * HP_PREFETCH_PAK_MB (pak heads total, default 32). */
void hp_prefetch_start(void);

#ifdef __cplusplus
}
#endif

#endif /* HP_PREFETCH_H */
