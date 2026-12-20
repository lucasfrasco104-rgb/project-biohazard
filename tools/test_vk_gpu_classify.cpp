/* Host test for android/native/vk_gpu_classify.h (pure, no Android).
 * Run: g++ -std=c++17 -Wall -Wextra -o /tmp/test_vk_gpu_classify \
 *          tools/test_vk_gpu_classify.cpp && /tmp/test_vk_gpu_classify */
#include "../android/native/vk_gpu_classify.h"

#include <cstdio>

static int failures = 0;
static void check(const char* name, bool actual, bool expected) {
    bool ok = actual == expected;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}

int main() {
    using namespace re2vk;
    const uint32_t kQualcomm = 0x5143, kArm = 0x13B5, kUnknown = 0;

    /* The friend's phone: kgsl and Vulkan spellings of the same GPU. */
    check("Adreno830v2 is 8xx", isAdreno8xx("Adreno830v2", kQualcomm), true);
    check("Adreno (TM) 830 is 8xx", isAdreno8xx("Adreno (TM) 830", kQualcomm), true);
    check("Adreno 840 is 8xx", isAdreno8xx("Adreno 840", kQualcomm), true);
    check("8xx name, unknown vendor", isAdreno8xx("Adreno830v2", kUnknown), true);
    check("8xx name, Mali vendor gated", isAdreno8xx("Adreno830v2", kArm), false);
    check("8xx not legacy-auto", isLegacyTurnipAutoGpu("Adreno830v2", kQualcomm, true), false);

    /* Legacy rule unchanged: 6xx always, 7xx only below Vulkan 1.3. */
    check("Adreno 650 legacy", isLegacyTurnipAutoGpu("Adreno (TM) 650", kQualcomm, false), true);
    check("Adreno 730 legacy <1.3", isLegacyTurnipAutoGpu("Adreno (TM) 730", kQualcomm, true), true);
    check("Adreno 730 not legacy >=1.3", isLegacyTurnipAutoGpu("Adreno (TM) 730", kQualcomm, false), false);
    check("Adreno 740 not 8xx", isAdreno8xx("Adreno (TM) 740", kQualcomm), false);

    /* Non-Adreno / unparseable names never classify. */
    check("Mali-G57 not 8xx", isAdreno8xx("Mali-G57 MC2", kArm), false);
    check("Mali-G57 not legacy", isLegacyTurnipAutoGpu("Mali-G57 MC2", kArm, true), false);
    check("empty not 8xx", isAdreno8xx("", kQualcomm), false);
    check("unknown not legacy", isLegacyTurnipAutoGpu("unknown", kUnknown, true), false);
    check("single digit no generation", isAdreno8xx("Adreno 8", kQualcomm), false);

    std::printf(failures ? "FAILURES: %d\n" : "ALL PASS\n", failures);
    return failures ? 1 : 0;
}
