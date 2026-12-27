// Custom Vulkan driver loader via libadrenotools (BSD-2-Clause) for Project Biohazard (RE Engine 2017).
// Supports:
//   - RE2_VK_DRIVER=auto   : Auto-select bundled Turnip Gen8 V39 > v27 > v26 > System on
//                            Adreno 8xx/Gen8 (proven SM-S936B/Adreno830v2 + DXVK 3.2.1; stock
//                            System there was black screen + FPS counter), bundled Mesa Turnip
//                            v26 on Adreno 6xx and 7xx with stock Vulkan < 1.3, System Vulkan on
//                            Adreno 7xx >= 1.3; on Mali/Immortalis/Xclipse (ARM vendor 0x13B5) the
//                            chain is imported (PanVK preferred, installed deliberately) >
//                            bundled PanVK FristOneRR v4.0.1 (RE2_VK_BUNDLED_PANVK_DIR/LIB/NAME,
//                            the 6.0.4 definitive default) > bundled PanVK faux123 rc17
//                            (RE2_VK_FALLBACK_PANVK_DIR/LIB/NAME) > System. A candidate that
//                            fails to load/probe -- or, when DXVK 3.2.1 is requested, lacks
//                            its required Vulkan 1.3 + extensions -- falls through to the
//                            next; the last candidate is accepted even without the 3.2.1
//                            requirements and android_main then falls back to DXVK 2.6.9
//                            (RE2_VK_DXVK321_OK=0). Explicit custom selections get the same
//                            fallback when the launcher offers one (explicit FristOneRR).
//   - RE2_VK_DRIVER=turnip27: Bundled Turnip v27.0.0-R3 (libvulkan_turnip27.so, StevenMXZ
//                            v40 / Mesa 27.0.0, Adreno 6xx/7xx/8xx), explicit selection (also the
//                            Auto fallback behind Gen8 V39 on Adreno 8xx); falls
//                            back to bundled v26, then System, on load/probe failure.
//   - RE2_VK_DRIVER=turnip : Bundled Turnip v26.0.0 R8 Gmem (libvulkan_turnip.so, K11MCH1 /
//                            Mesa 26.0.0-devel); also the Adreno 6xx / legacy-7xx Auto driver.
//   - RE2_VK_DRIVER=turnipgen8: Bundled Turnip Gen8 V39 (libvulkan_turnip_gen8.so,
//                            StevenMXZ v39 / Mesa v27-R2, Adreno 8xx/Gen8 only); explicit
//                            selection AND the Adreno 8xx Auto default; falls back to
//                            bundled v27 > v26, then System.
//   - RE2_VK_DRIVER=panvk-jim-r11: Bundled PanVK JimVulkan mali-panvk r11
//                            (libvulkan_panvk_jim.so, Mesa 27.0.0-devel kbase port, Mali
//                            Bifrost/Valhall), explicit only, never the Auto default;
//                            falls back, logged, to FristOneRR > rc17 > System.
//   - RE2_VK_DRIVER=malisx2-valkyrie: Bundled ValkyrieVK 0.2.0 malisx2 0.7.1 + Valhall
//                            fix (libvulkan_malisx2_valkyrie.so, experimental Mali-G57),
//                            explicit only, NEVER the default. malisx2 has no
//                            VK_EXT_map_memory_placed and may draw nothing in apps that
//                            do not supply guest-address memory; same logged fallback.
//   Mali selections (panvk-jim-r11/malisx2-valkyrie/Mali-named imports) are gated on the
//   ARM vendor ID 0x13B5 exactly like Adreno selections are gated on 0x5143: on a
//   positively non-Mali GPU they are never loaded and fall back, logged, to Auto.
//   - RE2_VK_DRIVER=qualcomm886 / qualcomm891: IMPORT-ONLY Qualcomm proprietary slots
//                            (v886.6 Adreno 7xx / v891.17 Adreno 8xx). No Qualcomm binary
//                            is bundled (proprietary, extracted from firmware, no
//                            redistribution licence); the slot activates a matching
//                            user-imported package, else falls back, logged, to Auto.
//   Adreno selections (turnip27/turnip/qualcomm*/Adreno-named imports) are gated on the
//   Qualcomm vendor ID 0x5143: on a positively non-Adreno GPU (e.g. Mali 0x13B5) they are
//   never loaded; selection falls back, logged, to Auto (Mali: FristOneRR > rc17 > System).
//   - RE2_VK_DRIVER=system : Force stock System Vulkan driver.
//   - RE2_VK_DRIVERS_DIR   : Directory with installed custom drivers (filesDir/drivers); used by
//                            the Mali auto-pick above. Set by the launcher (Re7Activity).
//   - RE2_VK_DRIVER_DIR + RE2_VK_DRIVER_LIB : Load user-imported custom Vulkan driver (.zip/.so)
//                            via libadrenotools with safe automatic fallback to System Vulkan.
//
// Two-stage SELinux-safe GPU detection: /sys/class/kgsl/kgsl-3d0/gpu_model with fallback through
// system libvulkan.so -> vkGetPhysicalDeviceProperties (vendorID == 0x5143).
#include <android/log.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "vk_gpu_classify.h"
#ifdef RE2_ADRENOTOOLS
#include <adrenotools/driver.h>
#include <vulkan/vulkan.h>
#endif

static void* g_vk_gipa = nullptr;
static char g_vk_summary[512] = "Vulkan driver: System (default)";
static char g_vk_gpu[128] = "unknown";

extern "C" void* re2GetVulkanInstanceProcAddr(void) { return g_vk_gipa; }
extern "C" const char* re2GetVulkanDriverSummary(void) { return g_vk_summary; }
extern "C" const char* re2GetDetectedGpu(void) { return g_vk_gpu; }

static void setSummary(const char* fmt, const char* a, const char* b = "",
                       const char* c = "", const char* d = "") {
    std::snprintf(g_vk_summary, sizeof(g_vk_summary), fmt, a ? a : "",
                  b ? b : "", c ? c : "", d ? d : "");
    __android_log_print(ANDROID_LOG_INFO, "RE2Recomp", "%s", g_vk_summary);
}

/* FristOneRR v3.7.0 TEST driver cache guard (reviewer ressalva,
 * 2026-12-27): Re7Activity points RE2_MESA_CACHE_DIR at the
 * separate mesa_cache_frist370 dir when the pre-Kraid test driver
 * is selected, and android_main mirrors it into
 * MESA_SHADER_CACHE_DIR/XDG_CACHE_HOME before this preflight. If
 * v3.7.0 extracted but then fails to load/probe here, the
 * fallback session (rc17, System, or Auto on Adreno) would
 * otherwise write another driver's compiled binaries into the
 * test driver's cache dir. So once the effective driver is
 * chosen: if its name does not contain "v3.7.0" and a cache env
 * still ends in mesa_cache_frist370, switch it to the sibling
 * mesa_cache dir. This runs inside re2LoadCustomVulkanDriver,
 * before android_main loads DXVK / creates any device, so the
 * driver that actually compiles shaders sees the right dir.
 * No-op in every normal session (env never has that suffix). */
static void fixMesaCacheForEffectiveDriver(const char* effectiveName) {
    if (effectiveName && std::strstr(effectiveName, "v3.7.0")) return;
    static const char* kEnvs[] = {
        "MESA_SHADER_CACHE_DIR", "XDG_CACHE_HOME", "RE2_MESA_CACHE_DIR" };
    static const char kSuffix[] = "mesa_cache_frist370";
    const size_t suffixLen = sizeof(kSuffix) - 1;
    for (const char* env : kEnvs) {
        const char* cur = std::getenv(env);
        if (!cur) continue;
        std::string path(cur);
        while (path.size() > 1 && path.back() == '/') path.pop_back();
        if (path.size() < suffixLen
                || path.compare(path.size() - suffixLen, suffixLen, kSuffix) != 0)
            continue;
        std::string fixed = path.substr(0, path.size() - suffixLen) + "mesa_cache";
        mkdir(fixed.c_str(), 0777);
        setenv(env, fixed.c_str(), 1);
        __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
            "Vulkan driver: effective driver '%s' is not FristOneRR v3.7.0 (teste); "
            "%s switched %s -> %s so the fallback session does not write "
            "into the test driver's Mesa cache",
            effectiveName ? effectiveName : "?", env, path.c_str(), fixed.c_str());
    }
}

#ifdef RE2_ADRENOTOOLS
/* Pure ICD drivers (e.g. PanVK) export only vk_icd* symbols, not vkGetInstanceProcAddr.
 * The NDK vulkan.h does not declare the ICD negotiation entry points, so declare them here. */
typedef VkResult (*PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(uint32_t* pSupportedVersion);
typedef PFN_vkVoidFunction (*PFN_vk_icdGetInstanceProcAddr)(VkInstance instance, const char* pName);

static bool containsCI(const std::string& s, const char* needle) {
    std::string l, n;
    for (char c : s) l.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for (const char* p = needle; *p; ++p) n.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
    return l.find(n) != std::string::npos;
}

/* Minimal "key": "value" extraction from a tiny driver_info.json (no JSON parser needed). */
static bool jsonStringField(const std::string& json, const char* key, std::string* out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t k = json.find(pat);
    if (k == std::string::npos) return false;
    size_t colon = json.find(':', k + pat.size());
    if (colon == std::string::npos) return false;
    size_t q1 = json.find('"', colon);
    if (q1 == std::string::npos) return false;
    size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos) return false;
    *out = json.substr(q1 + 1, q2 - q1 - 1);
    return !out->empty();
}

static std::string readWholeFile(const std::string& path, size_t maxBytes = 65536) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return {};
    std::string data;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, fp)) > 0 && data.size() < maxBytes) {
        data.append(buf, n);
    }
    std::fclose(fp);
    return data;
}

/* Scan <driversDir> for installed custom drivers (one subdir per driver, driver_info.json
 * with "name" + "libraryName"). Prefers a PanVK/Panfrost/Mali-named driver, else the first. */
static bool findInstalledCustomDriver(const char* driversDir, std::string* outDir,
                                      std::string* outLib, std::string* outName) {
    if (!driversDir || !*driversDir) return false;
    DIR* d = opendir(driversDir);
    if (!d) return false;
    std::string firstDir, firstLib, firstName;
    bool haveFirst = false;
    struct dirent* de;
    while ((de = readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        std::string sub = std::string(driversDir) + "/" + de->d_name;
        struct stat st{};
        if (stat(sub.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        std::string info = readWholeFile(sub + "/driver_info.json");
        if (info.empty()) continue;
        std::string name, lib;
        if (!jsonStringField(info, "name", &name)) name = de->d_name;
        if (!jsonStringField(info, "libraryName", &lib)) continue;
        if (access((sub + "/" + lib).c_str(), R_OK) != 0) continue;
        if (!haveFirst) { firstDir = sub; firstLib = lib; firstName = name; haveFirst = true; }
        if (containsCI(name, "panvk") || containsCI(name, "panfrost") || containsCI(name, "mali")) {
            *outDir = sub; *outLib = lib; *outName = name;
            closedir(d);
            return true;
        }
    }
    closedir(d);
    if (haveFirst) { *outDir = firstDir; *outLib = firstLib; *outName = firstName; return true; }
    return false;
}

/* Adreno-named imported package (Turnip/Qualcomm/freedreno): must
 * never be handed to a non-Adreno GPU. */
static bool isAdrenoDriverName(const std::string& name, const std::string& lib) {
    std::string s = name + " " + lib;
    return containsCI(s, "turnip") || containsCI(s, "qualcomm")
        || containsCI(s, "adreno") || containsCI(s, "freedreno");
}

/* Mali-named imported package (PanVK/Panfrost/malisx2): must never
 * be handed to a non-Mali GPU (mirror of the Adreno gate). */
static bool isMaliDriverName(const std::string& name, const std::string& lib) {
    std::string s = name + " " + lib;
    return containsCI(s, "panvk") || containsCI(s, "panfrost")
        || containsCI(s, "malisx2") || containsCI(s, "mali");
}

static std::string alnumLower(const std::string& s) {
    std::string out;
    for (char c : s)
        if (std::isalnum(static_cast<unsigned char>(c)))
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

/* Import-only Qualcomm slot: find a user-imported package whose
 * driver_info.json (name/libraryName/sourceName) matches the slot
 * version with punctuation stripped ("8866" / "89117", so v886.6,
 * 886_6 and Qualcomm_886.6.zip all match). Nothing is bundled. */
static bool findImportedQualcommDriver(const char* driversDir, const char* needle,
                                       std::string* outDir, std::string* outLib,
                                       std::string* outName) {
    if (!driversDir || !*driversDir) return false;
    DIR* d = opendir(driversDir);
    if (!d) return false;
    struct dirent* de;
    while ((de = readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        std::string sub = std::string(driversDir) + "/" + de->d_name;
        struct stat st{};
        if (stat(sub.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        std::string info = readWholeFile(sub + "/driver_info.json");
        if (info.empty()) continue;
        if (alnumLower(info).find(needle) == std::string::npos) continue;
        std::string name, lib;
        if (!jsonStringField(info, "name", &name)) name = de->d_name;
        if (!jsonStringField(info, "libraryName", &lib)) continue;
        if (access((sub + "/" + lib).c_str(), R_OK) != 0) continue;
        *outDir = sub; *outLib = lib; *outName = name;
        closedir(d);
        return true;
    }
    closedir(d);
    return false;
}

/* Marker the launcher reads to warn the user that a custom driver failed to load.
 * Written on custom-driver failure, cleared at the start of every load attempt. */
static void clearDriverFailedMarker(const char* dir) {
    if (!dir || !*dir) return;
    std::string p = std::string(dir) + "/driver_failed.txt";
    std::remove(p.c_str());
}
static void noteCustomDriverFailure(const char* dir, const std::string& reason) {
    if (!dir || !*dir) return;
    std::string p = std::string(dir) + "/driver_failed.txt";
    FILE* f = std::fopen(p.c_str(), "w");
    if (f) { std::fputs(reason.c_str(), f); std::fclose(f); }
}

/* Preflight (2026-12-15, Mali fallback): besides enumerating an adapter, report the
 * device API version and whether VK_EXT_graphics_pipeline_library exists. DXVK 2.6.9
 * creates the logical device itself; if GPL is requested (dxvk.conf) on a driver
 * without the extension, device creation can fail/abort inside DXVK, outside our
 * control. The loader runs BEFORE dxvk.conf is written, so it can gate GPL off via
 * RE2_VK_NO_GPL and let DXVK fall back to regular pipeline compilation instead.
 * Missing extension is logged, never fatal here. */
/* DXVK 3.2.1 hard requirements (VP_DXVK_requirements.json
 * dxvk_common_required + ENABLE_EXT(...,true) in dxvk_device_info.cpp
 * of the pinned v3.2.1 tree): Vulkan 1.3 device + these extensions.
 * Checked at probe time so a driver that would fail DXVK device
 * creation is rejected BEFORE DXVK starts and the next candidate
 * (rc17) or DXVK 2.6.9 takes over instead of a dead boot. */
static const char* const kDxvk321RequiredExt[] = {
    "VK_KHR_load_store_op_none", "VK_KHR_maintenance5",
    "VK_KHR_maintenance6", "VK_EXT_depth_clip_enable",
    "VK_EXT_robustness2",
};
static bool probeVulkanDriverHasAdapter(void* gipaRaw, std::string* outName = nullptr,
                                        uint32_t* outApiVersion = nullptr,
                                        bool* outHasGpl = nullptr,
                                        bool* outDxvk321Ok = nullptr,
                                        std::string* out321Missing = nullptr) {
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipaRaw);
    if (!gipa) return false;
    auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!createInst) return false;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (createInst(&ici, nullptr, &inst) != VK_SUCCESS || !inst) return false;
    auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    uint32_t count = 0;
    bool ok = enumDevs && enumDevs(inst, &count, nullptr) == VK_SUCCESS && count > 0;
    if (ok && getProps) {
        VkPhysicalDevice dev = VK_NULL_HANDLE;
        uint32_t one = 1;
        if (enumDevs(inst, &one, &dev) == VK_SUCCESS && dev != VK_NULL_HANDLE) {
            VkPhysicalDeviceProperties props{};
            getProps(dev, &props);
            if (outName) *outName = props.deviceName;
            if (outApiVersion) *outApiVersion = props.apiVersion;
            if (outHasGpl || outDxvk321Ok) {
                if (outHasGpl) *outHasGpl = false;
                bool extPresent[sizeof(kDxvk321RequiredExt) / sizeof(kDxvk321RequiredExt[0])] = {};
                auto enumExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
                    gipa(inst, "vkEnumerateDeviceExtensionProperties"));
                uint32_t extCount = 0;
                if (enumExt && enumExt(dev, nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0) {
                    VkExtensionProperties* list = new VkExtensionProperties[extCount];
                    if (enumExt(dev, nullptr, &extCount, list) == VK_SUCCESS) {
                        for (uint32_t i = 0; i < extCount; ++i) {
                            if (outHasGpl && std::strcmp(list[i].extensionName,
                                            "VK_EXT_graphics_pipeline_library") == 0)
                                *outHasGpl = true;
                            for (size_t w = 0; w < sizeof(kDxvk321RequiredExt) / sizeof(kDxvk321RequiredExt[0]); ++w)
                                if (std::strcmp(list[i].extensionName, kDxvk321RequiredExt[w]) == 0)
                                    extPresent[w] = true;
                        }
                    }
                    delete[] list;
                }
                if (outDxvk321Ok) {
                    std::string missing;
                    if (props.apiVersion < VK_MAKE_API_VERSION(0, 1, 3, 0))
                        missing = "vulkan1.3";
                    for (size_t w = 0; w < sizeof(kDxvk321RequiredExt) / sizeof(kDxvk321RequiredExt[0]); ++w)
                        if (!extPresent[w]) {
                            missing += missing.empty() ? "" : ",";
                            missing += kDxvk321RequiredExt[w];
                        }
                    *outDxvk321Ok = missing.empty();
                    if (out321Missing) *out321Missing = missing;
                }
            }
        }
    }
    if (destroyInst) destroyInst(inst, nullptr);
    return ok;
}

static std::string readKgslModel() {
    FILE* fp = std::fopen("/sys/class/kgsl/kgsl-3d0/gpu_model", "r");
    if (!fp) return {};
    char buf[128]{};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) --n;
    return std::string(buf, n);
}

static std::string querySystemVulkanGpu(uint32_t* outVendorId, uint32_t* outApiVersion) {
    if (outVendorId) *outVendorId = 0;
    if (outApiVersion) *outApiVersion = 0;
    void* sysVk = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!sysVk) return {};
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(sysVk, "vkGetInstanceProcAddr"));
    std::string name;
    if (gipa) {
        auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        if (createInst) {
            VkApplicationInfo app{};
            app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
            app.apiVersion = VK_API_VERSION_1_1;
            VkInstanceCreateInfo ici{};
            ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
            ici.pApplicationInfo = &app;
            VkInstance inst = VK_NULL_HANDLE;
            if (createInst(&ici, nullptr, &inst) == VK_SUCCESS && inst) {
                auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
                auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
                auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
                uint32_t count = 1;
                VkPhysicalDevice dev = VK_NULL_HANDLE;
                if (enumDevs && getProps && enumDevs(inst, &count, &dev) == VK_SUCCESS && count > 0 && dev) {
                    VkPhysicalDeviceProperties props{};
                    getProps(dev, &props);
                    if (outVendorId) *outVendorId = props.vendorID;
                    if (outApiVersion) *outApiVersion = props.apiVersion;
                    name = props.deviceName;
                }
                if (destroyInst) destroyInst(inst, nullptr);
            }
        }
    }
    dlclose(sysVk);
    return name;
}

/* System-driver preflight (2026-12-15, Mali stock): every System return path used
 * to skip probing entirely, so DXVK met the stock Mali driver unannounced and any
 * failure happened inside DXVK's VkInstance/VkDevice creation (its source is not in
 * this repo -- third_party in CI -- so we cannot filter extensions/features there
 * without a blind prepare-script patch). What we control: enumerate device
 * extensions (vkEnumerateDeviceExtensionProperties) and features
 * (vkGetPhysicalDeviceFeatures2, Vulkan 1.1+ core) BEFORE DXVK starts, log exactly
 * what is missing, mark RE2_VK_SYSTEM=1 so android_main emits the System dxvk.conf
 * keys, and gate GPL off (RE2_VK_NO_GPL) when VK_EXT_graphics_pipeline_library is
 * absent. Missing optional items are logged, never fatal here; this does NOT prove
 * stock Mali will open the game. Kill-switch: RE2_VK_PREFLIGHT=0. */
static void probeSystemDriverPreflight() {
    /* Every caller is a terminal System path: the effective
     * driver is System, never the v3.7.0 test driver. */
    fixMesaCacheForEffectiveDriver("System Vulkan");
    setenv("RE2_VK_SYSTEM", "1", 1);
    const char* ks = std::getenv("RE2_VK_PREFLIGHT");
    if (ks && *ks && std::atoi(ks) == 0) return;
    void* sysVk = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!sysVk) {
        const char* dle = dlerror();
        __android_log_print(ANDROID_LOG_ERROR, "RE2Recomp",
            "System Vulkan preflight: dlopen(libvulkan.so) failed: %s", dle ? dle : "?");
        std::fprintf(stderr, "[vk-preflight] dlopen(libvulkan.so) failed: %s\n", dle ? dle : "?");
        std::fflush(stderr);
        return;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(sysVk, "vkGetInstanceProcAddr"));
    auto createInst = gipa ? reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance")) : nullptr;
    if (!createInst) { dlclose(sysVk); return; }
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    VkResult instRes = createInst(&ici, nullptr, &inst);
    if (instRes != VK_SUCCESS || !inst) {
        __android_log_print(ANDROID_LOG_ERROR, "RE2Recomp",
            "System Vulkan preflight: vkCreateInstance VkResult=%d", (int)instRes);
        std::fprintf(stderr, "[vk-preflight] vkCreateInstance VkResult=%d\n", (int)instRes);
        std::fflush(stderr);
        dlclose(sysVk);
        return;
    }
    auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    auto enumExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gipa(inst, "vkEnumerateDeviceExtensionProperties"));
    auto getFeat2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(inst, "vkGetPhysicalDeviceFeatures2"));
    auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    uint32_t count = 1;
    VkPhysicalDevice dev = VK_NULL_HANDLE;
    VkResult enumRes = (enumDevs && getProps) ? enumDevs(inst, &count, &dev) : VK_ERROR_INITIALIZATION_FAILED;
    if (enumRes != VK_SUCCESS || !dev) {
        __android_log_print(ANDROID_LOG_ERROR, "RE2Recomp",
            "System Vulkan preflight: vkEnumeratePhysicalDevices VkResult=%d count=%u",
            (int)enumRes, count);
        std::fprintf(stderr, "[vk-preflight] vkEnumeratePhysicalDevices VkResult=%d count=%u\n",
                     (int)enumRes, count);
        std::fflush(stderr);
    }
    if (enumRes == VK_SUCCESS && dev) {
        VkPhysicalDeviceProperties props{};
        getProps(dev, &props);
        { char vb[16]; std::snprintf(vb, sizeof vb, "0x%04x", props.vendorID);
          setenv("RE2_VK_VENDOR_ID", vb, 1); } /* android_main gates System+Mali (0x13B5) keys on this */
        static const char* kWatchExt[] = {
            "VK_EXT_graphics_pipeline_library", "VK_KHR_dynamic_rendering",
            "VK_KHR_synchronization2", "VK_KHR_timeline_semaphore",
            "VK_EXT_robustness2", "VK_KHR_fragment_shading_rate",
            "VK_EXT_swapchain_maintenance1", "VK_KHR_present_wait",
            /* DXVK 3.2.1 required set (indices 8..11 + robustness2
             * at 4): feeds RE2_VK_DXVK321_OK below. */
            "VK_KHR_load_store_op_none", "VK_KHR_maintenance5",
            "VK_KHR_maintenance6", "VK_EXT_depth_clip_enable",
        };
        bool present[sizeof(kWatchExt) / sizeof(kWatchExt[0])] = {};
        uint32_t extCount = 0;
        if (enumExt && enumExt(dev, nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0) {
            VkExtensionProperties* list = new VkExtensionProperties[extCount];
            if (enumExt(dev, nullptr, &extCount, list) == VK_SUCCESS) {
                for (uint32_t i = 0; i < extCount; ++i)
                    for (size_t w = 0; w < sizeof(kWatchExt) / sizeof(kWatchExt[0]); ++w)
                        if (std::strcmp(list[i].extensionName, kWatchExt[w]) == 0) present[w] = true;
            }
            delete[] list;
        }
        std::string missing;
        for (size_t w = 0; w < sizeof(kWatchExt) / sizeof(kWatchExt[0]); ++w)
            if (!present[w]) { missing += missing.empty() ? "" : ","; missing += kWatchExt[w]; }
        if (!present[0]) setenv("RE2_VK_NO_GPL", "1", 1);
        /* DXVK 3.2.1 device-creation requirements on the System
         * driver: android_main falls back to DXVK 2.6.9 when this
         * is 0 and 3.2.1 was requested. */
        {
            bool ok321 = props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)
                && present[4] && present[8] && present[9] && present[10] && present[11];
            setenv("RE2_VK_DXVK321_OK", ok321 ? "1" : "0", 1);
            setenv("RE2_VK_EFFECTIVE_NAME", "System Vulkan", 1);
        }
        /* Features2 chain only for core versions the device actually reports. */
        std::string missingFeat;
        if (getFeat2) {
            VkPhysicalDeviceVulkan11Features f11{};
            f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
            VkPhysicalDeviceVulkan12Features f12{};
            f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            VkPhysicalDeviceVulkan13Features f13{};
            f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            VkPhysicalDeviceFeatures2 feat{};
            feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            void** tail = &feat.pNext;
            if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) { *tail = &f11; tail = &f11.pNext; }
            if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) { *tail = &f12; tail = &f12.pNext; }
            if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) { *tail = &f13; tail = &f13.pNext; }
            getFeat2(dev, &feat);
            auto note = [&missingFeat](const char* n, VkBool32 v) {
                if (!v) { missingFeat += missingFeat.empty() ? "" : ","; missingFeat += n; }
            };
            if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
                note("multiview", f11.multiview);
                note("storageBuffer16BitAccess", f11.storageBuffer16BitAccess);
            }
            if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
                note("bufferDeviceAddress", f12.bufferDeviceAddress);
                note("descriptorIndexing", f12.descriptorIndexing);
                note("timelineSemaphore", f12.timelineSemaphore);
                note("shaderFloat16", f12.shaderFloat16);
                note("storageBuffer8BitAccess", f12.storageBuffer8BitAccess);
                note("hostQueryReset", f12.hostQueryReset);
            }
            if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) {
                note("dynamicRendering", f13.dynamicRendering);
                note("synchronization2", f13.synchronization2);
            }
        }
        __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
            "System Vulkan preflight: '%s' api=%u.%u exts=%u missing_ext=[%s] missing_feat=[%s]%s",
            props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
            VK_API_VERSION_MINOR(props.apiVersion), extCount,
            missing.empty() ? "none" : missing.c_str(),
            missingFeat.empty() ? "none" : missingFeat.c_str(),
            present[0] ? "" : " GPL gated off via RE2_VK_NO_GPL");
        std::fprintf(stderr,
            "[vk-preflight] System Vulkan preflight: '%s' api=%u.%u exts=%u missing_ext=[%s] missing_feat=[%s]%s\n",
            props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
            VK_API_VERSION_MINOR(props.apiVersion), extCount,
            missing.empty() ? "none" : missing.c_str(),
            missingFeat.empty() ? "none" : missingFeat.c_str(),
            present[0] ? "" : " GPL gated off via RE2_VK_NO_GPL");
        std::fflush(stderr);
    }
    if (destroyInst) destroyInst(inst, nullptr);
    dlclose(sysVk);
}

static bool isTurnipAutoGpu(const std::string& raw, uint32_t vendorId, uint32_t sysApiVersion) {
    /* Legacy Auto-Turnip v26 rule, unchanged (classification in
     * vk_gpu_classify.h, host-tested): Adreno 6xx always; Adreno 7xx
     * shipping legacy Vulkan < 1.3 (e.g. Samsung Tab S8 / S22 Adreno
     * 730 on Qualcomm 512.615.98 Vulkan 1.1.128) suffers severe RE
     * Engine post-process corruption on stock driver, bundled Mesa
     * Turnip provides Vulkan 1.4+ and clean rendering. Adreno 7xx
     * >= 1.3 stays on System Vulkan; Adreno 8xx takes the Gen8 V39
     * chain (isAdreno8xxGpu below), never System-first. */
    return re2vk::isLegacyTurnipAutoGpu(raw, vendorId,
        sysApiVersion > 0 && sysApiVersion < VK_MAKE_API_VERSION(0, 1, 3, 0));
}

static bool isAdreno8xxGpu(const std::string& raw, uint32_t vendorId) {
    return re2vk::isAdreno8xx(raw, vendorId);
}
#endif

extern "C" void re2LoadCustomVulkanDriver(const char* tempDir) {
#ifdef RE2_ADRENOTOOLS
    clearDriverFailedMarker(tempDir);
    const char* turboEnv = std::getenv("RE2_ADRENO_TURBO");
    if (turboEnv && std::atoi(turboEnv) != 0) {
        adrenotools_set_turbo(true);
        __android_log_print(ANDROID_LOG_INFO, "RE2Recomp", "Adreno turbo clocks enabled (adrenotools_set_turbo)");
    }
    uint32_t vendorId = 0, sysApiVersion = 0;
    std::string detectedGpu = readKgslModel();
    std::string vkGpu = querySystemVulkanGpu(&vendorId, &sysApiVersion);
    if (detectedGpu.empty()) detectedGpu = vkGpu;
    if (!detectedGpu.empty()) std::snprintf(g_vk_gpu, sizeof(g_vk_gpu), "%s", detectedGpu.c_str());

    Dl_info dli{};
    if (!dladdr(reinterpret_cast<const void*>(&re2LoadCustomVulkanDriver), &dli) || !dli.dli_fname) return;
    std::string hooks(dli.dli_fname);
    auto slash = hooks.rfind('/');
    if (slash == std::string::npos) return;
    hooks.resize(slash + 1);

    /* Candidate chain (6.0.4): try in order, fall through on
     * load/probe failure -- or, when DXVK 3.2.1 is requested, on
     * missing 3.2.1 requirements while another candidate remains.
     * kind: 0 = custom/imported, 1 = bundled primary (FristOneRR),
     * 2 = bundled fallback (faux123 rc17), 3 = bundled Turnip,
     * 4 = bundled explicit Mali option (JimVulkan r11 / malisx2). */
    struct Cand { std::string dir, lib, name; int kind; };
    std::vector<Cand> cands;
    auto pushCand = [&cands](const std::string& dir, const std::string& lib,
                             const std::string& name, int kind) {
        if (dir.empty() || lib.empty()) return;
        std::string path = dir + (dir.back() == '/' ? "" : "/") + lib;
        if (access(path.c_str(), R_OK) != 0) return;
        for (const auto& c : cands) {
            std::string cp = c.dir + (c.dir.back() == '/' ? "" : "/") + c.lib;
            if (cp == path) return; /* dedup: same file offered twice */
        }
        cands.push_back({dir, lib, name, kind});
    };
    auto envCand = [&pushCand](const char* dEnv, const char* lEnv,
                               const char* nEnv, const char* defName, int kind) {
        const char* d = std::getenv(dEnv);
        const char* l = std::getenv(lEnv);
        const char* n = std::getenv(nEnv);
        if (d && *d && l && *l)
            pushCand(d, l, (n && *n) ? n : defName, kind);
    };

    /* Bundled Turnip Gen8 chain, shared by explicit turnipgen8 and
     * by Auto on Adreno 8xx (same candidates, same order, no second
     * copy to drift): Gen8 V39 > v27 R3 > v26 R8, then System when
     * the caller finds cands still empty. */
    auto pushTurnipGen8Chain = [&]() {
        if (access((hooks + "libvulkan_turnip_gen8.so").c_str(), R_OK) != 0)
            __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                "Vulkan driver: bundled Turnip Gen8 V39 missing from APK; falling back to bundled Turnip v27.0.0-R3");
        pushCand(hooks, "libvulkan_turnip_gen8.so",
                 "Turnip Gen8 V39 (bundled, Mesa v27-R2, Adreno 8xx)", 3);
        pushCand(hooks, "libvulkan_turnip27.so",
                 "Turnip v27.0.0-R3 (bundled fallback)", 3);
        pushCand(hooks, "libvulkan_turnip.so",
                 "Turnip v26.0.0 R8 Gmem (bundled fallback)", 3);
    };

    const char* extDir = std::getenv("RE2_VK_DRIVER_DIR");
    const char* extLib = std::getenv("RE2_VK_DRIVER_LIB");
    const char* extName = std::getenv("RE2_VK_DRIVER_NAME");
    bool isCustom = (extDir && *extDir && extLib && *extLib);
    bool maliAutoPick = false;

    /* Adreno gate (1.0.13): Adreno selections only activate on a
     * Qualcomm GPU (vendor 0x5143). On a positively non-Adreno GPU
     * (vendor known and not Qualcomm, e.g. Mali 0x13B5) the
     * selection is never loaded and falls back, logged, to Auto
     * (Mali chain FristOneRR > rc17 > System) -- no crash, and the
     * Mali default is untouched. Unknown vendor (detection failed)
     * keeps the previous try-and-probe behaviour. */
    std::string modeStr = "auto";
    {
        const char* m = std::getenv("RE2_VK_DRIVER");
        if (m && *m) modeStr = m;
    }
    const bool nonAdrenoGpu = vendorId != 0 && vendorId != 0x5143;
    if (isCustom && nonAdrenoGpu
            && isAdrenoDriverName(extName ? extName : "", extLib)) {
        __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
            "Vulkan driver: Adreno driver '%s' selected on non-Adreno GPU '%s' (vendor 0x%04x); falling back to Auto",
            extName && *extName ? extName : extLib, detectedGpu.c_str(), vendorId);
        std::fprintf(stderr,
            "[vk-driver] Adreno driver '%s' on non-Adreno GPU '%s' (vendor 0x%04x); fallback to Auto\n",
            extName && *extName ? extName : extLib, detectedGpu.c_str(), vendorId);
        std::fflush(stderr);
        isCustom = false;
        modeStr = "auto";
    }
    if (!isCustom && nonAdrenoGpu
            && (modeStr == "turnipgen8" || modeStr == "turnip27"
                || modeStr == "turnip"
                || modeStr == "qualcomm886" || modeStr == "qualcomm891")) {
        __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
            "Vulkan driver: Adreno selection '%s' on non-Adreno GPU '%s' (vendor 0x%04x); falling back to Auto",
            modeStr.c_str(), detectedGpu.c_str(), vendorId);
        std::fprintf(stderr,
            "[vk-driver] Adreno selection '%s' on non-Adreno GPU '%s' (vendor 0x%04x); fallback to Auto\n",
            modeStr.c_str(), detectedGpu.c_str(), vendorId);
        std::fflush(stderr);
        modeStr = "auto";
    }

    /* Mali gate (1.0.15, mirror of the Adreno gate above): Mali
     * selections only activate on an ARM GPU (vendor 0x13B5). On a
     * positively non-Mali GPU they are never loaded and fall back,
     * logged, to Auto (Adreno: Turnip/System; the Mali Auto default
     * FristOneRR > rc17 is untouched). Unknown vendor keeps the
     * previous try-and-probe behaviour. */
    const bool nonMaliGpu = vendorId != 0 && vendorId != 0x13B5;
    if (isCustom && nonMaliGpu
            && isMaliDriverName(extName ? extName : "", extLib)) {
        __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
            "Vulkan driver: Mali driver '%s' selected on non-Mali GPU '%s' (vendor 0x%04x); falling back to Auto",
            extName && *extName ? extName : extLib, detectedGpu.c_str(), vendorId);
        std::fprintf(stderr,
            "[vk-driver] Mali driver '%s' on non-Mali GPU '%s' (vendor 0x%04x); fallback to Auto\n",
            extName && *extName ? extName : extLib, detectedGpu.c_str(), vendorId);
        std::fflush(stderr);
        isCustom = false;
        modeStr = "auto";
    }
    if (!isCustom && nonMaliGpu
            && (modeStr == "panvk-jim-r11" || modeStr == "malisx2-valkyrie")) {
        __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
            "Vulkan driver: Mali selection '%s' on non-Mali GPU '%s' (vendor 0x%04x); falling back to Auto",
            modeStr.c_str(), detectedGpu.c_str(), vendorId);
        std::fprintf(stderr,
            "[vk-driver] Mali selection '%s' on non-Mali GPU '%s' (vendor 0x%04x); fallback to Auto\n",
            modeStr.c_str(), detectedGpu.c_str(), vendorId);
        std::fflush(stderr);
        modeStr = "auto";
    }

    if (isCustom) {
        /* Explicit custom (imported selection, or explicit bundled
         * FristOneRR/rc17 resolved by the launcher). The launcher
         * offers the rc17 fallback env for explicit FristOneRR and
         * for Adreno selections (Mali fallback); native only adds
         * it on Mali (vendor 0x13B5), so an Adreno phone never
         * tries a PanVK candidate after a Qualcomm/Turnip import. */
        pushCand(extDir, extLib, (extName && *extName) ? extName : extLib, 0);
        if (vendorId == 0x13B5)
            envCand("RE2_VK_FALLBACK_PANVK_DIR", "RE2_VK_FALLBACK_PANVK_LIB",
                    "RE2_VK_FALLBACK_PANVK_NAME", "PanVK faux123 rc17 (bundled fallback)", 2);
    } else {
        const char* mode = modeStr.c_str();
        if (std::strcmp(mode, "system") == 0) {
            probeSystemDriverPreflight();
            setSummary("Vulkan driver: System (manual, gpu='%s')", detectedGpu.c_str());
            return;
        }
        /* Mali auto chain (ARM vendor 0x13B5; stock driver does not
         * run the game): imported > bundled FristOneRR v4.0.1
         * (6.0.4 definitive default) > bundled faux123 rc17 >
         * System. Explicit "system" never reaches it; Adreno
         * selections reach it only as the logged non-Adreno fallback. */
        if (std::strcmp(mode, "auto") == 0 && vendorId == 0x13B5) {
            maliAutoPick = true;
            std::string fDir, fLib, fName;
            const char* drvRoot = std::getenv("RE2_VK_DRIVERS_DIR");
            if (findInstalledCustomDriver(drvRoot, &fDir, &fLib, &fName)) {
                if (isAdrenoDriverName(fName, fLib)) {
                    /* An Adreno-only import (Turnip/Qualcomm) must
                     * never be auto-picked on Mali; the bundled
                     * FristOneRR chain below takes over. */
                    __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                        "Mali auto-pick: skipping Adreno driver '%s' (%s) on Mali GPU; using bundled PanVK chain",
                        fName.c_str(), fLib.c_str());
                } else {
                    pushCand(fDir, fLib, fName, 0);
                    __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
                        "Mali auto-pick: imported driver '%s' first (%s)", fName.c_str(), fLib.c_str());
                }
            }
            envCand("RE2_VK_BUNDLED_PANVK_DIR", "RE2_VK_BUNDLED_PANVK_LIB",
                    "RE2_VK_BUNDLED_PANVK_NAME", "PanVK FristOneRR v4.0.1 (bundled)", 1);
            envCand("RE2_VK_FALLBACK_PANVK_DIR", "RE2_VK_FALLBACK_PANVK_LIB",
                    "RE2_VK_FALLBACK_PANVK_NAME", "PanVK faux123 rc17 (bundled fallback)", 2);
        }
        if (cands.empty() && std::strcmp(mode, "turnipgen8") == 0) {
            /* Bundled Turnip Gen8 V39 (Adreno 8xx/Gen8), explicit
             * selection; Auto on Adreno 8xx pushes the same chain
             * below. Load/probe fallback v27 > v26, then System. */
            pushTurnipGen8Chain();
            if (cands.empty()) {
                probeSystemDriverPreflight();
                setSummary("Vulkan driver: System (no bundled Turnip Gen8/v27/v26, gpu='%s')", detectedGpu.c_str());
                return;
            }
        }
        if (cands.empty() && (std::strcmp(mode, "panvk-jim-r11") == 0
                || std::strcmp(mode, "malisx2-valkyrie") == 0)) {
            /* Bundled explicit Mali options (1.0.15), never the Auto
             * default: JimVulkan PanVK r11 and experimental
             * ValkyrieVK malisx2. Load/probe failure (or missing
             * DXVK 3.2.1 requirements while a fallback remains)
             * falls through, logged, to the definitive chain
             * FristOneRR > rc17 > System offered by the launcher. */
            const bool isJim = std::strcmp(mode, "panvk-jim-r11") == 0;
            const char* lib = isJim ? "libvulkan_panvk_jim.so"
                                    : "libvulkan_malisx2_valkyrie.so";
            const char* name = isJim
                ? "PanVK JimVulkan mali-panvk r11 (bundled, Mesa 27.0.0-devel)"
                : "ValkyrieVK 0.2.0 malisx2 0.7.1+Valhall (bundled, experimental)";
            if (access((hooks + lib).c_str(), R_OK) != 0)
                __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                    "Vulkan driver: bundled %s missing from APK; falling back to FristOneRR chain",
                    name);
            if (!isJim)
                __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                    "Vulkan driver: malisx2 is experimental and has no VK_EXT_map_memory_placed; it may draw nothing in apps without guest-address memory (fallback stays FristOneRR > rc17)");
            pushCand(hooks, lib, name, 4);
            envCand("RE2_VK_BUNDLED_PANVK_DIR", "RE2_VK_BUNDLED_PANVK_LIB",
                    "RE2_VK_BUNDLED_PANVK_NAME", "PanVK FristOneRR v4.0.1 (bundled)", 1);
            envCand("RE2_VK_FALLBACK_PANVK_DIR", "RE2_VK_FALLBACK_PANVK_LIB",
                    "RE2_VK_FALLBACK_PANVK_NAME", "PanVK faux123 rc17 (bundled fallback)", 2);
            if (cands.empty()) {
                probeSystemDriverPreflight();
                setSummary("Vulkan driver: System (no bundled %s/FristOneRR/rc17, gpu='%s')",
                           name, detectedGpu.c_str());
                return;
            }
        }
        if (cands.empty() && std::strcmp(mode, "turnip27") == 0) {
            /* Bundled Turnip v27.0.0-R3, with bundled v26.0.0 R8 as
             * the load/probe fallback, then System. Explicit only:
             * Auto never picks v27 first -- Adreno 8xx takes the
             * Gen8 V39 chain below (v27 only as its fallback),
             * 6xx/legacy 7xx stay on v26, 7xx with Vulkan >= 1.3
             * stays on System. */
            if (access((hooks + "libvulkan_turnip27.so").c_str(), R_OK) != 0)
                __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                    "Vulkan driver: bundled Turnip v27.0.0-R3 missing from APK; falling back to bundled Turnip v26.0.0 R8");
            pushCand(hooks, "libvulkan_turnip27.so",
                     "Turnip v27.0.0-R3 (bundled, Mesa 27.0.0)", 3);
            pushCand(hooks, "libvulkan_turnip.so",
                     "Turnip v26.0.0 R8 Gmem (bundled fallback)", 3);
            if (cands.empty()) {
                probeSystemDriverPreflight();
                setSummary("Vulkan driver: System (no bundled Turnip v27/v26, gpu='%s')", detectedGpu.c_str());
                return;
            }
        }
        if (cands.empty() && (std::strcmp(mode, "qualcomm886") == 0
                || std::strcmp(mode, "qualcomm891") == 0)) {
            /* Import-only Qualcomm slot: proprietary binary, never
             * bundled. Activate the matching user import; without
             * one, fall back, logged, to the Adreno Auto choice
             * (Gen8 chain on 8xx, bundled Turnip v26 on 6xx/legacy
             * 7xx, else System). */
            const bool is886 = std::strcmp(mode, "qualcomm886") == 0;
            std::string qDir, qLib, qName;
            const char* drvRoot = std::getenv("RE2_VK_DRIVERS_DIR");
            if (findImportedQualcommDriver(drvRoot, is886 ? "8866" : "89117",
                                           &qDir, &qLib, &qName)) {
                pushCand(qDir, qLib, qName, 0);
                __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
                    "Vulkan driver: Qualcomm %s slot using imported '%s' (%s)",
                    is886 ? "v886.6" : "v891.17", qName.c_str(), qLib.c_str());
            } else {
                __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                    "Vulkan driver: Qualcomm %s selected but no matching driver imported (import-only, not bundled); falling back to Auto",
                    is886 ? "v886.6" : "v891.17");
                std::fprintf(stderr,
                    "[vk-driver] Qualcomm %s not imported (import-only); fallback to Auto\n",
                    is886 ? "v886.6" : "v891.17");
                std::fflush(stderr);
                if (isAdreno8xxGpu(detectedGpu, vendorId))
                    pushTurnipGen8Chain();
                else if (isTurnipAutoGpu(detectedGpu, vendorId, sysApiVersion))
                    pushCand(hooks, "libvulkan_turnip.so",
                             "Turnip v26.0.0 R8 Gmem (bundled, Auto fallback)", 3);
                if (cands.empty()) {
                    probeSystemDriverPreflight();
                    setSummary("Vulkan driver: System (Qualcomm %s not imported, gpu='%s')",
                               is886 ? "v886.6" : "v891.17", detectedGpu.c_str());
                    return;
                }
            }
        }
        if (cands.empty()) {
            if (std::strcmp(mode, "turnip") == 0) {
                pushCand(hooks, "libvulkan_turnip.so",
                         "Turnip v26.0.0 R8 Gmem (bundled, Mesa 26.0.0)", 3);
                if (cands.empty()) {
                    probeSystemDriverPreflight();
                    setSummary("Vulkan driver: System (no bundled Turnip, gpu='%s')", detectedGpu.c_str());
                    return;
                }
            } else if (std::strcmp(mode, "auto") == 0
                    && isAdreno8xxGpu(detectedGpu, vendorId)) {
                /* Auto on Adreno 8xx/Gen8: the proven combination is
                 * Turnip Gen8 V39 + DXVK 3.2.1 (SM-S936B/Adreno830v2,
                 * 84.7 min imported); stock System Vulkan in Auto
                 * gave black screen + FPS counter there, so Auto
                 * tries Gen8 V39 > v27 > v26 first and only reaches
                 * System when no bundled Turnip loads/probes. */
                __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
                    "Vulkan driver: Auto on Adreno 8xx gpu='%s'; trying bundled Turnip Gen8 V39 chain",
                    detectedGpu.c_str());
                pushTurnipGen8Chain();
                if (cands.empty()) {
                    probeSystemDriverPreflight();
                    setSummary("Vulkan driver: System (auto, Adreno 8xx gpu='%s', no bundled Turnip Gen8/v27/v26)", detectedGpu.c_str());
                    return;
                }
            } else {
                if (!isTurnipAutoGpu(detectedGpu, vendorId, sysApiVersion)) {
                    probeSystemDriverPreflight();
                    if (vendorId == 0x13B5)
                        setSummary("Vulkan driver: System (auto, Mali gpu='%s', no custom/bundled driver available)", detectedGpu.c_str());
                    else
                        setSummary("Vulkan driver: System (auto, gpu='%s')", detectedGpu.c_str());
                    return;
                }
                pushCand(hooks, "libvulkan_turnip.so",
                         "Turnip v26.0.0 R8 Gmem (bundled, Mesa 26.0.0)", 3);
                if (cands.empty()) {
                    probeSystemDriverPreflight();
                    setSummary("Vulkan driver: System (no bundled Turnip, gpu='%s')", detectedGpu.c_str());
                    return;
                }
            }
        }
    }
    if (cands.empty()) {
        probeSystemDriverPreflight();
        setSummary("Vulkan driver: System (no usable driver candidate, gpu='%s')", detectedGpu.c_str());
        return;
    }

    auto resolveGipa = [](void* handle) -> void* {
        void* fn = dlsym(handle, "vkGetInstanceProcAddr");
        if (fn) return fn;
        /* Pure ICD drivers (PanVK) export only vk_icd* symbols. Negotiate the ICD
         * loader interface and use vk_icdGetInstanceProcAddr as the entry point. */
        auto negotiate = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(
            dlsym(handle, "vk_icdNegotiateLoaderICDInterfaceVersion"));
        auto icdGipa = reinterpret_cast<PFN_vk_icdGetInstanceProcAddr>(
            dlsym(handle, "vk_icdGetInstanceProcAddr"));
        if (negotiate && icdGipa) {
            uint32_t icdVer = 5;
            if (negotiate(&icdVer) == VK_SUCCESS && icdVer >= 2) {
                __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
                    "Vulkan driver: loaded via ICD interface (version %u)", icdVer);
                return reinterpret_cast<void*>(icdGipa);
            }
        }
        return nullptr;
    };

    const char* dxvkBackendEnv = std::getenv("RE2_DXVK_BACKEND");
    /* Mirror hp_dxvk_load_backend's parse: unset/empty/unknown
     * requests load the 6.0.4 default 3.2.1, so they must also
     * get the 3.2.1-requirements probe/fallback here. Explicit
     * 3.2.0 (exact "3.2.0"/"320"; "3.2.0" contains "3.2" so it
     * already lands in the want set below, and bare "320" matches
     * no opt-out), 3.1.0 (exact "3.1.0"/"310"; "3.1.0" contains
     * "3.1", bare "310" matches no opt-out) and 3.1.1 need the
     * SAME required set (verified in v3.2, v3.1 and v3.1.1
     * dxvk_device_info.cpp: Vulkan 1.3, maintenance5/6,
     * load_store_op_none, depth_clip_enable, robustness2), so it
     * gets the same probe/driver-fallback treatment -- a driver
     * that cannot create a 3.1.1 device is rejected while a
     * fallback candidate remains, and android_main downgrades
     * with a log line naming 3.1.1 instead of letting device
     * creation fail inside the game. Only an explicit known
     * other backend (2.7.0/2.7.1/2.6.9/1.10.3/1.10 Mali/1.9.2/1.7.3/1.7.2/1.5.5)
     * opts out; exact "2.7.0" already opts out via "2.7" below,
     * bare "270" needs its own opt-out or it would get the 3.x
     * probe. 1.7.3/1.7.2/1.5.5 are Vulkan 1.1 backends (full
     * "1.7.3"/"173", "1.7.2"/"172" and "1.5.5"/"155" matches
     * only, never "1.7"/"1.5", so none of them can collide).
     * wantDxvk321 therefore means "3.x requirements set needed". */
    bool wantDxvk321 = !(dxvkBackendEnv && *dxvkBackendEnv
        && !std::strstr(dxvkBackendEnv, "3.2") && !std::strstr(dxvkBackendEnv, "321")
        && !std::strstr(dxvkBackendEnv, "3.1") && !std::strstr(dxvkBackendEnv, "311")
        && (std::strstr(dxvkBackendEnv, "pan") || std::strstr(dxvkBackendEnv, "Pan")
            || std::strstr(dxvkBackendEnv, "Mali")
            || std::strstr(dxvkBackendEnv, "1.10") || std::strstr(dxvkBackendEnv, "1103")
            || std::strstr(dxvkBackendEnv, "async1103")
            || std::strstr(dxvkBackendEnv, "2.7") || std::strstr(dxvkBackendEnv, "271")
            || std::strstr(dxvkBackendEnv, "270")
            || std::strstr(dxvkBackendEnv, "2.6.2") || std::strstr(dxvkBackendEnv, "262")
            || dxvkBackendEnv[0] == '2' || std::strstr(dxvkBackendEnv, "gpl")
            || std::strstr(dxvkBackendEnv, "269")
            || std::strstr(dxvkBackendEnv, "1.7.3") || std::strstr(dxvkBackendEnv, "173")
            || std::strstr(dxvkBackendEnv, "1.7.2") || std::strstr(dxvkBackendEnv, "172")
            || std::strstr(dxvkBackendEnv, "1.5.5") || std::strstr(dxvkBackendEnv, "155")
            || std::strstr(dxvkBackendEnv, "1.9") || std::strstr(dxvkBackendEnv, "192")));

    void* h = nullptr;
    void* fn = nullptr;
    std::string devName, dev321Missing, failureReason;
    uint32_t devApiVersion = 0;
    bool devHasGpl = false, dev321Ok = false, probed = false;
    size_t chosen = 0;
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        const Cand& cand = cands[ci];
        std::string drvDir = cand.dir;
        if (!drvDir.empty() && drvDir.back() != '/') drvDir += '/';
        const std::string& drvLib = cand.lib;
        bool candProbed = false;
        std::string candFailure; /* specific reason, if any */
        /* Load+probe: adrenotools first, then (non-Turnip) a direct
         * dlopen ICD fallback. */
        const int attempts = cand.kind == 3 ? 1 : 2;
        for (int attempt = 0; attempt < attempts && !candProbed; ++attempt) {
            if (attempt == 0) {
                h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM,
                    tempDir && *tempDir ? tempDir : nullptr, hooks.c_str(), drvDir.c_str(), drvLib.c_str(), nullptr, nullptr);
            } else {
                std::string fullPath = drvDir + drvLib;
                h = dlopen(fullPath.c_str(), RTLD_NOW | RTLD_LOCAL);
                if (!h) {
                    const char* err = dlerror();
                    __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                        "Vulkan driver: direct dlopen fallback failed for %s: %s",
                        fullPath.c_str(), err ? err : "unknown error");
                }
            }
            if (!h) continue;
            fn = resolveGipa(h);
            devName.clear();
            dev321Missing.clear();
            devApiVersion = 0;
            devHasGpl = false;
            dev321Ok = false;
            if (fn && probeVulkanDriverHasAdapter(fn, &devName, &devApiVersion,
                                                  &devHasGpl, &dev321Ok, &dev321Missing)) {
                candProbed = true;
                break;
            }
            __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                "Vulkan driver: attempt %d for '%s' (%s) did not resolve/probe an adapter",
                attempt, cand.name.c_str(), drvLib.c_str());
            dlclose(h);
            h = nullptr;
            fn = nullptr;
        }
        if (candProbed && cand.kind == 3) {
            std::string devLower;
            for (char ch : devName) devLower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            if (devLower.find("turnip") == std::string::npos) {
                candFailure = "Turnip hook fell back to '" + devName + "'";
                __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                    "Vulkan driver: %s; trying next candidate", candFailure.c_str());
                dlclose(h);
                h = nullptr;
                fn = nullptr;
                candProbed = false;
            }
        }
        if (candProbed && wantDxvk321 && !dev321Ok && ci + 1 < cands.size()) {
            /* This driver would fail DXVK 3.2.1 device creation;
             * reject it while a fallback candidate remains. The
             * LAST candidate is accepted instead and android_main
             * downgrades DXVK to 2.6.9 (RE2_VK_DXVK321_OK=0). */
            candFailure = "driver '" + cand.name
                + "' lacks DXVK 3.2.1 requirements [" + dev321Missing + "]";
            __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                "Vulkan driver: %s; falling back to next candidate '%s'",
                candFailure.c_str(), cands[ci + 1].name.c_str());
            dlclose(h);
            h = nullptr;
            fn = nullptr;
            candProbed = false;
        }
        if (candProbed) {
            probed = true;
            chosen = ci;
            break;
        }
        /* Keep every candidate's specific reason (321-requirements
         * / Turnip) instead of overwriting it with the generic
         * load/probe text: the failure marker must name the real
         * cause for the launcher warning. */
        if (candFailure.empty())
            candFailure = "driver '" + cand.name
                + "' failed to load/probe via adrenotools and direct ICD fallback";
        if (!failureReason.empty()) failureReason += "; ";
        failureReason += candFailure;
        if (ci + 1 < cands.size())
            __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                "Vulkan driver: candidate '%s' failed; falling back to '%s'",
                cand.name.c_str(), cands[ci + 1].name.c_str());
    }

    if (probed) {
        const Cand& cand = cands[chosen];
        g_vk_gipa = fn;
        setenv("RE2_VK_DXVK321_OK", dev321Ok ? "1" : "0", 1);
        /* Candidate name carries the exact Turnip version (the
         * driver-reported deviceName does not distinguish v27 R3
         * from v26 R8); android_main only substring-matches it. */
        setenv("RE2_VK_EFFECTIVE_NAME", cand.name.c_str(), 1);
        fixMesaCacheForEffectiveDriver(cand.name.c_str());
        if (wantDxvk321 && !dev321Ok)
            __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                "Vulkan driver: '%s' lacks DXVK 3.2.1 requirements [%s] and no fallback candidate remains; android_main will fall back to DXVK 2.6.9",
                cand.name.c_str(), dev321Missing.c_str());
        /* Graceful degradation, never abort: no GPL extension -> tell android_main
         * (which writes dxvk.conf after this) to emit enableGraphicsPipelineLibrary
         * = False. Async stays on. */
        if (!devHasGpl) {
            setenv("RE2_VK_NO_GPL", "1", 1);
            __android_log_print(ANDROID_LOG_WARN, "RE2Recomp",
                "Vulkan preflight: '%s' api=%u.%u has no VK_EXT_graphics_pipeline_library; "
                "GPL disabled via RE2_VK_NO_GPL (regular pipeline compile fallback)",
                devName.c_str(), VK_API_VERSION_MAJOR(devApiVersion),
                VK_API_VERSION_MINOR(devApiVersion));
        } else {
            __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
                "Vulkan preflight: '%s' api=%u.%u GPL extension present",
                devName.c_str(), VK_API_VERSION_MAJOR(devApiVersion),
                VK_API_VERSION_MINOR(devApiVersion));
        }
        std::string full = cand.dir + (cand.dir.back() == '/' ? "" : "/") + cand.lib;
        bool fallbackUsed = chosen > 0;
        if (fallbackUsed)
            noteCustomDriverFailure(tempDir, failureReason
                + "; using fallback '" + cand.name + "'");
        if (cand.kind == 3) {
            setSummary("Vulkan driver: '%s' ('%s', gpu='%s', fallback=%s)",
                cand.name.c_str(),
                devName.empty() ? cand.lib.c_str() : devName.c_str(),
                detectedGpu.c_str(), fallbackUsed ? "yes" : "no");
        } else if (cand.kind == 4) {
            setSummary("Vulkan driver: Bundled '%s' (explicit Mali option, %s, gpu='%s', fallback=%s)",
                cand.name.c_str(), full.c_str(), detectedGpu.c_str(),
                fallbackUsed ? "yes" : "no");
        } else if (cand.kind == 1) {
            setSummary("Vulkan driver: Bundled '%s' (Mali auto default, %s, gpu='%s', fallback=%s)",
                cand.name.c_str(), full.c_str(), detectedGpu.c_str(),
                fallbackUsed ? "yes" : "no");
        } else if (cand.kind == 2) {
            setSummary("Vulkan driver: Bundled '%s' (fallback, %s, gpu='%s', fallback=yes)",
                cand.name.c_str(), full.c_str(), detectedGpu.c_str());
        } else if (maliAutoPick) {
            setSummary("Vulkan driver: Custom '%s' (Mali auto-pick imported, %s, gpu='%s', fallback=%s)",
                cand.name.c_str(), full.c_str(), detectedGpu.c_str(),
                fallbackUsed ? "yes" : "no");
        } else {
            setSummary("Vulkan driver: Custom '%s' (%s, gpu='%s', fallback=%s)",
                cand.name.c_str(), full.c_str(), detectedGpu.c_str(),
                fallbackUsed ? "yes" : "no");
        }
    } else {
        noteCustomDriverFailure(tempDir, failureReason + " (gpu='" + detectedGpu + "')");
        probeSystemDriverPreflight();
        setSummary("Vulkan driver: ALL CANDIDATES FAILED, using System (%s, gpu='%s')",
            failureReason.c_str(), detectedGpu.c_str());
    }
#else
    (void)tempDir;
    fixMesaCacheForEffectiveDriver("System Vulkan");
    setSummary("Vulkan driver: System (libadrenotools disabled)", "");
#endif
}
