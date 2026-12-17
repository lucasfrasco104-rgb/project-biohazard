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

    /* Swapchain max3: cap only when Vulkan floor allows. */
    assert(hp_swapchain_count(4, 2, 1) == 3);
    assert(hp_swapchain_count(3, 2, 1) == 3);
    assert(hp_swapchain_count(7, 7, 1) == 7); /* min>3: cap skipped */
    assert(hp_swapchain_count(4, 2, 0) == 4); /* default legacy */
    assert(hp_swapchain_count(2, 2, 1) == 2);

    printf("OK sched logic (adpf-multi + topo + spin32/uclamp + swapchain-max3)\n");
    return 0;
}
