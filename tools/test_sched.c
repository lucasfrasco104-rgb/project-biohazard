/*
 * test_sched.c - host harness for hp_sched.h (scheduling experiments).
 * Build/run:
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *      -Iruntime/src tools/test_sched.c -o /tmp/test_sched
 *   /tmp/test_sched
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hp_sched.h"

int main(void)
{
    /* Opt-in parse: only exact "1" enables an experiment. */
    assert(hp_sched_env_on("1") == 1);
    assert(hp_sched_env_on(" 1 ") == 1);
    assert(hp_sched_env_on(NULL) == 0);
    assert(hp_sched_env_on("") == 0);
    assert(hp_sched_env_on("0") == 0);
    assert(hp_sched_env_on("10") == 0);
    assert(hp_sched_env_on("true") == 0);
    assert(hp_sched_env_on("1x") == 0);

    /* ADPF tid list: dedup, reject non-positive, respect cap. */
    int32_t tids[4] = { 0 };
    int n = 0;
    n = hp_sched_tid_add(tids, n, 4, 100);
    n = hp_sched_tid_add(tids, n, 4, 101);
    n = hp_sched_tid_add(tids, n, 4, 100); /* dup: game-main == worker */
    n = hp_sched_tid_add(tids, n, 4, 0);
    n = hp_sched_tid_add(tids, n, 4, -5);
    assert(n == 2 && tids[0] == 100 && tids[1] == 101);
    n = hp_sched_tid_add(tids, n, 4, 102);
    n = hp_sched_tid_add(tids, n, 4, 103);
    n = hp_sched_tid_add(tids, n, 4, 104); /* cap */
    assert(n == 4 && tids[3] == 103);
    assert(hp_sched_tid_add(NULL, 0, 4, 1) == 0);

    /* Refresh throttle: first due, then 2 s cadence, wrap-safe. */
    assert(hp_sched_refresh_due(1000, 0, HP_SCHED_ADPF_REFRESH_NS) == 1);
    assert(hp_sched_refresh_due(1000 + HP_SCHED_ADPF_REFRESH_NS - 1,
                                1000, HP_SCHED_ADPF_REFRESH_NS) == 0);
    assert(hp_sched_refresh_due(1000 + HP_SCHED_ADPF_REFRESH_NS,
                                1000, HP_SCHED_ADPF_REFRESH_NS) == 1);

    /* Topology masks on the G99 (6xA55 cap=512, 2xA76 cap=1024). */
    {
        long cap[8] = { 512, 512, 512, 512, 512, 512, 1024, 1024 };
        assert(hp_topo_mask(cap, 8, 0xff, HP_TOPO_BIG) == 0xc0);
        assert(hp_topo_mask(cap, 8, 0xff, HP_TOPO_WORKER) == 0x3c);
        assert(hp_topo_mask(cap, 8, 0xff, HP_TOPO_AUDIO_IO) == 0x03);
        /* Cpuset intersection: CPU7 not allowed -> big={6} only. */
        assert(hp_topo_mask(cap, 8, 0x7f, HP_TOPO_BIG) == 0x40);
        /* Homogeneous / missing data -> no topology (legacy). */
        long flat[4] = { 512, 512, 512, 512 };
        assert(hp_topo_mask(flat, 4, 0xf, HP_TOPO_BIG) == 0);
        long none[4] = { -1, -1, -1, -1 };
        assert(hp_topo_mask(none, 4, 0xf, HP_TOPO_WORKER) == 0);
        assert(hp_topo_mask(NULL, 8, 0xff, HP_TOPO_BIG) == 0);

        /* HP_TOPO_ADAPT on the G99 profile (2+6): worker spill mask
         * is workers|big = 0x3c|0xc0 = 0xfc; audio pair unchanged. */
        assert(hp_topo_is_2plus6(cap, 8, 0xff) == 1);
        assert(hp_topo_mask(cap, 8, 0xff, HP_TOPO_WORKER_ADAPT) == 0xfc);
        assert(hp_topo_mask(cap, 8, 0xff, HP_TOPO_AUDIO_IO) == 0x03);
        /* Allowed mask partial: one A76 excluded by cpuset -> no
         * adapt, exact normal worker mask. */
        assert(hp_topo_is_2plus6(cap, 8, 0x7f) == 0);
        assert(hp_topo_mask(cap, 8, 0x7f, HP_TOPO_WORKER_ADAPT) == 0x3c);
        /* Allowed mask partial: CPU1 excluded -> still 2+5, audio
         * pair is the first two allowed little {0,2}, workers the
         * rest {3,4,5}, adapt adds big {6,7}: 0x38|0xc0 = 0xf8,
         * and CPU1 never appears. */
        assert(hp_topo_is_2plus6(cap, 8, 0xfd) == 1);
        assert(hp_topo_mask(cap, 8, 0xfd, HP_TOPO_AUDIO_IO) == 0x05);
        assert(hp_topo_mask(cap, 8, 0xfd, HP_TOPO_WORKER) == 0x38);
        assert(hp_topo_mask(cap, 8, 0xfd, HP_TOPO_WORKER_ADAPT) == 0xf8);
        /* Only 3 little allowed -> refuse, normal worker mask. */
        assert(hp_topo_is_2plus6(cap, 8, 0xc7) == 0);
        assert(hp_topo_mask(cap, 8, 0xc7, HP_TOPO_WORKER_ADAPT)
               == hp_topo_mask(cap, 8, 0xc7, HP_TOPO_WORKER));
        /* 4+4: adapt == worker normal, no spill. */
        long cap44[8] = { 512, 512, 512, 512, 1024, 1024, 1024, 1024 };
        assert(hp_topo_is_2plus6(cap44, 8, 0xff) == 0);
        assert(hp_topo_mask(cap44, 8, 0xff, HP_TOPO_WORKER_ADAPT) == 0x0c);
        assert(hp_topo_mask(cap44, 8, 0xff, HP_TOPO_WORKER_ADAPT)
               == hp_topo_mask(cap44, 8, 0xff, HP_TOPO_WORKER));
        /* Homogeneous: no topology, adapt == worker == 0. */
        assert(hp_topo_is_2plus6(flat, 4, 0xf) == 0);
        assert(hp_topo_mask(flat, 4, 0xf, HP_TOPO_WORKER_ADAPT) == 0);
        /* Intermediate cluster (2 big + 2 mid + 4 little): refuse. */
        long capmid[8] = { 512, 512, 512, 512, 768, 768, 1024, 1024 };
        assert(hp_topo_is_2plus6(capmid, 8, 0xff) == 0);
        assert(hp_topo_mask(capmid, 8, 0xff, HP_TOPO_WORKER_ADAPT)
               == hp_topo_mask(capmid, 8, 0xff, HP_TOPO_WORKER));
        /* Missing capacity on an allowed cpu: unproven, refuse.
         * Same hole on a disallowed cpu does not block. */
        long caphole[8] = { 512, -1, 512, 512, 512, 512, 1024, 1024 };
        assert(hp_topo_is_2plus6(caphole, 8, 0xff) == 0);
        assert(hp_topo_is_2plus6(caphole, 8, 0xfd) == 1);
        assert(hp_topo_is_2plus6(NULL, 8, 0xff) == 0);
        assert(hp_topo_is_2plus6(cap, 8, 0) == 0);
        /* Log 10114: top-app cpuset with only the 2 A76 (allowed=0xc0).
         * HP_TOPO must not narrow: every class keeps the whole allowed
         * set (mask 0 = "no narrowing"), and adapt is proven big-only so
         * the nice hierarchy (main -12 > workers cap) stays on. */
        assert(hp_topo_allowed_single_class(cap, 8, 0xc0) == 1);
        assert(hp_topo_allowed_single_class(cap, 8, 0xfc) == 0);
        assert(hp_topo_allowed_single_class(cap, 8, 0) == 0);
        assert(hp_topo_allowed_single_class(NULL, 8, 0xc0) == 0);
        assert(hp_topo_is_big_only(cap, 8, 0xc0) == 1);
        assert(hp_topo_is_big_only(cap, 8, 0xff) == 0);
        assert(hp_topo_is_big_only(cap, 8, 0x40) == 1);
        assert(hp_topo_is_big_only(cap, 8, 0x3c) == 0);
        assert(hp_topo_is_big_only(flat, 4, 0xf) == 0);
        assert(hp_topo_is_big_only(NULL, 8, 0xc0) == 0);
        assert(hp_topo_is_big_only(caphole, 8, 0xc0) == 1);
        assert(hp_topo_is_big_only(cap44, 8, 0xf0) == 1);
        assert(hp_topo_is_big_only(capmid, 8, 0xc0) == 1);
        assert(hp_topo_is_big_only(capmid, 8, 0x30) == 0);
        assert(hp_topo_mask(cap, 8, 0xc0, HP_TOPO_WORKER) == 0);
        assert(hp_topo_mask(cap, 8, 0xc0, HP_TOPO_AUDIO_IO) == 0);
        /* BIG on a homogeneous cpuset: 0 = no narrowing (keeps 0xc0). */
        assert(hp_topo_mask(cap, 8, 0xc0, HP_TOPO_BIG) == 0);
        /* Legacy (HP_TOPO off) placement on the big-only cpuset: a
         * little-pref worker keeps BOTH A76 (0 = no narrowing) instead
         * of being pinned to the single escape core (0x40). Big-pref
         * has no core to add (0 = keep the whole allowed set too).
         * Full 2+6 masks unchanged. */
        assert(hp_topo_legacy_mask(cap, 8, 0xc0, 0) == 0);
        assert(hp_topo_legacy_mask(cap, 8, 0xc0, 1) == 0);
        assert(hp_topo_legacy_mask(cap, 8, 0xff, 1) == 0xe0);
        assert(hp_topo_legacy_mask(cap, 8, 0xff, 0) == 0x7f);
        assert(hp_topo_legacy_mask(cap, 8, 0x7f, 1) == 0x60);
        /* Allowed set = little only (0x3f) and a big-pref thread: the
         * old loop pinned it to the last allowed core (one A55).
         * New rule: no core of the preferred class -> do not narrow. */
        assert(hp_topo_legacy_mask(cap, 8, 0x3f, 1) == 0);
        assert(hp_topo_legacy_mask(cap, 8, 0x3f, 0) == 0);
        assert(hp_topo_legacy_mask(flat, 4, 0xf, 0) == 0);
        assert(hp_topo_legacy_mask(cap, 8, 0, 0) == 0);
    }

    /* Spin cap + uclamp parse. */
    assert(hp_sched_spin_limit("1", 64) == 32);
    assert(hp_sched_spin_limit("1", 256) == 32);
    assert(hp_sched_spin_limit(NULL, 64) == 64);
    assert(hp_sched_spin_limit("0", 256) == 256);
    assert(hp_sched_uclamp_min(NULL, NULL) == -1);
    assert(hp_sched_uclamp_min("0", "768") == -1);
    assert(hp_sched_uclamp_min("1", NULL) == 768);
    assert(hp_sched_uclamp_min("1", "512") == 512);
    assert(hp_sched_uclamp_min("1", "9999") == 1024);
    assert(hp_sched_uclamp_min("1", "-3") == 0);
    assert(hp_sched_uclamp_min("1", "abc") == 768);

    /* Worker nice boost (6.0.4): normal/above -> -8 floor,
     * below-normal respected, kill-switch exact. */
    assert(hp_worker_nice(0, NULL) == -8);
    assert(hp_worker_nice(-6, NULL) == -8);
    assert(hp_worker_nice(-10, NULL) == -10);
    assert(hp_worker_nice(-16, NULL) == -16);
    assert(hp_worker_nice(4, NULL) == 4);
    assert(hp_worker_nice(10, NULL) == 10);
    assert(hp_worker_nice(0, "0") == 0);
    assert(hp_worker_nice(0, "1") == -8);

    /* HP_TOPO_ADAPT nice hierarchy: ladder, session gate, worker
     * cap = achieved+4 floored at -8, cap applied over guest
     * HIGHEST/TIME_CRITICAL, NO_CAP == hp_worker_nice exactly. */
    {
        int steps[3] = { 0, 0, 0 };
        assert(hp_topo_adapt_ladder(steps, 3) == 3);
        assert(steps[0] == -12 && steps[1] == -8 && steps[2] == -4);
        assert(hp_topo_adapt_ladder(steps, 0) == 0);
        assert(hp_topo_adapt_session_ok(-12) == 1);
        assert(hp_topo_adapt_session_ok(-8) == 1);
        assert(hp_topo_adapt_session_ok(-4) == 0);
        assert(hp_topo_adapt_session_ok(0) == 0);
        assert(hp_topo_adapt_cap_for_achieved(-12) == -8);
        assert(hp_topo_adapt_cap_for_achieved(-10) == -6);
        assert(hp_topo_adapt_cap_for_achieved(-8) == -4);
        assert(hp_topo_adapt_cap_for_achieved(-16) == -8); /* floor */
        assert(hp_topo_adapt_cap_for_achieved(0) == 4);
        /* Cap -8 (main at -12): guest -10/-16 workers held at -8,
         * normal worker still -8, below-normal respected. */
        assert(hp_worker_nice_adapt(-16, NULL, -8) == -8);
        assert(hp_worker_nice_adapt(-10, NULL, -8) == -8);
        assert(hp_worker_nice_adapt(0, NULL, -8) == -8);
        assert(hp_worker_nice_adapt(4, NULL, -8) == 4);
        /* Cap -4 (main only reached -8): boost held at -4. */
        assert(hp_worker_nice_adapt(0, NULL, -4) == -4);
        assert(hp_worker_nice_adapt(-16, NULL, -4) == -4);
        /* Boost kill-switch + adapt: base respected but still capped. */
        assert(hp_worker_nice_adapt(0, "0", -8) == 0);
        assert(hp_worker_nice_adapt(-16, "0", -8) == -8);
        /* Adapt off: identical to hp_worker_nice for every base. */
        for (int b = -16; b <= 10; b++)
            assert(hp_worker_nice_adapt(b, NULL, HP_TOPO_ADAPT_NO_CAP)
                   == hp_worker_nice(b, NULL));
        /* Inherited-nice clamp: a thread spawned by boosted
         * main/present inherits -12 and is bounded to the cap;
         * at/above cap and adapt-off pass through unchanged. */
        assert(hp_topo_adapt_clamp_nice(-12, -8) == -8);
        assert(hp_topo_adapt_clamp_nice(-16, -4) == -4);
        assert(hp_topo_adapt_clamp_nice(-8, -8) == -8);
        assert(hp_topo_adapt_clamp_nice(0, -8) == 0);
        assert(hp_topo_adapt_clamp_nice(10, -8) == 10);
        assert(hp_topo_adapt_clamp_nice(-12, HP_TOPO_ADAPT_NO_CAP) == -12);
    }

    /* HP_CPUSET_FOLLOW: SoC-wide masks, independent of the cpuset of
     * the moment. G99 2+6: whole SoC 0xff, big cluster 0xc0. A hole
     * in the capacity table drops that cpu from both masks. */
    {
        long cap[8] = { 512, 512, 512, 512, 512, 512, 1024, 1024 };
        long hole[8] = { 512, -1, 512, 512, 512, 512, 1024, 1024 };
        long flat[4] = { 512, 512, 512, 512 };
        long none[4] = { -1, -1, -1, -1 };
        long mid[8] = { 512, 512, 512, 512, 768, 768, 1024, 1024 };
        assert(hp_topo_soc_mask(cap, 8) == 0xff);
        assert(hp_topo_big_mask_all(cap, 8) == 0xc0);
        assert(hp_topo_soc_mask(hole, 8) == 0xfd);
        assert(hp_topo_big_mask_all(hole, 8) == 0xc0);
        assert(hp_topo_big_mask_all(flat, 4) == 0xf); /* homogeneous */
        assert(hp_topo_soc_mask(flat, 4) == 0xf);
        assert(hp_topo_soc_mask(mid, 8) == 0xff);
        assert(hp_topo_big_mask_all(mid, 8) == 0xc0); /* only max */
        assert(hp_topo_soc_mask(none, 4) == 0);
        assert(hp_topo_big_mask_all(none, 4) == 0);
        assert(hp_topo_soc_mask(NULL, 8) == 0);
        assert(hp_topo_big_mask_all(NULL, 8) == 0);
        assert(hp_topo_soc_mask(cap, 0) == 0);
        assert(hp_topo_big_mask_all(cap, 65) == 0);
        /* Follow placement: big role keeps big & cpuset, never empty;
         * when the cpuset has no big core the big role follows it. */
        uint64_t soc = hp_topo_soc_mask(cap, 8);
        uint64_t big = hp_topo_big_mask_all(cap, 8);
        assert(hp_topo_is_2plus6(cap, 8, soc) == 1); /* adapt on */
        assert((big & 0xc0) == 0xc0); /* cpuset closed: big unchanged */
        assert((big & 0xff) == 0xc0); /* cpuset open: big pinned */
        assert((big & 0x3f) == 0);    /* little-only: follow it */
        assert((big & 0x7f) == 0x40); /* one A76 left: pin it */
        /* Final own masks written by pref() in follow mode: SoC class
         * masks, never intersected with the cpuset (so they follow it
         * when the system opens 0-7 or closes back to 0xc0). */
        assert(hp_topo_follow_mask(cap, 8, HP_TOPO_BIG) == 0xc0);
        assert(hp_topo_follow_mask(cap, 8, HP_TOPO_AUDIO_IO) == 0x03);
        assert(hp_topo_follow_mask(cap, 8, HP_TOPO_WORKER) == 0x3c);
        assert(hp_topo_follow_mask(cap, 8, HP_TOPO_WORKER_ADAPT) == 0xfc);
        assert(hp_topo_follow_mask(hole, 8, HP_TOPO_BIG) == 0xc0);
        assert(hp_topo_follow_mask(hole, 8, HP_TOPO_AUDIO_IO) == 0x05);
        assert(hp_topo_follow_mask(hole, 8, HP_TOPO_WORKER) == 0x38);
        assert(hp_topo_follow_mask(none, 4, HP_TOPO_BIG) == 0);
        assert(hp_topo_follow_mask(NULL, 8, HP_TOPO_WORKER) == 0);
        assert(hp_topo_follow_mask(flat, 4, HP_TOPO_BIG) == 0xf);
        /* Big role on a closed cpuset (0xc0): own must still be set
         * to 0xc0 (the "already" shortcut is little/worker only),
         * so it never slips onto an A55 when the cpuset opens. */
        uint64_t own_big = hp_topo_follow_mask(cap, 8, HP_TOPO_BIG);
        assert(own_big != 0 && own_big == 0xc0);
        /* Follow own-mask clamp (EINVAL when want has no cpu in the
         * cpuset, lulu measured): audio/IO 0x03 and workers 0x3c are
         * disjoint from a closed cpuset 0xc0, so own becomes
         * want | cpuset = 0xc3 / 0xfc (closed effective 0xc0; open
         * effective = the wanted little cores + big). A mask that
         * already touches the cpuset is unchanged; BIG 0xc0 stays
         * 0xc0; open cpuset 0xff keeps every class mask; no cpuset
         * data or no want stays 0 (full). */
        uint64_t cls_a = hp_topo_follow_mask(cap, 8, HP_TOPO_AUDIO_IO);
        uint64_t cls_w = hp_topo_follow_mask(cap, 8, HP_TOPO_WORKER);
        uint64_t cls_wa = hp_topo_follow_mask(cap, 8, HP_TOPO_WORKER_ADAPT);
        assert(hp_topo_follow_clamp(cls_a, 0xc0) == 0xc3);
        assert(hp_topo_follow_clamp(cls_w, 0xc0) == 0xfc);
        assert(hp_topo_follow_clamp(cls_wa, 0xc0) == 0xfc); /* already touches */
        assert(hp_topo_follow_clamp(own_big, 0xc0) == 0xc0);
        assert(hp_topo_follow_clamp(cls_a, 0xff) == 0x03);
        assert(hp_topo_follow_clamp(cls_w, 0xff) == 0x3c);
        assert(hp_topo_follow_clamp(cls_a, 0x01) == 0x03); /* touches cpu0 */
        assert(hp_topo_follow_clamp(cls_w, 0x01) == 0x3d); /* touches cpu0 */
        assert(hp_topo_follow_clamp(cls_a, 0x30) == 0x33); /* closed little 4-5 */
        assert(hp_topo_follow_clamp(cls_a, 0x00) == 0x03); /* no data: keep want */
        assert(hp_topo_follow_clamp(0, 0xc0) == 0);
        assert((hp_topo_follow_clamp(cls_a, 0xc0) & 0xc0) == 0xc0);
        assert((hp_topo_follow_clamp(cls_w, 0xc0) & 0x3c) == 0x3c);
        /* HP_CPUSET_FOLLOW_LITTLE=1 (opt-in, default OFF, A/B): the
         * worker class stays HP_TOPO_WORKER (0x3c) even with adapt on.
         * Off = exact today's choice (adapt -> 0xfc, no adapt -> 0x3c).
         * On + closed cpuset 0xc0: clamp(0x3c, 0xc0) = 0xfc (effective
         * 0xc0, identical to today); on + open cpuset 0xff: 0x3c. */
        assert(hp_topo_follow_worker_cls(0, 0) == HP_TOPO_WORKER);
        assert(hp_topo_follow_worker_cls(1, 0) == HP_TOPO_WORKER_ADAPT);
        assert(hp_topo_follow_worker_cls(0, 1) == HP_TOPO_WORKER);
        assert(hp_topo_follow_worker_cls(1, 1) == HP_TOPO_WORKER);
        uint64_t cls_little = hp_topo_follow_mask(cap, 8,
                hp_topo_follow_worker_cls(1, 1));
        assert(cls_little == 0x3c);
        assert(hp_topo_follow_clamp(cls_little, 0xc0) == 0xfc);
        assert((hp_topo_follow_clamp(cls_little, 0xc0) & 0xc0) == 0xc0);
        assert(hp_topo_follow_clamp(cls_little, 0xff) == 0x3c);
        uint64_t cls_adapt = hp_topo_follow_mask(cap, 8,
                hp_topo_follow_worker_cls(1, 0));
        assert(cls_adapt == 0xfc);
        uint64_t cls_plain = hp_topo_follow_mask(cap, 8,
                hp_topo_follow_worker_cls(0, 0));
        assert(cls_plain == 0x3c);
    }

    /* HP_CPUSET_FOLLOW_DXVK: the /proc/self/task scan matches the DXVK
     * plugin threads by comm prefix "dxvk-". Exact "dxvk-" and any
     * "dxvk-..." match; "dxvk" (no dash), other names, "" and NULL do
     * not. */
    assert(hp_topo_comm_is_dxvk("dxvk-submit") == 1);
    assert(hp_topo_comm_is_dxvk("dxvk-queue") == 1);
    assert(hp_topo_comm_is_dxvk("dxvk-cs") == 1);
    assert(hp_topo_comm_is_dxvk("dxvk-") == 1);
    assert(hp_topo_comm_is_dxvk("dxvk") == 0);
    assert(hp_topo_comm_is_dxvk("guest-worker") == 0);
    assert(hp_topo_comm_is_dxvk("") == 0);
    assert(hp_topo_comm_is_dxvk(NULL) == 0);

    /* Swapchain max3: cap only when Vulkan floor allows. */
    assert(hp_swapchain_count(4, 2, 1) == 3);
    assert(hp_swapchain_count(3, 2, 1) == 3);
    assert(hp_swapchain_count(7, 7, 1) == 7); /* min>3: cap skipped */
    assert(hp_swapchain_count(4, 2, 0) == 4); /* default legacy */
    assert(hp_swapchain_count(2, 2, 1) == 2);

    /* 10120 HP_CPUSET_FOLLOW_LITTLE escape threshold: 20% of one core
     * over the interval (>=, integer ms), never for windows shorter
     * than 1 s. */
    assert(HP_LITTLE_ESCAPE_PCT == 20);
    assert(hp_topo_little_escape_due(400, 2000) == 1);   /* exact 20% */
    assert(hp_topo_little_escape_due(401, 2000) == 1);
    assert(hp_topo_little_escape_due(399, 2000) == 0);   /* 19,95% */
    assert(hp_topo_little_escape_due(200, 1000) == 1);   /* exact 1 s */
    assert(hp_topo_little_escape_due(199, 1000) == 0);
    assert(hp_topo_little_escape_due(500, 999) == 0);    /* window < 1 s */
    assert(hp_topo_little_escape_due(0, 0) == 0);
    assert(hp_topo_little_escape_due(0, 2000) == 0);
    assert(hp_topo_little_escape_due(2000, 2000) == 1);  /* 100%: spin */
    assert(hp_topo_little_escape_due(399, 0) == 0);
    /* uint64 math does not overflow at long uptimes (1 h window) */
    assert(hp_topo_little_escape_due(720000, 3600000) == 1);
    assert(hp_topo_little_escape_due(719999, 3600000) == 0);

    printf("OK sched logic (adpf-multi + topo + topo-adapt 2+6/nice-cap + spin32/uclamp + worker-boost + swapchain-max3 + dxvk-comm)\n");
    return 0;
}
