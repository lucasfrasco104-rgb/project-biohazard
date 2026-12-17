#!/usr/bin/env python3
"""Prepare Digger1955/dxvk-gplall (DXVK 2.6.9 Vulkan 1.3 + GPL + Async + Low Latency)
for Android arm64 DXVK-Native shared library build (libhp_dxvk_269.so).

Usage: prepare_269.py <src third_party/dxvk-gplall> <dst build/dxvk-269>
"""
import hashlib, pathlib, shutil, subprocess, sys

src = pathlib.Path(sys.argv[1]).resolve()
dst = pathlib.Path(sys.argv[2]).resolve()

if not (src / "src" / "dxvk").is_dir():
    sys.exit(f"Missing dxvk-gplall source at {src}")

if dst.exists():
    shutil.rmtree(dst)
dst.mkdir(parents=True)

for sub in ("include", "src"):
    shutil.copytree(src / sub, dst / sub, symlinks=True)

def replace(rel, old, new, optional=False, expected_count=None):
    p = dst / rel
    t = p.read_text()
    if old not in t:
        if optional:
            return
        sys.exit(f"prepare_269.py: pattern not found in {rel}:\n{old[:200]}")
    # 0.4.6 build-time guard: replace() only rewrites the FIRST occurrence.
    # For call-sites that must all be wired (pipeline cache), warn loudly
    # if the upstream fork gained/lost a site, instead of silently leaving
    # one uncached. Warn only -- wiring a new site needs context reading,
    # and a hard assert could break the build on a legitimate count change.
    if expected_count is not None:
        found = t.count(old)
        if found != expected_count:
            print(f"[dxvk-269] WARNING: {rel}: expected {expected_count} occurrence(s) "
                  f"of pipeline-cache call-site pattern, found {found}; only the "
                  f"first is wired to hpPipelineCache() -- check for unwired sites")
    p.write_text(t.replace(old, new, 1))

# 1. Generate version.h & buildenv.h
gen = dst / "generated"
gen.mkdir(exist_ok=True)
(gen / "version.h").write_text('#pragma once\n#define DXVK_VERSION "2.6.9-gplall-android"\n')
(gen / "buildenv.h").write_text(
    '#pragma once\n#define DXVK_TARGET "android-arm64"\n'
    '#define DXVK_COMPILER "clang"\n#define DXVK_COMPILER_VERSION "ndk"\n'
)

# 2. Compile built-in GLSL shaders (Vulkan 1.3) to C header arrays
shader_dirs = ("src/dxvk/shaders", "src/dxvk/hud/shaders", "src/d3d11/shaders")
n_sh = 0
for d in shader_dirs:
    sd = dst / d
    if not sd.is_dir():
        continue
    for sh in sorted(sd.iterdir()):
        if sh.suffix not in (".comp", ".frag", ".vert", ".geom"):
            continue
        spv = gen / (sh.stem + ".spv")
        hdr = gen / (sh.stem + ".h")
        subprocess.run(
            ["glslangValidator", "--quiet", "--target-env", "vulkan1.3", str(sh), "-o", str(spv)],
            check=True,
        )
        subprocess.run(
            ["glslangValidator", "--quiet", "--target-env", "vulkan1.3", "--vn", sh.stem, str(sh), "-o", str(hdr)],
            check=True,
        )
        n_sh += 1
print(f"[dxvk-269] compiled {n_sh} built-in shaders for Vulkan 1.3")

# 3. Custom Vulkan driver hook (libadrenotools Turnip / custom .so) in vulkan_loader.cpp
replace(
    "src/vulkan/vulkan_loader.cpp",
    "  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {",
    '  static PFN_vkGetInstanceProcAddr g_android_gipa = nullptr;\n'
    '  extern "C" void dxvkAndroidSetInstanceProcAddr(void* entry) {\n'
    '    g_android_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(entry);\n'
    '  }\n\n'
    '  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {\n'
    '    if (g_android_gipa)\n'
    '      return std::make_pair(nullptr, g_android_gipa);\n',
)

# 4. Forward DXVK Logger::emitMsg to host runtime.log with deduplication
replace(
    "src/util/log/log.cpp",
    "  void Logger::emitMsg(LogLevel level, const std::string& message) {",
    '  extern "C" void hp_dxvk_log(int level, const char* line);\n\n'
    '  void Logger::emitMsg(LogLevel level, const std::string& message) {\n'
    '    if (level >= LogLevel::Warn)\n'
    '      hp_dxvk_log(int(level), message.c_str());\n',
)

# 5. Wire Win32 Semaphore / Event / CloseHandle compatibility to host Win64 runtime handles
replace(
    "src/util/util_win32_compat.h",
    """inline HANDLE CreateSemaphoreA(
        SECURITY_ATTRIBUTES*  lpSemaphoreAttributes,
        LONG                  lInitialCount,
        LONG                  lMaximumCount,
        LPCSTR                lpName) {
/*
  dxvk::Logger::warn("CreateSemaphoreA not implemented.");
*/
  return nullptr;
}""",
    """extern "C" {
  void* hp_dxvk_sem_create(uint32_t initial, uint32_t max);
  void  hp_dxvk_sem_release(void* h);
  void  hp_dxvk_event_set(void* h);
  void  hp_dxvk_handle_close(void* h);
}

inline HANDLE CreateSemaphoreA(
        SECURITY_ATTRIBUTES*  lpSemaphoreAttributes,
        LONG                  lInitialCount,
        LONG                  lMaximumCount,
        LPCSTR                lpName) {
  (void)lpSemaphoreAttributes; (void)lpName;
  return reinterpret_cast<HANDLE>(hp_dxvk_sem_create(
    uint32_t(lInitialCount > 0 ? lInitialCount : 0),
    uint32_t(lMaximumCount > 0 ? lMaximumCount : 1)));
}""",
)
replace(
    "src/util/util_win32_compat.h",
    """inline BOOL ReleaseSemaphore(
        HANDLE hSemaphore,
        LONG   lReleaseCount,
        LONG*  lpPreviousCount) {
/*
  dxvk::Logger::warn("ReleaseSemaphore not implemented.");
*/
  return FALSE;
}

inline BOOL SetEvent(HANDLE hEvent) {
/*
  dxvk::Logger::warn("SetEvent not implemented.");
*/
  return FALSE;
}""",
    """inline BOOL ReleaseSemaphore(
        HANDLE hSemaphore,
        LONG   lReleaseCount,
        LONG*  lpPreviousCount) {
  if (lpPreviousCount) *lpPreviousCount = 0;
  if (!hSemaphore) return FALSE;
  for (LONG i = 0; i < lReleaseCount; i++)
    hp_dxvk_sem_release(hSemaphore);
  return TRUE;
}

inline BOOL SetEvent(HANDLE hEvent) {
  if (!hEvent) return FALSE;
  hp_dxvk_event_set(hEvent);
  return TRUE;
}""",
)
replace(
    "src/util/util_win32_compat.h",
    """inline BOOL CloseHandle(HANDLE hObject) {
/*
  dxvk::Logger::warn("CloseHandle not implemented.");
*/
  return FALSE;
}""",
    """inline BOOL CloseHandle(HANDLE hObject) {
  if (hObject) hp_dxvk_handle_close(hObject);
  return TRUE;
}""",
)

# 6. Register HpAndroidWSI in wsi_platform.h & wsi_platform.cpp (default on Android)
replace(
    "src/wsi/wsi_platform.h",
    "#if defined(DXVK_WSI_WIN32)\n  extern WsiBootstrap Win32WSI;\n#endif",
    "#if defined(DXVK_WSI_HP)\n  extern WsiBootstrap HpAndroidWSI;\n#endif\n"
    "#if defined(DXVK_WSI_WIN32)\n  extern WsiBootstrap Win32WSI;\n#endif",
)
replace(
    "src/wsi/wsi_platform.cpp",
    "#if defined(DXVK_WSI_WIN32)\n    &Win32WSI,\n#endif",
    "#if defined(DXVK_WSI_HP)\n    &HpAndroidWSI,\n#endif\n"
    "#if defined(DXVK_WSI_WIN32)\n    &Win32WSI,\n#endif",
)
replace(
    "src/wsi/wsi_platform.cpp",
    '#if defined(DXVK_WSI_WIN32)\n        hint = "Win32";\n#else\n        throw DxvkError("DXVK_WSI_DRIVER environment variable unset");\n#endif',
    '#if defined(DXVK_WSI_HP)\n        hint = "HP";\n#elif defined(DXVK_WSI_WIN32)\n        hint = "Win32";\n#else\n        throw DxvkError("DXVK_WSI_DRIVER environment variable unset");\n#endif',
)

# 7. Stub wsi_edid.cpp on Android (no libdisplay-info dependency needed)
(dst / "src" / "wsi" / "wsi_edid.cpp").write_text(
    '#include "wsi_edid.h"\n'
    'namespace dxvk::wsi {\n'
    '  std::optional<WsiDisplayMetadata> parseColorimetryInfo(const WsiEdidData&) {\n'
    '    return std::nullopt;\n'
    '  }\n'
    '}\n'
)

# 8. Android ANativeWindow surface-generation tracking in dxvk_presenter.h/.cpp
replace(
    "src/dxvk/dxvk_presenter.h",
    "    VkSurfaceKHR                m_surface     = VK_NULL_HANDLE;",
    "    VkSurfaceKHR                m_surface     = VK_NULL_HANDLE;\n"
    "    uint64_t                    m_surfaceGen  = 0;",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    '#include "dxvk_presenter.h"',
    '#include "dxvk_presenter.h"\n'
    '#include <cstdlib>\n\n'
    'extern "C" uint64_t hp_wsi_surface_gen(void);',
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    "    if (m_surface) {\n      vr = createSwapChain();",
    "    if (m_surface && m_surfaceGen != hp_wsi_surface_gen()) {\n"
    "      destroySurface();\n"
    "    }\n"
    "    if (m_surface) {\n      vr = createSwapChain();",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    "    if (!m_surface) {\n      vr = createSurface();",
    "    if (!m_surface) {\n      m_surfaceGen = hp_wsi_surface_gen();\n      vr = createSurface();",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    "  void Presenter::updateSwapChain() {\n    if (m_dirtySurface || m_dirtySwapchain) {",
    "  void Presenter::updateSwapChain() {\n"
    "    if (m_surface && m_surfaceGen != hp_wsi_surface_gen())\n"
    "      m_dirtySurface = true;\n"
    "    if (m_dirtySurface || m_dirtySwapchain) {",
    optional=True,
)

# 9. Android: ignore VK_SUBOPTIMAL_KHR (landscape preTransform mismatch) and cap swapchain image bloat
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """    if (m_acquireStatus != VK_SUCCESS && m_swapchain)
      Logger::info(str::format("Presenter: Got ", m_acquireStatus, ", recreating swapchain"));

    // If the swap chain is out of date, recreate it and retry. It
    // is possible that we do not get a new swap chain here, e.g.
    // because the window is minimized.
    if (m_acquireStatus != VK_SUCCESS || !m_swapchain) {""",
    """    if (m_acquireStatus != VK_SUCCESS && m_acquireStatus != VK_SUBOPTIMAL_KHR && m_swapchain)
      Logger::info(str::format("Presenter: Got ", m_acquireStatus, ", recreating swapchain"));

    // On Android landscape surfaces, VK_SUBOPTIMAL_KHR is returned every frame due to
    // IDENTITY preTransform vs compositor rotation. Only recreate on actual errors.
    if ((m_acquireStatus != VK_SUCCESS && m_acquireStatus != VK_SUBOPTIMAL_KHR) || !m_swapchain) {""",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """    if (status == VK_SUCCESS) {
      PresenterSync& nextSync = m_semaphores.at(m_frameIndex);""",
    """    if (status == VK_SUCCESS || status == VK_SUBOPTIMAL_KHR) {
      PresenterSync& nextSync = m_semaphores.at(m_frameIndex);""",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """    if (status != VK_SUCCESS) {
      Logger::info(str::format("Presenter: Got ", status, ", recreating swapchain"));

      m_dirtySwapchain = true;
    }""",
    """    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) {
      Logger::info(str::format("Presenter: Got ", status, ", recreating swapchain"));

      m_dirtySwapchain = true;
    }""",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    "    uint32_t count = options.minSwapchainLatency ? minImageCount : (minImageCount + 1);",
    "    uint32_t count = (options.minSwapchainLatency || minImageCount >= 3u) ? minImageCount : (minImageCount + 1);\n"
    "    {\n"
    "      // HP_SWAPCHAIN_MAX3=1 (owner-authorized 2026-12-17, this point\n"
    "      // only): cap image count at 3, present mode (MAILBOX)\n"
    "      // selection untouched, ResizeBuffers/resolution untouched.\n"
    "      // Vulkan floor: count must stay >= minImageCount, so the cap\n"
    "      // is skipped+logged when minImageCount > 3 (old log: 7/8/8).\n"
    "      // 6.0.0: default ON via android_main defaults_on_600();\n"
    "      // HP_SWAPCHAIN_MAX3=0 = previous count. Mirror: hp_sched.h\n"
    "      // hp_swapchain_count(), host-tested in tools/test_sched.c.\n"
    "      const char* hp_sc = std::getenv(\"HP_SWAPCHAIN_MAX3\");\n"
    "      bool hp_max3 = hp_sc && hp_sc[0] == '1' && hp_sc[1] == '\\0';\n"
    "      uint32_t hp_before = count;\n"
    "      if (hp_max3 && count > 3u && minImageCount <= 3u)\n"
    "        count = 3u;\n"
    "      Logger::info(str::format(\"Presenter: swapchain image count min=\", minImageCount,\n"
    "        \" requested=\", hp_before, \" final=\", count,\n"
    "        \" max3=\", hp_max3 ? \"on(HP_SWAPCHAIN_MAX3=1)\" : \"off\",\n"
    "        (hp_max3 && minImageCount > 3u) ? \" cap_skipped=minImageCount>3\" : \"\"));\n"
    "    }",
)

# 10. Android/ARM64: portable prefetch shim, 32 MiB chunk cap, AND thread-safety lock in import*Resource()
replace(
    "src/dxvk/dxvk_memory.cpp",
    "#include <xmmintrin.h>",
    "#if defined(__x86_64__) || defined(__i386__)\n#include <xmmintrin.h>\n#else\n#define _MM_HINT_T0 3\nstatic inline void _mm_prefetch(const char* p, int) { __builtin_prefetch(p, 0, 3); }\n#endif",
)
replace(
    "src/dxvk/dxvk_memory.cpp",
    "VkDeviceSize chunkSize = MaxChunkSize;",
    "VkDeviceSize chunkSize = 32u << 20;",
    optional=True,
)
replace(
    "src/dxvk/dxvk_memory.cpp",
    """  Rc<DxvkResourceAllocation> DxvkMemoryAllocator::importBufferResource(
    const VkBufferCreateInfo&         createInfo,
    const DxvkAllocationInfo&         allocationInfo,
    const DxvkBufferImportInfo&       importInfo) {
    Rc<DxvkResourceAllocation> allocation = m_allocationPool.create(this, nullptr);""",
    """  Rc<DxvkResourceAllocation> DxvkMemoryAllocator::importBufferResource(
    const VkBufferCreateInfo&         createInfo,
    const DxvkAllocationInfo&         allocationInfo,
    const DxvkBufferImportInfo&       importInfo) {
    std::unique_lock lock(m_mutex);
    Rc<DxvkResourceAllocation> allocation = m_allocationPool.create(this, nullptr);""",
)
replace(
    "src/dxvk/dxvk_memory.cpp",
    """  Rc<DxvkResourceAllocation> DxvkMemoryAllocator::importImageResource(
    const VkImageCreateInfo&          createInfo,
    const DxvkAllocationInfo&         allocationInfo,
          VkImage                     imageHandle) {
    Rc<DxvkResourceAllocation> allocation = m_allocationPool.create(this, nullptr);""",
    """  Rc<DxvkResourceAllocation> DxvkMemoryAllocator::importImageResource(
    const VkImageCreateInfo&          createInfo,
    const DxvkAllocationInfo&         allocationInfo,
          VkImage                     imageHandle) {
    std::unique_lock lock(m_mutex);
    Rc<DxvkResourceAllocation> allocation = m_allocationPool.create(this, nullptr);""",
)

# 11. Single shared library: avoid duplicate Logger::s_instance between d3d11_main and dxgi_main
replace(
    "src/dxgi/dxgi_main.cpp",
    '  Logger Logger::s_instance("dxgi.log");\n',
    '  // logger instance: see d3d11_main.cpp (single library)\n',
)

# 12. Quiet harmless stubbed EDID metadata warning
replace(
    "src/dxgi/dxgi_output.cpp",
    'Logger::err("DXGI: Failed to parse display metadata + colorimetry info, using blank.");',
    'Logger::info("DXGI: Using default display metadata on Android WSI.");',
)

# 13. Persistent on-disk VkPipelineCache for DXVK 2.6.9 (saves compiled GPU binaries across restarts)
replace(
    "src/dxvk/dxvk_device.h",
    """    void waitForIdle();
    
  private:""",
    """    void waitForIdle();

    VkPipelineCache hpPipelineCache() const { return m_hpPipeCache; }
    void saveHpPipelineCache();
    
  private:""",
)
replace(
    "src/dxvk/dxvk_device.h",
    """    Rc<vk::DeviceFn>            m_vkd;
    D3DKMT_HANDLE               m_kmtLocal = 0;""",
    """    Rc<vk::DeviceFn>            m_vkd;
    VkPipelineCache             m_hpPipeCache = VK_NULL_HANDLE;
    D3DKMT_HANDLE               m_kmtLocal = 0;
    static VkPipelineCache initHpPipelineCache(const Rc<vk::DeviceFn>& vkd);""",
)
replace(
    "src/dxvk/dxvk_device.cpp",
    '#include "framepacer/dxvk_framepacer.h"\n',
    """#include "framepacer/dxvk_framepacer.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

extern "C" const char* hp_userdir(void);
static dxvk::DxvkDevice* g_hpPipeCacheDev = nullptr;
static dxvk::mutex g_hpPipeCacheMu;
extern "C" void hp_dxvk_save_pipeline_cache(void) {
  std::lock_guard<dxvk::mutex> lk(g_hpPipeCacheMu);
  if (g_hpPipeCacheDev) g_hpPipeCacheDev->saveHpPipelineCache();
}
""",
)
replace(
    "src/dxvk/dxvk_device.cpp",
    """    m_vkd               (vkd),
    m_debugFlags        (instance->debugFlags()),""",
    """    m_vkd               (vkd),
    m_hpPipeCache       (initHpPipelineCache(vkd)),
    m_debugFlags        (instance->debugFlags()),""",
)
replace(
    "src/dxvk/dxvk_device.cpp",
    """      else
        m_kmtLocal = create.hDevice;
    }

  }""",
    """      else
        m_kmtLocal = create.hDevice;
    }
    {
      std::lock_guard<dxvk::mutex> lk(g_hpPipeCacheMu);
      g_hpPipeCacheDev = this;
    }
  }

  static std::string hpPipeCachePath() {
    const char* dir = std::getenv("DXVK_STATE_CACHE_PATH");
    if (dir && *dir) return std::string(dir) + "/vk_pipeline.cache";
    const char* u = hp_userdir();
    if (u && *u) return std::string(u) + "/dxvk269_cache/vk_pipeline.cache";
    return std::string();
  }

  VkPipelineCache DxvkDevice::initHpPipelineCache(const Rc<vk::DeviceFn>& vkd) {
    std::vector<char> blob;
    std::string p = hpPipeCachePath();
    long fileLen = 0;
    int loadErrno = 0;
    const char* reason = p.empty() ? "no_path" : "absent";
    if (!p.empty()) {
      errno = 0;
      FILE* f = std::fopen(p.c_str(), "rb");
      if (!f) {
        loadErrno = errno;
        reason = loadErrno == ENOENT ? "absent" : "open_error";
      } else {
        if (std::fseek(f, 0, SEEK_END) == 0) {
          long sz = std::ftell(f);
          fileLen = sz > 0 ? sz : 0;
          if (sz <= 0) {
            reason = "empty";
          } else if (sz >= (128l << 20)) {
            reason = "too_big";
          } else {
            std::rewind(f);
            blob.resize(size_t(sz));
            if (std::fread(blob.data(), 1, blob.size(), f) != blob.size()) {
              blob.clear();
              reason = "short_read";
            } else {
              reason = "ok";
            }
          }
        } else {
          loadErrno = errno;
          reason = "seek_error";
        }
        std::fclose(f);
      }
    }
    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    ci.initialDataSize = blob.size();
    ci.pInitialData = blob.empty() ? nullptr : blob.data();
    VkPipelineCache cache = VK_NULL_HANDLE;
    VkResult vr = vkd->vkCreatePipelineCache(vkd->device(), &ci, nullptr, &cache);
    if (vr == VK_SUCCESS) {
      Logger::info(str::format("DXVK-269: VkPipelineCache loaded (", blob.size() / 1024,
        " KiB) path=", p, " file_len=", fileLen, " reason=", reason,
        " errno=", loadErrno, loadErrno ? std::strerror(loadErrno) : ""));
      return cache;
    }
    Logger::warn(str::format("DXVK-269: VkPipelineCache create failed vr=", int(vr),
      " path=", p, " file_len=", fileLen, " blob_len=", blob.size(), " reason=", reason));
    if (!blob.empty()) {
      // Saved blob rejected (driver/header changed): retry empty so this session
      // still gets a working cache that the next save can overwrite.
      ci.initialDataSize = 0;
      ci.pInitialData = nullptr;
      cache = VK_NULL_HANDLE;
      vr = vkd->vkCreatePipelineCache(vkd->device(), &ci, nullptr, &cache);
      if (vr == VK_SUCCESS) {
        Logger::warn(str::format("DXVK-269: VkPipelineCache loaded (0 KiB) path=", p,
          " reason=rejected_saved_blob"));
        return cache;
      }
      Logger::warn(str::format("DXVK-269: VkPipelineCache empty retry failed vr=", int(vr), " path=", p));
    }
    return VK_NULL_HANDLE;
  }

  void DxvkDevice::saveHpPipelineCache() {
    if (!m_hpPipeCache) {
      Logger::warn("DXVK-269: VkPipelineCache save skipped reason=no_cache_handle");
      return;
    }
    std::string p = hpPipeCachePath();
    if (p.empty()) {
      Logger::warn("DXVK-269: VkPipelineCache save skipped reason=no_path");
      return;
    }
    size_t sz = 0;
    VkResult vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_hpPipeCache, &sz, nullptr);
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("DXVK-269: VkPipelineCache save failed stage=getdata_size vr=", int(vr),
        " sz=", sz, " path=", p));
      return;
    }
    std::vector<char> blob(sz);
    vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_hpPipeCache, &sz, blob.data());
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("DXVK-269: VkPipelineCache save failed stage=getdata vr=", int(vr),
        " sz=", sz, " path=", p));
      return;
    }
    std::string tmp = p + ".tmp";
    errno = 0;
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
      int e = errno;
      Logger::warn(str::format("DXVK-269: VkPipelineCache save failed stage=fopen path=", tmp,
        " errno=", e, " ", std::strerror(e)));
      return;
    }
    bool ok = (std::fwrite(blob.data(), 1, sz, f) == sz);
    const char* stage = "fwrite";
    if (ok && std::fflush(f) != 0) { ok = false; stage = "fflush"; }
    if (ok && ::fsync(::fileno(f)) != 0) { ok = false; stage = "fsync"; }
    int saveErrno = errno;
    if (std::fclose(f) != 0 && ok) { ok = false; stage = "fclose"; saveErrno = errno; }
    if (!ok) {
      std::remove(tmp.c_str());
      Logger::warn(str::format("DXVK-269: VkPipelineCache save failed stage=", stage,
        " path=", tmp, " errno=", saveErrno, " ", std::strerror(saveErrno)));
      return;
    }
    if (std::rename(tmp.c_str(), p.c_str()) != 0) {
      int e = errno;
      std::remove(tmp.c_str());
      Logger::warn(str::format("DXVK-269: VkPipelineCache save failed stage=rename path=", p,
        " errno=", e, " ", std::strerror(e)));
      return;
    }
    std::string dir = p.substr(0, p.find_last_of('/'));
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
    Logger::info(str::format("DXVK-269: VkPipelineCache saved (", sz / 1024, " KiB) path=", p));
  }
""",
)
replace(
    "src/dxvk/dxvk_device.cpp",
    """    // Stop workers explicitly in order to prevent
    // access to structures that are being destroyed.
    m_objects.pipelineManager().stopWorkerThreads();
  }""",
    """    // Stop workers explicitly in order to prevent
    // access to structures that are being destroyed.
    m_objects.pipelineManager().stopWorkerThreads();

    {
      std::lock_guard<dxvk::mutex> lk(g_hpPipeCacheMu);
      if (g_hpPipeCacheDev == this) g_hpPipeCacheDev = nullptr;
    }
    saveHpPipelineCache();
    if (m_hpPipeCache) {
      m_vkd->vkDestroyPipelineCache(m_vkd->device(), m_hpPipeCache, nullptr);
      m_hpPipeCache = VK_NULL_HANDLE;
    }
  }""",
)
replace(
    "src/dxvk/dxvk_graphics.cpp",
    "vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateGraphicsPipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    expected_count=1,
)
replace(
    "src/dxvk/dxvk_shader.cpp",
    "vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateGraphicsPipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    expected_count=1,
)
replace(
    "src/dxvk/dxvk_shader.cpp",
    "vk->vkCreateComputePipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateComputePipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    expected_count=1,
)
replace(
    "src/dxvk/dxvk_compute.cpp",
    """    VkResult vr = vk->vkCreateComputePipelines(vk->device(),
          VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);""",
    """    VkResult vr = vk->vkCreateComputePipelines(vk->device(),
          m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);""",
    expected_count=1,
)

# 0.4.6: final sweep -- any vkCreate*Pipelines call still passing
# VK_NULL_HANDLE as the pipeline cache after wiring is an unwired site
# (e.g. a new GPL path in a future fork). Warn with file/line; runtime
# behavior is unchanged.
import re as _re
_unwired = []
for _cpp in sorted((dst / "src" / "dxvk").rglob("*.cpp")):
    for _ln, _line in enumerate(_cpp.read_text(errors="ignore").splitlines(), 1):
        if _re.search(r"vkCreate(Graphics|Compute)Pipelines\b", _line) and "VK_NULL_HANDLE" in _line:
            _unwired.append(f"{_cpp.relative_to(dst)}:{_ln}: {_line.strip()}")
if _unwired:
    print("[dxvk-269] WARNING: unwired vkCreate*Pipelines call-site(s) with "
          "VK_NULL_HANDLE pipeline cache (not using hpPipelineCache):")
    for _u in _unwired:
        print(f"[dxvk-269] WARNING:   {_u}")
else:
    print("[dxvk-269] pipeline-cache call-site check: all vkCreate*Pipelines wired")

# FP16 / RelaxedPrecision audit (Mali item, 2026-12-17): forcing
# RelaxedPrecision on every float op needs a patch inside the DXBC->
# SPIR-V compiler, whose source is external to this repo (fetched by
# CI; no local copy to verify a pattern against). A blind replace()
# here would either break the single final build or silently no-op.
# So this step only REPORTS where the fetched source handles
# min-precision/RelaxedPrecision, giving the next round exact
# file:line evidence to write a verified, gated patch against.
# It changes no source and cannot fail the build.
try:
    _fp16_hits = []
    for _f in sorted((dst / "src").rglob("*")):
        if _f.suffix not in (".cpp", ".h", ".hpp"):
            continue
        for _ln, _line in enumerate(_f.read_text(errors="ignore").splitlines(), 1):
            if "RelaxedPrecision" in _line or "minPrecision" in _line or "MinPrecision" in _line:
                _fp16_hits.append(f"{_f.relative_to(dst)}:{_ln}: {_line.strip()[:160]}")
    if _fp16_hits:
        print(f"[dxvk-269] FP16 audit: {len(_fp16_hits)} RelaxedPrecision/minPrecision site(s):")
        for _h in _fp16_hits[:40]:
            print(f"[dxvk-269] FP16 audit:   {_h}")
    else:
        print("[dxvk-269] FP16 audit: no RelaxedPrecision/minPrecision sites found "
              "in fetched source (forced-FP16 patch has no anchor here)")
except Exception as _e:  # audit must never break the build
    print(f"[dxvk-269] FP16 audit skipped: {_e}")

# Record SHA256 of prepare_269.py for incremental builds
sha = hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest()
(dst / "PREPARE_269_SHA256").write_text(sha + "\n")
print(f"[dxvk-269] prepared {dst} cleanly (sha={sha[:12]})")
