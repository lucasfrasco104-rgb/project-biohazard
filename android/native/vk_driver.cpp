// Custom Vulkan driver loader via libadrenotools (BSD-2-Clause) for Project Biohazard (RE Engine 2017).
// Supports:
//   - RE2_VK_DRIVER=auto   : Auto-select bundled Mesa Turnip ONLY on Adreno 6xx; System Vulkan on
//                            Adreno 7xx/8xx; on Mali/Immortalis/Xclipse (ARM vendor 0x13B5) auto-pick
//                            an installed custom driver (PanVK preferred) when one exists, else System.
//   - RE2_VK_DRIVER=turnip : Force bundled Mesa Turnip (libvulkan_turnip.so).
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
#ifdef RE2_ADRENOTOOLS
#include <adrenotools/driver.h>
#include <vulkan/vulkan.h>
#endif

static void* g_vk_gipa = nullptr;
static char g_vk_summary[256] = "Vulkan driver: System (default)";
static char g_vk_gpu[128] = "unknown";

extern "C" void* re2GetVulkanInstanceProcAddr(void) { return g_vk_gipa; }
extern "C" const char* re2GetVulkanDriverSummary(void) { return g_vk_summary; }
extern "C" const char* re2GetDetectedGpu(void) { return g_vk_gpu; }

static void setSummary(const char* fmt, const char* a, const char* b = "", const char* c = "") {
    std::snprintf(g_vk_summary, sizeof(g_vk_summary), fmt, a ? a : "", b ? b : "", c ? c : "");
    __android_log_print(ANDROID_LOG_INFO, "RE2Recomp", "%s", g_vk_summary);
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

static bool probeVulkanDriverHasAdapter(void* gipaRaw, std::string* outName = nullptr) {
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
    if (ok && outName && getProps) {
        VkPhysicalDevice dev = VK_NULL_HANDLE;
        uint32_t one = 1;
        if (enumDevs(inst, &one, &dev) == VK_SUCCESS && dev != VK_NULL_HANDLE) {
            VkPhysicalDeviceProperties props{};
            getProps(dev, &props);
            *outName = props.deviceName;
        }
    }
    if (destroyInst) destroyInst(inst, nullptr);
    return ok;
}

/* FristOneRR PanVK (3.5/3.6.0/3.7.0) has a DT_NEEDED on libhardware.so and uses a
 * single symbol from it (hw_get_module, to load the gralloc HAL module). libhardware.so
 * is a private system library, not a public NDK API: it may not resolve in the app's
 * library namespace, so dlopen() of the driver fails and the app silently falls back
 * to the stock driver ("does not work"). The faux123 build does not need this (it
 * needs libz.so instead), which is why it loads while FristOneRR does not.
 * Pre-load libhardware.so RTLD_GLOBAL before loading a custom driver so the driver's
 * NEEDED entry resolves. Never fatal: on failure we only log and carry on (the driver
 * may still load through another path). The handle is intentionally never dlclosed:
 * the symbols must stay available while the driver is loaded. */
static void preloadLibhardwareForCustomDriver(void) {
    void* h = dlopen("/system/lib64/libhardware.so", RTLD_NOW | RTLD_GLOBAL);
    if (h) {
        __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
            "libhardware preload: OK (/system/lib64/libhardware.so)");
    } else {
        const char* err = dlerror();
        __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
            "libhardware preload: FAILED (%s)", err ? err : "unknown error");
    }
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

static bool isTurnipAutoGpu(const std::string& raw, uint32_t vendorId, uint32_t sysApiVersion) {
    if (vendorId != 0 && vendorId != 0x5143) return false; // 0x5143 = Qualcomm
    std::string lower;
    lower.reserve(raw.size());
    for (char c : raw) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    size_t pos = lower.find("adreno");
    if (pos == std::string::npos) return false;
    pos += 6;
    while (pos < lower.size() && !std::isdigit(static_cast<unsigned char>(lower[pos]))) ++pos;
    if (pos >= lower.size()) return false;
    if (lower[pos] == '6') return true; // Adreno 6xx: always Auto-Turnip
    /* Adreno 7xx shipping legacy Vulkan < 1.3 (e.g. Samsung Tab S8 / S22 Adreno 730 on Qualcomm
     * 512.615.98 Vulkan 1.1.128) suffers severe RE Engine post-process corruption on stock driver;
     * bundled Mesa Turnip provides Vulkan 1.4+ and clean rendering. Adreno 7xx >= 1.3 and 8xx
     * (e.g. Odin 3 Adreno 830) stay on System Vulkan. */
    if (lower[pos] == '7' && sysApiVersion > 0 && sysApiVersion < VK_MAKE_API_VERSION(0, 1, 3, 0))
        return true;
    return false;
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

    std::string drvDir, drvLib;
    const char* extDir = std::getenv("RE2_VK_DRIVER_DIR");
    const char* extLib = std::getenv("RE2_VK_DRIVER_LIB");
    const char* extName = std::getenv("RE2_VK_DRIVER_NAME");
    bool isCustom = (extDir && *extDir && extLib && *extLib);
    std::string customName = (extName && *extName) ? extName : "";
    bool maliAutoPick = false;

    if (isCustom) {
        drvDir = extDir;
        drvLib = extLib;
    } else {
        const char* mode = std::getenv("RE2_VK_DRIVER");
        if (!mode || !*mode) mode = "auto";
        if (std::strcmp(mode, "system") == 0) {
            setSummary("Vulkan driver: System (manual, gpu='%s')", detectedGpu.c_str());
            return;
        }
        /* Mali auto-pick: on ARM GPUs (vendor 0x13B5) the stock driver does not run the
         * game, so in auto mode use an installed custom driver (PanVK preferred) when
         * one exists. Explicit "turnip"/"system" modes are never overridden. */
        if (std::strcmp(mode, "auto") == 0 && vendorId == 0x13B5) {
            const char* drvRoot = std::getenv("RE2_VK_DRIVERS_DIR");
            std::string fDir, fLib, fName;
            if (findInstalledCustomDriver(drvRoot, &fDir, &fLib, &fName)) {
                drvDir = fDir;
                drvLib = fLib;
                customName = fName;
                isCustom = true;
                maliAutoPick = true;
                __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
                    "Mali auto-pick: custom driver '%s' (%s)", fName.c_str(), fLib.c_str());
            }
        }
        if (!isCustom) {
            std::string bundled = hooks + "libvulkan_turnip.so";
            if (access(bundled.c_str(), R_OK) != 0) {
                setSummary("Vulkan driver: System (no bundled Turnip, gpu='%s')", detectedGpu.c_str());
                return;
            }
            if (std::strcmp(mode, "turnip") == 0) {
                drvDir = hooks;
                drvLib = "libvulkan_turnip.so";
            } else {
                if (!isTurnipAutoGpu(detectedGpu, vendorId, sysApiVersion)) {
                    if (vendorId == 0x13B5) {
                        setSummary("Vulkan driver: System (auto, Mali gpu='%s', no custom driver installed)", detectedGpu.c_str());
                    } else {
                        setSummary("Vulkan driver: System (auto, gpu='%s')", detectedGpu.c_str());
                    }
                    return;
                }
                drvDir = hooks;
                drvLib = "libvulkan_turnip.so";
            }
        }
    }

    if (!drvDir.empty() && drvDir.back() != '/') drvDir += '/';
    if (isCustom) {
        /* See preloadLibhardwareForCustomDriver: FristOneRR PanVK needs libhardware.so
         * (DT_NEEDED, hw_get_module) and it may not resolve in the app namespace on its
         * own. A failed preload never aborts the load; the log line says if it worked. */
        preloadLibhardwareForCustomDriver();
    }
    void* h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM,
        tempDir && *tempDir ? tempDir : nullptr, hooks.c_str(), drvDir.c_str(), drvLib.c_str(), nullptr, nullptr);
    if (!h && isCustom) {
        std::string fullPath = drvDir + drvLib;
        h = dlopen(fullPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
    if (h) {
        void* fn = dlsym(h, "vkGetInstanceProcAddr");
        if (!fn) {
            /* Pure ICD drivers (PanVK) export only vk_icd* symbols. Negotiate the ICD
             * loader interface and use vk_icdGetInstanceProcAddr as the entry point. */
            auto negotiate = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(
                dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion"));
            auto icdGipa = reinterpret_cast<PFN_vk_icdGetInstanceProcAddr>(
                dlsym(h, "vk_icdGetInstanceProcAddr"));
            if (negotiate && icdGipa) {
                uint32_t icdVer = 5;
                if (negotiate(&icdVer) == VK_SUCCESS && icdVer >= 2) {
                    fn = reinterpret_cast<void*>(icdGipa);
                    __android_log_print(ANDROID_LOG_INFO, "RE2Recomp",
                        "Vulkan driver: loaded via ICD interface (version %u)", icdVer);
                }
            }
        }
        std::string devName;
        if (fn && probeVulkanDriverHasAdapter(fn, &devName)) {
            std::string devLower;
            for (char c : devName) devLower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            if (!isCustom && devLower.find("turnip") == std::string::npos) {
                dlclose(h);
                setSummary("Vulkan driver: System fallback (Turnip hook fell back to '%s', gpu='%s')",
                    devName.empty() ? drvLib.c_str() : devName.c_str(), detectedGpu.c_str());
                return;
            }
            g_vk_gipa = fn;
            if (isCustom) {
                std::string full = drvDir + drvLib;
                if (maliAutoPick) {
                    setSummary("Vulkan driver: Custom '%s' (Mali auto-pick, %s, gpu='%s')",
                        customName.empty() ? drvLib.c_str() : customName.c_str(),
                        full.c_str(), detectedGpu.c_str());
                } else {
                    setSummary("Vulkan driver: Custom '%s' (%s, gpu='%s')",
                        customName.empty() ? drvLib.c_str() : customName.c_str(),
                        full.c_str(), detectedGpu.c_str());
                }
            } else {
                setSummary("Vulkan driver: Mesa Turnip ('%s', gpu='%s')",
                    devName.empty() ? drvLib.c_str() : devName.c_str(), detectedGpu.c_str());
            }
        } else {
            dlclose(h);
            if (isCustom) {
                std::string reason = "custom driver '" + (customName.empty() ? drvLib : customName) +
                    "' loaded but reported 0 adapters (gpu='" + detectedGpu + "')";
                noteCustomDriverFailure(tempDir, reason);
                setSummary("Vulkan driver: CUSTOM DRIVER FAILED, using System (0 adapters for %s, gpu='%s')", drvLib.c_str(), detectedGpu.c_str());
            } else {
                setSummary("Vulkan driver: System fallback (0 adapters for %s, gpu='%s')", drvLib.c_str(), detectedGpu.c_str());
            }
        }
    } else {
        if (isCustom) {
            std::string reason = "adrenotools failed for '" + (customName.empty() ? drvLib : customName) +
                "' (gpu='" + detectedGpu + "')";
            noteCustomDriverFailure(tempDir, reason);
            setSummary("Vulkan driver: CUSTOM DRIVER FAILED, using System (adrenotools failed for %s, gpu='%s')", drvLib.c_str(), detectedGpu.c_str());
        } else {
            setSummary("Vulkan driver: System fallback (adrenotools failed for %s, gpu='%s')", drvLib.c_str(), detectedGpu.c_str());
        }
    }
#else
    (void)tempDir;
    setSummary("Vulkan driver: System (libadrenotools disabled)", "");
#endif
}
