/* Pure GPU-name classification for the Vulkan driver Auto choice
 * (vk_driver.cpp). Header-only and free of Android/Vulkan includes so
 * the host test (tools/test_vk_gpu_classify.cpp) can compile it as-is.
 *
 * Vendor gate mirrors the loader's existing rule: a positively known
 * non-Qualcomm vendor (e.g. Mali 0x13B5) is never Adreno; an unknown
 * vendor (0, detection failed) still classifies by name, which is how
 * the kgsl gpu_model string ("Adreno830v2") worked before. */
#ifndef RE2_VK_GPU_CLASSIFY_H
#define RE2_VK_GPU_CLASSIFY_H

#include <cctype>
#include <cstdint>
#include <string>

namespace re2vk {

/* Adreno generation digit (6, 7, 8, ...) from names such as
 * "Adreno830v2", "Adreno (TM) 830" or "Adreno 730"; 0 when the name
 * is not a positively identified Adreno model. The model number must
 * have at least two digits so a stray digit in a marketing suffix
 * cannot invent a generation. */
inline int adrenoGeneration(const std::string& raw, uint32_t vendorId) {
    if (vendorId != 0 && vendorId != 0x5143) return 0; /* 0x5143 = Qualcomm */
    std::string lower;
    lower.reserve(raw.size());
    for (char c : raw)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    size_t pos = lower.find("adreno");
    if (pos == std::string::npos) return 0;
    pos += 6;
    while (pos < lower.size() && !std::isdigit(static_cast<unsigned char>(lower[pos]))) ++pos;
    if (pos + 1 >= lower.size()
            || !std::isdigit(static_cast<unsigned char>(lower[pos + 1])))
        return 0;
    return lower[pos] - '0';
}

/* Adreno 8xx/Gen8 (Snapdragon 8 Elite class): Auto uses the bundled
 * Turnip Gen8 V39 chain. Proven on SM-S936B (Adreno830v2) with the
 * imported Gen8 V39 + DXVK 3.2.1; stock System Vulkan in Auto was
 * the black-screen-with-FPS-counter combination there. */
inline bool isAdreno8xx(const std::string& raw, uint32_t vendorId) {
    return adrenoGeneration(raw, vendorId) == 8;
}

/* Legacy Auto-Turnip (bundled v26) rule, unchanged: Adreno 6xx
 * always; Adreno 7xx only when the stock driver reports Vulkan
 * < 1.3 (sysVkBelow13, computed by the caller from the Vulkan API
 * version). Adreno 8xx is NOT here: it takes the Gen8 chain above,
 * never v26-first and never System-first. */
inline bool isLegacyTurnipAutoGpu(const std::string& raw, uint32_t vendorId,
                                  bool sysVkBelow13) {
    int gen = adrenoGeneration(raw, vendorId);
    if (gen == 6) return true;
    if (gen == 7 && sysVkBelow13) return true;
    return false;
}

} /* namespace re2vk */

#endif /* RE2_VK_GPU_CLASSIFY_H */
