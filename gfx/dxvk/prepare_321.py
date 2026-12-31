#!/usr/bin/env python3
"""Prepare official DXVK 3.2.1 (doitsujin/dxvk, tag v3.2.1, commit
83247ae03db742faee609d31619a86dcdbfe0a3e) for the Android arm64
DXVK-Native shared-library build (libhp_dxvk_321.so), following the
same pattern as prepare_269.py / prepare_1103.py.

Usage: prepare_321.py <src third_party/dxvk-321> <dst build/dxvk-321>

The official release asset (dxvk-3.2.1.tar.gz, sha256
18798917339c189a6b310f7f72a52fb85bbffc3b2c947b7934b5d271e522405c) is
Windows DLLs only and cannot be used by this native port, so -- like
1.10.3 -- the pinned source tag is fetched by tools/fetch_deps.sh and
compiled here. 3.2.1 differs from the 2.6.9-gplall fork: no
framepacer, no gplAsyncCache/minSwapchainLatency/useEarlyDiscard keys,
the DXBC->SPIR-V compiler is the dxbc-spirv subproject, and the shader
cache env is DXVK_SHADER_CACHE_PATH. Every patch below is anchored on
the exact v3.2.1 tree and fails the build if an anchor moves.
"""
import hashlib, pathlib, re, shutil, subprocess, sys

src = pathlib.Path(sys.argv[1]).resolve()
dst = pathlib.Path(sys.argv[2]).resolve()

if not (src / "src" / "dxvk").is_dir():
    sys.exit(f"Missing DXVK 3.2.1 source at {src}")
for sub in ("include/vulkan/include", "include/spirv/include",
            "include/native/directx", "subprojects/dxbc-spirv/dxbc",
            "subprojects/dxbc-spirv/submodules/spirv_headers/include"):
    if not (src / sub).is_dir():
        sys.exit(f"Missing submodule dir {sub} in {src} (run tools/fetch_deps.sh)")

if dst.exists():
    shutil.rmtree(dst)
dst.mkdir(parents=True)

for sub in ("include", "src"):
    shutil.copytree(src / sub, dst / sub, symlinks=True)
# dxbc-spirv subproject (DXBC/SM3 -> IR -> SPIR-V compiler, new in 3.x):
# copy only what the CMake glob compiles, plus its SPIRV-Headers.
dxbc_src = src / "subprojects" / "dxbc-spirv"
dxbc_dst = dst / "subprojects" / "dxbc-spirv"
for sub in ("dxbc", "ir", "sm3", "spirv", "util"):
    shutil.copytree(dxbc_src / sub, dxbc_dst / sub, symlinks=True)
shutil.copytree(dxbc_src / "submodules" / "spirv_headers" / "include",
                dxbc_dst / "submodules" / "spirv_headers" / "include",
                symlinks=True)

def replace(rel, old, new, optional=False, count=1):
    p = dst / rel
    t = p.read_text()
    found = t.count(old)
    if found < count:
        if optional:
            return 0
        sys.exit(f"prepare_321.py: pattern not found in {rel} "
                 f"(wanted {count}, found {found}):\n{old[:200]}")
    p.write_text(t.replace(old, new, count))
    return count

def replace_all(rel, old, new, expected):
    p = dst / rel
    t = p.read_text()
    found = t.count(old)
    if found != expected:
        sys.exit(f"prepare_321.py: {rel}: expected {expected} occurrence(s) "
                 f"of {old[:120]!r}, found {found}")
    p.write_text(t.replace(old, new))

# 1. Generate version.h & buildenv.h (same as prepare_269.py step 1).
gen = dst / "generated"
gen.mkdir(exist_ok=True)
(gen / "version.h").write_text('#pragma once\n#define DXVK_VERSION "3.2.1-android"\n')
(gen / "buildenv.h").write_text(
    '#pragma once\n#define DXVK_TARGET "android-arm64"\n'
    '#define DXVK_COMPILER "clang"\n#define DXVK_COMPILER_VERSION "ndk"\n'
)

# 2. Compile built-in GLSL shaders (Vulkan 1.3, as upstream meson does)
# to C header arrays.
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
print(f"[dxvk-321] compiled {n_sh} built-in shaders for Vulkan 1.3")

# 3. Custom Vulkan driver hook (libadrenotools / PanVK ICD) in
# vulkan_loader.cpp -- identical anchor to prepare_269.py step 3.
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

# 4. Forward DXVK Logger::emitMsg to host runtime.log (269 step 4).
replace(
    "src/util/log/log.cpp",
    "  void Logger::emitMsg(LogLevel level, const std::string& message) {",
    '  extern "C" void hp_dxvk_log(int level, const char* line);\n\n'
    '  void Logger::emitMsg(LogLevel level, const std::string& message) {\n'
    # [present-probe] lines are emitted with Logger::info (level 2) by the
    # opt-in presenter probe; forward only those info lines (plus Warn and
    # above as before) so HP_DXVK_PRESENT_PROBE=1 alone reaches the runtime
    # log. hp_dxvk_log still filters by HP_DXVK_LOG / the probe env.
    '    if (level >= LogLevel::Warn || (level == LogLevel::Info && message.find("[present-probe]") != std::string::npos))\n'
    '      hp_dxvk_log(int(level), message.c_str());\n',
)

# 5. Wire Win32 Semaphore / Event / CloseHandle compatibility to host
# Win64 runtime handles (269 step 5; upstream 3.2.1 stub bodies warn
# with Logger::warn instead of the commented-out form in gplall).
replace(
    "src/util/util_win32_compat.h",
    """inline HANDLE CreateSemaphoreA(
        SECURITY_ATTRIBUTES*  lpSemaphoreAttributes,
        LONG                  lInitialCount,
        LONG                  lMaximumCount,
        LPCSTR                lpName) {
  dxvk::Logger::warn("CreateSemaphoreA not implemented.");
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
  dxvk::Logger::warn("ReleaseSemaphore not implemented.");
  return FALSE;
}

inline BOOL SetEvent(HANDLE hEvent) {
  dxvk::Logger::warn("SetEvent not implemented.");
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
  dxvk::Logger::warn("CloseHandle not implemented.");
  return FALSE;
}""",
    """inline BOOL CloseHandle(HANDLE hObject) {
  if (hObject) hp_dxvk_handle_close(hObject);
  return TRUE;
}""",
)

# 6. Register HpAndroidWSI in wsi_platform.h & wsi_platform.cpp
# (269 step 6; 3.2.1 also lists SDL3/SDL2/GLFW/XCB/Wayland, all off).
replace(
    "src/wsi/wsi_platform.h",
    "#if defined(DXVK_WSI_WIN32)\n  extern WsiBootstrap Win32WSI;\n#endif",
    "#if defined(DXVK_WSI_HP)\n  extern WsiBootstrap HpAndroidWSI;\n#endif\n"
    "#if defined(DXVK_WSI_WIN32)\n  extern WsiBootstrap Win32WSI;\n#endif",
)
replace(
    "src/wsi/wsi_platform.cpp",
    "  static const WsiBootstrap *wsiBootstrap[] = {\n#if defined(DXVK_WSI_WIN32)",
    "  static const WsiBootstrap *wsiBootstrap[] = {\n"
    "#if defined(DXVK_WSI_HP)\n    &HpAndroidWSI,\n#endif\n"
    "#if defined(DXVK_WSI_WIN32)",
)
replace(
    "src/wsi/wsi_platform.cpp",
    '#if defined(DXVK_WSI_WIN32)\n        hint = "Win32";\n#else\n        throw DxvkError("DXVK_WSI_DRIVER environment variable unset");\n#endif',
    '#if defined(DXVK_WSI_HP)\n        hint = "HP";\n#elif defined(DXVK_WSI_WIN32)\n        hint = "Win32";\n#else\n        throw DxvkError("DXVK_WSI_DRIVER environment variable unset");\n#endif',
)

# 7. Stub wsi_edid.cpp on Android (no libdisplay-info needed; 269 step 7).
(dst / "src" / "wsi" / "wsi_edid.cpp").write_text(
    '#include "wsi_edid.h"\n'
    'namespace dxvk::wsi {\n'
    '  std::optional<WsiDisplayMetadata> parseColorimetryInfo(const WsiEdidData&) {\n'
    '    return std::nullopt;\n'
    '  }\n'
    '}\n'
)

# 8. Android ANativeWindow surface-generation tracking in
# dxvk_presenter.h/.cpp (269 step 8, anchors revalidated on 3.2.1:
# recreateSwapChain/updateSwapChain have the same shape).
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
)

# 9. Android: ignore VK_SUBOPTIMAL_KHR (landscape preTransform
# mismatch) and the owner-authorized HP_SWAPCHAIN_MAX3 image-count cap
# (269 step 9; in 3.2.1 the count lives in pickImageCount() and there
# is no minSwapchainLatency option, so the base count is min+1).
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
    """    uint32_t count = minImageCount + 1;

    if (count > maxImageCount && maxImageCount != 0)
      count = maxImageCount;

    return count;""",
    """    uint32_t count = minImageCount + 1;

    if (count > maxImageCount && maxImageCount != 0)
      count = maxImageCount;

    {
      // HP_SWAPCHAIN_MAX3=1 (owner-authorized 2026-12-17, this point
      // only; same gate as the 2.6.9 backend): cap image count at 3,
      // present-mode selection untouched, ResizeBuffers/resolution
      // untouched. Vulkan floor: count must stay >= minImageCount,
      // so the cap is skipped+logged when minImageCount > 3.
      // Default ON via android_main defaults; HP_SWAPCHAIN_MAX3=0 =
      // previous count.
      const char* hp_sc = std::getenv("HP_SWAPCHAIN_MAX3");
      bool hp_max3 = hp_sc && hp_sc[0] == '1' && hp_sc[1] == '\\0';
      uint32_t hp_before = count;
      if (hp_max3 && count > 3u && minImageCount <= 3u)
        count = 3u;
      Logger::info(str::format("Presenter: swapchain image count min=", minImageCount,
        " requested=", hp_before, " final=", count,
        " max3=", hp_max3 ? "on(HP_SWAPCHAIN_MAX3=1)" : "off",
        (hp_max3 && minImageCount > 3u) ? " cap_skipped=minImageCount>3" : ""));
    }

    return count;""",
)

# 10. 32 MiB chunk cap (269 step 10). 3.2.1 already locks
# importBufferResource/importImageResource and has no xmmintrin
# prefetch shim to port, so only the chunk-size cap is adapted:
# determineMaxChunkSize() starts from the 256 MiB pool maximum.
replace(
    "src/dxvk/dxvk_memory.cpp",
    "    VkDeviceSize size = DxvkMemoryPool::MaxChunkSize;",
    "    // HP: 32 MiB chunk cap on Mali-class unified memory (same cap\n"
    "    // as prepare_269.py); the mappable/heap reductions below and\n"
    "    // the MinChunkSize floor still apply on top of it.\n"
    "    VkDeviceSize size = std::min<VkDeviceSize>(DxvkMemoryPool::MaxChunkSize, 32u << 20);",
)

# 11. Single shared library: avoid duplicate Logger::s_instance
# between d3d11_main and dxgi_main (269 step 11).
replace(
    "src/dxgi/dxgi_main.cpp",
    '  Logger Logger::s_instance("dxgi.log");\n',
    '  // logger instance: see d3d11_main.cpp (single library)\n',
)

# 12. Quiet harmless stubbed EDID metadata warning (269 step 12).
replace(
    "src/dxgi/dxgi_output.cpp",
    'Logger::err("DXGI: Failed to parse display metadata + colorimetry info, using blank.");',
    'Logger::info("DXGI: Using default display metadata on Android WSI.");',
)

# 13. Persistent on-disk VkPipelineCache in its OWN cache dir
# (dxvk321_cache, never mixed with dxvk269_cache), adapted from
# prepare_269.py step 13. 3.2.1 has no framepacer header and the
# device ctor/dtor anchors differ; pipeline creation sites are more
# numerous (GPL libraries + built-in pipelines) and are ALL wired
# below with exact occurrence counts.
replace(
    "src/dxvk/dxvk_device.h",
    "    void waitForIdle();",
    "    void waitForIdle();\n\n"
    "    VkPipelineCache hpPipelineCache() const { return m_hpPipeCache; }\n"
    "    void saveHpPipelineCache();",
)
replace(
    "src/dxvk/dxvk_device.h",
    "    Rc<vk::DeviceFn>            m_vkd;\n    D3DKMT_HANDLE               m_kmtLocal = 0;",
    "    Rc<vk::DeviceFn>            m_vkd;\n"
    "    VkPipelineCache             m_hpPipeCache = VK_NULL_HANDLE;\n"
    "    D3DKMT_HANDLE               m_kmtLocal = 0;\n"
    "    static VkPipelineCache initHpPipelineCache(const Rc<vk::DeviceFn>& vkd);",
)
replace(
    "src/dxvk/dxvk_device.cpp",
    '#include "dxvk_device.h"\n',
    """#include "dxvk_device.h"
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
    "    m_vkd               (vkd),\n    m_debugFlags        (instance->debugFlags()),",
    "    m_vkd               (vkd),\n"
    "    m_hpPipeCache       (initHpPipelineCache(vkd)),\n"
    "    m_debugFlags        (instance->debugFlags()),",
)
replace(
    "src/dxvk/dxvk_device.cpp",
    """      else
        m_kmtLocal = create.hDevice;
    }

    determineShaderOptions();""",
    """      else
        m_kmtLocal = create.hDevice;
    }
    {
      std::lock_guard<dxvk::mutex> lk(g_hpPipeCacheMu);
      g_hpPipeCacheDev = this;
    }

    determineShaderOptions();""",
)
# Append the cache implementation right after the ctor (before dtor).
replace(
    "src/dxvk/dxvk_device.cpp",
    "  DxvkDevice::~DxvkDevice() {",
    """  static std::string hpPipeCachePath() {
    const char* dir = std::getenv("DXVK_STATE_CACHE_PATH");
    if (dir && *dir) return std::string(dir) + "/vk_pipeline.cache";
    const char* u = hp_userdir();
    if (u && *u) return std::string(u) + "/dxvk321_cache/vk_pipeline.cache";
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
      Logger::info(str::format("DXVK-321: VkPipelineCache loaded (", blob.size() / 1024,
        " KiB) path=", p, " file_len=", fileLen, " reason=", reason,
        " errno=", loadErrno, loadErrno ? std::strerror(loadErrno) : ""));
      return cache;
    }
    Logger::warn(str::format("DXVK-321: VkPipelineCache create failed vr=", int(vr),
      " path=", p, " file_len=", fileLen, " blob_len=", blob.size(), " reason=", reason));
    if (!blob.empty()) {
      ci.initialDataSize = 0;
      ci.pInitialData = nullptr;
      cache = VK_NULL_HANDLE;
      vr = vkd->vkCreatePipelineCache(vkd->device(), &ci, nullptr, &cache);
      if (vr == VK_SUCCESS) {
        Logger::warn(str::format("DXVK-321: VkPipelineCache loaded (0 KiB) path=", p,
          " reason=rejected_saved_blob"));
        return cache;
      }
      Logger::warn(str::format("DXVK-321: VkPipelineCache empty retry failed vr=", int(vr), " path=", p));
    }
    return VK_NULL_HANDLE;
  }

  void DxvkDevice::saveHpPipelineCache() {
    if (!m_hpPipeCache) {
      Logger::warn("DXVK-321: VkPipelineCache save skipped reason=no_cache_handle");
      return;
    }
    std::string p = hpPipeCachePath();
    if (p.empty()) {
      Logger::warn("DXVK-321: VkPipelineCache save skipped reason=no_path");
      return;
    }
    size_t sz = 0;
    VkResult vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_hpPipeCache, &sz, nullptr);
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("DXVK-321: VkPipelineCache save failed stage=getdata_size vr=", int(vr),
        " sz=", sz, " path=", p));
      return;
    }
    std::vector<char> blob(sz);
    vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_hpPipeCache, &sz, blob.data());
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("DXVK-321: VkPipelineCache save failed stage=getdata vr=", int(vr),
        " sz=", sz, " path=", p));
      return;
    }
    std::string tmp = p + ".tmp";
    errno = 0;
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
      int e = errno;
      Logger::warn(str::format("DXVK-321: VkPipelineCache save failed stage=fopen path=", tmp,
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
      Logger::warn(str::format("DXVK-321: VkPipelineCache save failed stage=", stage,
        " path=", tmp, " errno=", saveErrno, " ", std::strerror(saveErrno)));
      return;
    }
    if (std::rename(tmp.c_str(), p.c_str()) != 0) {
      int e = errno;
      std::remove(tmp.c_str());
      Logger::warn(str::format("DXVK-321: VkPipelineCache save failed stage=rename path=", p,
        " errno=", e, " ", std::strerror(e)));
      return;
    }
    std::string dir = p.substr(0, p.find_last_of('/'));
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
    Logger::info(str::format("DXVK-321: VkPipelineCache saved (", sz / 1024, " KiB) path=", p));
  }

  DxvkDevice::~DxvkDevice() {""",
)
replace(
    "src/dxvk/dxvk_device.cpp",
    "    m_objects.pipelineManager().stopWorkerThreads();\n  }",
    """    m_objects.pipelineManager().stopWorkerThreads();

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
# Wire every vkCreate*Pipelines call site to the persistent cache.
# Counts are exact for v3.2.1; a future upstream change fails loudly
# here instead of silently leaving a site uncached.
replace_all(
    "src/dxvk/dxvk_graphics.cpp",
    "vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateGraphicsPipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    expected=2,
)
replace_all(
    "src/dxvk/dxvk_graphics.cpp",
    "vk->vkCreateGraphicsPipelines(vk->device(),\n      VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline);",
    "vk->vkCreateGraphicsPipelines(vk->device(),\n      m_device->hpPipelineCache(), 1, &info, nullptr, &m_pipeline);",
    expected=2,
)
replace_all(
    "src/dxvk/dxvk_shader.cpp",
    "vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateGraphicsPipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    expected=2,
)
replace_all(
    "src/dxvk/dxvk_shader.cpp",
    "vk->vkCreateComputePipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateComputePipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    expected=1,
)
replace_all(
    "src/dxvk/dxvk_compute.cpp",
    "vk->vkCreateComputePipelines(vk->device(),\n          VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateComputePipelines(vk->device(),\n          m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    expected=1,
)
replace_all(
    "src/dxvk/dxvk_device.cpp",
    "m_vkd->vkCreateComputePipelines(m_vkd->device(),\n      VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);",
    "m_vkd->vkCreateComputePipelines(m_vkd->device(),\n      m_hpPipeCache, 1, &pipelineInfo, nullptr, &pipeline);",
    expected=1,
)
replace_all(
    "src/dxvk/dxvk_device.cpp",
    "m_vkd->vkCreateGraphicsPipelines(m_vkd->device(),\n      VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);",
    "m_vkd->vkCreateGraphicsPipelines(m_vkd->device(),\n      m_hpPipeCache, 1, &pipelineInfo, nullptr, &pipeline);",
    expected=1,
)


# 14. kfail470 Kraid guard (6.0.4, owner-mandated): PanVK
# FristOneRR's Kraid shader compiler panics compiling a fragment
# shader with a VK_FORMAT_B10G11R11_UFLOAT_PACK32 color attachment
# (owner log: fs.55f71f17a25975ca39e75dfbfc7c9d8c, error -13,
# "Kraid off for this process"). When HP_R11G11B10_RGBA16F=1 --
# set by android_main only for Mali + effective FristOneRR +
# DXVK 3.2.1, kill-switch =0 -- remap
# DXGI_FORMAT_R11G11B10_FLOAT to VK_FORMAT_R16G16B16A16_SFLOAT in
# DXGIVkFormatTable's constructor, the same RemapColorFormat
# mechanism upstream uses for A8_UNORM -> R8_UNORM right above the
# anchor. Alpha swizzle ONE preserves R11G11B10's implicit alpha=1
# on sampled reads. FormatRaw moves R32_UINT ->
# R16G16B16A16_UINT so raw/UAV-clear views stay texel-size
# compatible with the 8-byte image (an R32_UINT view of an
# RGBA16F image is invalid Vulkan); zero and float UAV clears
# stay exact, a non-zero ClearUnorderedAccessViewUint bit-pattern
# clear is the one imperfect case. GetPackedFormatInfo still
# reports the packed 4-byte format, so CPU-side layouts (initial
# data, UpdateSubresource staging, Map readback, typed-buffer and
# vertex-attribute elements) keep the packed 4 B/texel the game
# supplied. Upstream assumes packed texel size == image texel
# size (true for its own A8->R8 remap), so the 4->8 B/texel remap
# needs the companion patches below (review fix, same step):
# formatsAreBufferCopyCompatible must reject the B10G11R11 <->
# RGBA16F pair or upload/readback take the hardware copy path and
# read/write 8 B/texel against 4 B/texel staging buffers
# (corruption/overrun); rejecting it routes them through the
# framebuffer/compute conversion paths. Typed-buffer SRV/UAV
# views and vertex attributes must likewise use the packed
# format when its element size differs from the remapped color
# format, or their offsets/sizes double. Cost, accepted: those
# targets use 8 B/texel instead of 4 (2x memory/bandwidth).
# Gate off (rc17, 2.6.9, non-Mali) = upstream mapping untouched;
# the companion patches are inert then (packed == color format
# element size everywhere upstream remaps).
replace(
    "src/dxgi/dxgi_format.cpp",
    '#include "dxgi_format.h"\n\n#include <array>',
    '#include "dxgi_format.h"\n\n#include <array>\n#include <cstdlib>',
)
replace(
    "src/dxgi/dxgi_format.cpp",
    """    if (!CheckImageFormatSupport(device, VK_FORMAT_A8_UNORM_KHR,
          VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
          VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT |
          VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
      Logger::info("DXGI: VK_FORMAT_A8_UNORM_KHR -> VK_FORMAT_R8_UNORM");
      RemapColorFormat(DXGI_FORMAT_A8_UNORM, VK_FORMAT_R8_UNORM, {
          VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
          VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R });
    }
  }""",
    """    if (!CheckImageFormatSupport(device, VK_FORMAT_A8_UNORM_KHR,
          VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
          VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT |
          VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
      Logger::info("DXGI: VK_FORMAT_A8_UNORM_KHR -> VK_FORMAT_R8_UNORM");
      RemapColorFormat(DXGI_FORMAT_A8_UNORM, VK_FORMAT_R8_UNORM, {
          VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
          VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R });
    }

    // HP kfail470 Kraid guard (see prepare_321.py step 14): env
    // gate set by the host only for Mali + FristOneRR + 3.2.1.
    {
      const char* hpR11 = std::getenv("HP_R11G11B10_RGBA16F");
      if (hpR11 && hpR11[0] && hpR11[0] != '0') {
        Logger::info("DXGI: DXGI_FORMAT_R11G11B10_FLOAT -> VK_FORMAT_R16G16B16A16_SFLOAT (HP_R11G11B10_RGBA16F, Kraid guard)");
        RemapColorFormat(DXGI_FORMAT_R11G11B10_FLOAT,
          VK_FORMAT_R16G16B16A16_SFLOAT, {
            VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
            VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_ONE });
        m_dxgiFormats[uint32_t(DXGI_FORMAT_R11G11B10_FLOAT)].FormatRaw =
          VK_FORMAT_R16G16B16A16_UINT;
      }
    }
  }""",
)
# 14b. Buffer<->image copies across the remap must convert, not
# hardware-copy (see step 14 comment). Narrow pair check: every
# other format pair keeps upstream behaviour exactly.
replace(
    "src/dxvk/dxvk_context.cpp",
    """    // Depth-stencil data is packed differently in client APIs than what
    // we can do in Vulkan, and these formats cannot be reinterpreted.
    auto imageFormatInfo = lookupFormatInfo(imageFormat);
    auto bufferFormatInfo = lookupFormatInfo(bufferFormat);

    return !((imageFormatInfo->aspectMask | bufferFormatInfo->aspectMask) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));""",
    """    // Depth-stencil data is packed differently in client APIs than what
    // we can do in Vulkan, and these formats cannot be reinterpreted.
    auto imageFormatInfo = lookupFormatInfo(imageFormat);
    auto bufferFormatInfo = lookupFormatInfo(bufferFormat);

    // HP kfail470 guard (prepare_321.py step 14): when the host
    // remaps R11G11B10_FLOAT images to RGBA16F, the packed buffer
    // format stays B10G11R11 (4 B/texel vs 8 B/texel image), so a
    // hardware buffer copy would read/write twice the staging
    // size. Force the framebuffer/compute conversion paths for
    // exactly this pair; inert when the remap gate is off.
    if ((imageFormat == VK_FORMAT_R16G16B16A16_SFLOAT
        && bufferFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32)
      || (imageFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32
        && bufferFormat == VK_FORMAT_R16G16B16A16_SFLOAT))
      return false;

    return !((imageFormatInfo->aspectMask | bufferFormatInfo->aspectMask) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));""",
)
# 14c. Typed-buffer SRV/UAV views and vertex attributes keep the
# packed element layout when the color format was remapped to a
# different texel size (step 14 comment). Generic size check:
# upstream remaps (A8->R8) keep the same element size, so this
# only fires for the R11G11B10 -> RGBA16F guard.
for _rel, _first, _num in (
    ("src/d3d11/d3d11_view_srv.cpp", "bufInfo.FirstElement", "bufInfo.NumElements"),
    ("src/d3d11/d3d11_view_uav.cpp", "pDesc->Buffer.FirstElement", "pDesc->Buffer.NumElements"),
):
    replace(
        _rel,
        """        viewInfo.format = pDevice->LookupFormat(pDesc->Format, DXGI_VK_FORMAT_MODE_COLOR).Format;
        
        const DxvkFormatInfo* formatInfo = lookupFormatInfo(viewInfo.format);
        viewInfo.offset = formatInfo->elementSize * %s;
        viewInfo.size = formatInfo->elementSize * %s;""" % (_first, _num),
        """        viewInfo.format = pDevice->LookupFormat(pDesc->Format, DXGI_VK_FORMAT_MODE_COLOR).Format;

        // HP kfail470 guard (prepare_321.py step 14): buffer
        // elements keep the packed layout the game allocated;
        // if the color format was remapped to another texel
        // size (R11G11B10 -> RGBA16F), view the buffer packed.
        VkFormat hpPackedFormat = pDevice->LookupPackedFormat(pDesc->Format, DXGI_VK_FORMAT_MODE_COLOR).Format;
        if (hpPackedFormat && hpPackedFormat != viewInfo.format
         && lookupFormatInfo(hpPackedFormat)->elementSize
              != lookupFormatInfo(viewInfo.format)->elementSize)
          viewInfo.format = hpPackedFormat;

        const DxvkFormatInfo* formatInfo = lookupFormatInfo(viewInfo.format);
        viewInfo.offset = formatInfo->elementSize * %s;
        viewInfo.size = formatInfo->elementSize * %s;""" % (_first, _num),
    )
replace(
    "src/d3d11/d3d11_device.cpp",
    """        attrib.format   = LookupFormat(pInputElementDescs[i].Format, DXGI_VK_FORMAT_MODE_COLOR).Format;
        attrib.offset   = pInputElementDescs[i].AlignedByteOffset;""",
    """        attrib.format   = LookupFormat(pInputElementDescs[i].Format, DXGI_VK_FORMAT_MODE_COLOR).Format;

        // HP kfail470 guard (prepare_321.py step 14): vertex
        // elements keep the packed layout in the game's buffer;
        // if the color format was remapped to another texel
        // size (R11G11B10 -> RGBA16F), read them packed.
        VkFormat hpPackedFormat = LookupPackedFormat(pInputElementDescs[i].Format, DXGI_VK_FORMAT_MODE_COLOR).Format;
        if (hpPackedFormat && hpPackedFormat != attrib.format
         && lookupFormatInfo(hpPackedFormat)->elementSize
              != lookupFormatInfo(attrib.format)->elementSize)
          attrib.format = hpPackedFormat;

        attrib.offset   = pInputElementDescs[i].AlignedByteOffset;""",
)

# 15. Qualcomm proprietary driver SignedZeroInfNanPreserve guard
# (grey-video hypothesis, 2026-12-19; NOT yet proven on the
# reporting Snapdragon 8 Elite / Adreno 830 phone -- no log
# from it yet). Known bug documented in prepare.py (1.9.2,
# Adreno 830 driver 512.800.72): a fragment shader declaring
# the SignedZeroInfNanPreserve execution mode reads
# gl_FragCoord as (0,0), so full-screen passes deriving UVs
# from SV_Position collapse to one texel (uniform colour;
# grey on the video screen is consistent with that). 1.9.2 /
# 1.10.3 / panDXVK default d3d11.floatControls off on that
# driver and 2.7.1 / 2.7.0 / 2.6.2 get floatControls=False in
# dxvk.conf, but 3.2.1 has no such key: upstream sets
# SupportsSzInfNanPreserve16/32/64 straight from the Vulkan
# 1.2 properties, so the mode reaches SPIR-V even on the
# Qualcomm proprietary driver -- which is the Auto driver on
# Adreno 8xx (vk_driver.cpp isTurnipAutoGpu only routes 6xx
# and Vulkan<1.3 7xx to Turnip). Withhold only those three
# flags there; every other driver (Mali/PanVK, Turnip, ...)
# is unchanged, and dxvk_shader_ir.cpp only enables
# floatControls2 when the SzInfNanPreserve32 flag is set, so
# that path closes too. The anchor is exact: if upstream
# moves/renames this block the build fails loudly instead of
# silently losing the guard.
replace(
    "src/dxvk/dxvk_device.cpp",
    """    // Set up float control feature flags
    if (m_properties.vk12.shaderSignedZeroInfNanPreserveFloat16)
      m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsSzInfNanPreserve16);
    if (m_properties.vk12.shaderSignedZeroInfNanPreserveFloat32)
      m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsSzInfNanPreserve32);
    if (m_properties.vk12.shaderSignedZeroInfNanPreserveFloat64)
      m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsSzInfNanPreserve64);""",
    """    // Set up float control feature flags
    // HP guard (prepare_321.py step 15): never advertise
    // SignedZeroInfNanPreserve to the Qualcomm proprietary
    // driver -- on Adreno 830 it makes fragment shaders read
    // gl_FragCoord as (0,0), collapsing full-screen passes
    // (SV_Position-derived UVs) to a single texel. See
    // prepare.py for the original 1.9.2 floatControls guard.
    if (!m_adapter->matchesDriver(VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR)) {
      if (m_properties.vk12.shaderSignedZeroInfNanPreserveFloat16)
        m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsSzInfNanPreserve16);
      if (m_properties.vk12.shaderSignedZeroInfNanPreserveFloat32)
        m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsSzInfNanPreserve32);
      if (m_properties.vk12.shaderSignedZeroInfNanPreserveFloat64)
        m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsSzInfNanPreserve64);
    }""",
)

# 16. HP hot-first shader compilation (owner-authorized 2026-12-20,
# "entao mexa ue"; AOT variant experiment, DXVK 3.2.1 ONLY -- the
# other 13 backends keep upstream scheduling untouched).
#
# How 3.2.1 actually compiles (verified on the 3.1.1 tree, whose
# prepare anchors match this tree 40/40; startWorkers text also
# matches the upstream priority commit): there is no state-cache
# entry list to reorder. DxvkPipelineWorkers has three FIFO buckets
# (High/Normal/Low). registerShader() -- called when the game
# creates a D3D shader -- queues the shader library at Normal;
# BindShader promotes a still-uncompiled shader via
# requestCompileShader() at High; the optimized graphics pipeline
# variant queues at Low. With numCompilerThreads=3 the tier formula
# yields 1 Low-capable worker (drains High+Normal+Low) and 2
# High-only workers, so bulk Normal work effectively compiles on ONE
# thread while two workers idle unless binds promote work to High.
# With GPL off (our conf), the library job is the dxbc-spirv IR
# compile + layout; the Vulkan base pipeline is still created
# synchronously on first draw -- this patch does not change that.
#
# Hot-first: record shaders bound while still uncompiled (stable
# debugName = stage + shader hash; BindShader only calls
# requestCompileShader while needsCompile() is true, so this is a
# compile-miss signal, not every first bind -- shaders that finished
# compiling before their first bind, and compute shaders, whose
# bind path never calls requestCompileShader, are never recorded)
# in $DXVK_STATE_CACHE_PATH/hp_hotfirst.txt (dxvk321_cache/,
# append-only, deduped on load, capped at 16384 entries). On the
# next boot, registerShader() queues the first 1024 recorded
# shaders at High (all 3 workers); everything else stays Normal
# (upstream). Reviewer fix 2026-12-20: unrecorded shaders must NOT
# be demoted to Low -- the signal is incomplete (see above), so
# demotion would punish hot-but-already-compiled and compute
# shaders, and would make the very first (recording) session
# all-Low, strictly worse ordered than upstream. High alone still
# jumps the Normal bulk. Within the High bucket the order is
# still shader-creation order (fine-grained rank ordering of the
# bucket is a possible step 2 if the log shows it matters).
# Gate: HP_DXVK_HOTFIRST=1 exactly; unset/anything else = upstream
# scheduling (registerShader Normal, no file read or written; only
# a lock + hash lookup per register/request remains). The host
# sets =1 by default only in the
# AOT variant tree, with =0 as kill-switch. No cache format change:
# deleting hp_hotfirst.txt just resets the ranking.
#
# 17. Master catalog + phase metadata (owner-authorized 2026-12-20,
# "Faca"; extends step 16 in the same inserted helper, same three
# anchors -- no new anchor surface):
#  - hp_hotfirst_master.txt next to the local file (installed by
#    the launcher from a bundled asset or a user-dropped update,
#    strictly validated there: magic, catalog_version, count,
#    SHA-256, entry shape; see HotFirstCatalog.java). Here it is
#    re-checked structurally (magic first line, caps, phase token)
#    and ignored whole on any problem: local-only fallback.
#  - Merge rule: the LOCAL recording has absolute priority. The
#    1024 High slots go to local ranks first; master entries not
#    in the local file only fill the remaining slots, ordered by
#    curated phase (gameplay 'g', then untagged, then menu 'm'),
#    file order inside a phase. A new install (no local file)
#    therefore starts with the catalog's gameplay shaders High;
#    an established user is never reordered by a catalog update.
#  - Recording now appends "<name> <elapsed_sec>" (seconds since
#    hot-first load, ~device creation, before logos). Elapsed is
#    metadata ONLY: it does not change any priority. There is no
#    reliable menu-vs-gameplay signal in this codebase (presents
#    flow in both; hp_wave3.h documents this, MF activity only
#    proves cutscene video), and time-since-boot is a weak proxy
#    (menu dwell varies, fast save-load puts gameplay early), so
#    demoting early-recorded shaders could punish real gameplay.
#    The elapsed field exists so a master catalog can be curated
#    into g/m phases at generation time (make_hotfirst_master.py)
#    from a known session, which is where phase is actually known.
#  - Pausing background compilation in heavy scenes is NOT
#    implemented: DxvkPipelineWorkers exposes no pause API (only
#    stopWorkers, which discards queued work), there is no
#    host->DXVK runtime channel (env is read before dlopen; no
#    exported control symbol), and starving compilation trades
#    present stutter for worse compile-miss stalls later (the
#    wave2 demotion lesson). Workers already run at Lowest
#    priority with numCompilerThreads capped by the host.
replace(
    "src/dxvk/dxvk_pipemanager.cpp",
    '#include <optional>\n\n#include "dxvk_device.h"\n#include "dxvk_pipemanager.h"\n\nnamespace dxvk {',
    '#include <optional>\n'
    '#include <chrono>\n'
    '#include <cstdio>\n'
    '#include <cstdlib>\n'
    '#include <string>\n'
    '#include <unordered_map>\n'
    '#include <unordered_set>\n'
    '#include <utility>\n'
    '#include <vector>\n'
    '\n'
    '#include "dxvk_device.h"\n'
    '#include "dxvk_pipemanager.h"\n'
    '\n'
    'namespace dxvk {\n'
    '\n'
    '  // HP hot-first (prepare_321.py steps 16+17): compile-miss order\n'
    '  // of shaders from previous sessions decides the compile bucket\n'
    '  // at registerShader time. HP_DXVK_HOTFIRST=1 enables; any other\n'
    '  // value keeps upstream scheduling and touches no file. The local\n'
    '  // recording (hp_hotfirst.txt) has absolute priority for the 1024\n'
    '  // High slots; the optional master catalog\n'
    '  // (hp_hotfirst_master.txt, installed/validated by the launcher)\n'
    '  // only fills remaining slots, gameplay-tagged entries first, so\n'
    '  // a new install starts mapped without ever reordering a user\n'
    '  // who already has a recording. Recorded lines carry elapsed\n'
    '  // seconds as metadata for catalog curation; elapsed never\n'
    '  // changes priority (no reliable menu signal exists -- see the\n'
    '  // prepare script comment).\n'
    '  namespace {\n'
    '    struct HpHotFirst {\n'
    '      dxvk::mutex lock;\n'
    '      bool loaded = false;\n'
    '      bool enabled = false;\n'
    '      std::string path;\n'
    '      std::unordered_map<std::string, uint32_t> rank;\n'
    '      std::unordered_set<std::string> masterHigh;\n'
    '      std::unordered_set<std::string> sessionSeen;\n'
    '      uint32_t recorded = 0;\n'
    '      std::chrono::steady_clock::time_point loadTime;\n'
    '    };\n'
    '\n'
    '    HpHotFirst& hpHotFirst() {\n'
    '      static HpHotFirst state;\n'
    '      return state;\n'
    '    }\n'
    '\n'
    '    bool hpHotFirstNameOk(const std::string& name) {\n'
    '      return !name.empty() && name.size() < 200u\n'
    '        && name.find_first_of(" \\t\\r\\n") == std::string::npos;\n'
    '    }\n'
    '\n'
    '    std::string hpHotFirstTrim(std::string v) {\n'
    '      while (!v.empty() && (v.back() == \'\\n\' || v.back() == \'\\r\'\n'
    '          || v.back() == \' \' || v.back() == \'\\t\'))\n'
    '        v.pop_back();\n'
    '      size_t b = v.find_first_not_of(" \\t");\n'
    '      return b == std::string::npos ? std::string() : v.substr(b);\n'
    '    }\n'
    '\n'
    '    // "name rest" -> name + rest (rest may be empty).\n'
    '    void hpHotFirstSplit(const std::string& line,\n'
    '        std::string& name, std::string& rest) {\n'
    '      size_t sp = line.find_first_of(" \\t");\n'
    '      if (sp == std::string::npos) {\n'
    '        name = line;\n'
    '        rest.clear();\n'
    '      } else {\n'
    '        name = line.substr(0, sp);\n'
    '        rest = hpHotFirstTrim(line.substr(sp + 1));\n'
    '      }\n'
    '    }\n'
    '\n'
    '    // Master catalog: structurally re-checked here (the launcher\n'
    '    // already validated magic/version/count/SHA-256/entry shape\n'
    '    // before installing). Any problem ignores the whole catalog;\n'
    '    // the local recording alone decides, exactly as before.\n'
    '    void hpHotFirstLoadMasterLocked(HpHotFirst& s,\n'
    '        const std::string& dir) {\n'
    '      std::string mpath = dir + "/hp_hotfirst_master.txt";\n'
    '      FILE* f = std::fopen(mpath.c_str(), "rb");\n'
    '      if (!f)\n'
    '        return;\n'
    '      std::vector<std::pair<std::string, char>> entries;\n'
    '      std::unordered_set<std::string> seen;\n'
    '      long version = -1;\n'
    '      bool ok = true;\n'
    '      bool first = true;\n'
    '      char buf[256];\n'
    '      while (ok && std::fgets(buf, sizeof(buf), f)) {\n'
    '        std::string line = hpHotFirstTrim(std::string(buf));\n'
    '        if (first) {\n'
    '          first = false;\n'
    '          ok = line == "# hp-hotfirst-master v1";\n'
    '          continue;\n'
    '        }\n'
    '        if (line.empty()) {\n'
    '          ok = false;\n'
    '        } else if (line[0] == \'#\') {\n'
    '          const std::string key = "# catalog_version: ";\n'
    '          if (!entries.empty())\n'
    '            ok = false;\n'
    '          else if (line.compare(0, key.size(), key) == 0)\n'
    '            version = std::strtol(\n'
    '              line.c_str() + key.size(), nullptr, 10);\n'
    '        } else {\n'
    '          std::string name, rest;\n'
    '          hpHotFirstSplit(line, name, rest);\n'
    '          char phase = 0;\n'
    '          if (rest == "g" || rest == "m")\n'
    '            phase = rest[0];\n'
    '          else if (!rest.empty())\n'
    '            ok = false;\n'
    '          if (ok && (!hpHotFirstNameOk(name)\n'
    '              || entries.size() >= 16384u\n'
    '              || !seen.insert(name).second))\n'
    '            ok = false;\n'
    '          if (ok)\n'
    '            entries.emplace_back(name, phase);\n'
    '        }\n'
    '      }\n'
    '      std::fclose(f);\n'
    '      if (!ok || first || version < 0) {\n'
    '        Logger::warn(str::format(\n'
    '          "DXVK-321 hot-first: master catalog ignored "\n'
    '          "(invalid format), path=", mpath));\n'
    '        return;\n'
    '      }\n'
    '      // Local priority is absolute: master entries only fill the\n'
    '      // High slots the local recording does not already use,\n'
    '      // gameplay-tagged first, then untagged, then menu-tagged.\n'
    '      uint32_t localHigh = s.rank.size() < 1024u\n'
    '        ? uint32_t(s.rank.size()) : 1024u;\n'
    '      uint32_t remaining = 1024u - localHigh;\n'
    '      uint32_t granted = 0;\n'
    '      const char phases[3] = { \'g\', 0, \'m\' };\n'
    '      for (char phase : phases) {\n'
    '        for (const auto& e : entries) {\n'
    '          if (!remaining)\n'
    '            break;\n'
    '          if (e.second == phase && !s.rank.count(e.first)) {\n'
    '            s.masterHigh.insert(e.first);\n'
    '            remaining -= 1;\n'
    '            granted += 1;\n'
    '          }\n'
    '        }\n'
    '      }\n'
    '      Logger::info(str::format(\n'
    '        "DXVK-321 hot-first: master catalog v", version,\n'
    '        ", ", entries.size(), " entries, ", granted,\n'
    '        " granted High slot(s) after local priority (local=",\n'
    '        s.rank.size(), ")"));\n'
    '    }\n'
    '\n'
    '    void hpHotFirstLoadLocked(HpHotFirst& s) {\n'
    '      if (s.loaded)\n'
    '        return;\n'
    '      s.loaded = true;\n'
    '      s.loadTime = std::chrono::steady_clock::now();\n'
    '      const char* env = std::getenv("HP_DXVK_HOTFIRST");\n'
    '      s.enabled = env && env[0] == \'1\' && env[1] == \'\\0\';\n'
    '      if (!s.enabled)\n'
    '        return;\n'
    '      const char* dir = std::getenv("DXVK_STATE_CACHE_PATH");\n'
    '      if (!dir || !*dir) {\n'
    '        s.enabled = false;\n'
    '        return;\n'
    '      }\n'
    '      s.path = std::string(dir) + "/hp_hotfirst.txt";\n'
    '      if (FILE* f = std::fopen(s.path.c_str(), "rb")) {\n'
    '        char line[256];\n'
    '        while (std::fgets(line, sizeof(line), f)) {\n'
    '          // "<name>" (old) or "<name> <elapsed_sec>" (metadata\n'
    '          // for catalog curation; never affects priority).\n'
    '          std::string name, rest;\n'
    '          hpHotFirstSplit(\n'
    '            hpHotFirstTrim(std::string(line)), name, rest);\n'
    '          if (hpHotFirstNameOk(name) && s.rank.size() < 16384u\n'
    '              && !s.rank.count(name))\n'
    '            s.rank.emplace(name, uint32_t(s.rank.size()));\n'
    '        }\n'
    '        std::fclose(f);\n'
    '      }\n'
    '      hpHotFirstLoadMasterLocked(s, std::string(dir));\n'
    '      Logger::info(str::format("DXVK-321 hot-first: enabled, ",\n'
    '        s.rank.size(), " recorded shader(s), ",\n'
    '        s.masterHigh.size(), " master High, path=", s.path));\n'
    '    }\n'
    '\n'
    '    DxvkPipelinePriority hpHotFirstPriority(const std::string& name) {\n'
    '      HpHotFirst& s = hpHotFirst();\n'
    '      std::lock_guard<dxvk::mutex> lk(s.lock);\n'
    '      hpHotFirstLoadLocked(s);\n'
    '      if (!s.enabled || !hpHotFirstNameOk(name))\n'
    '        return DxvkPipelinePriority::Normal;\n'
    '      auto it = s.rank.find(name);\n'
    '      if (it != s.rank.end())\n'
    '        return it->second < 1024u\n'
    '          ? DxvkPipelinePriority::High\n'
    '          : DxvkPipelinePriority::Normal;\n'
    '      if (s.masterHigh.count(name))\n'
    '        return DxvkPipelinePriority::High;\n'
    '      return DxvkPipelinePriority::Normal; // unrecorded: upstream, never demoted (incomplete signal)\n'
    '    }\n'
    '\n'
    '    void hpHotFirstRecord(const std::string& name) {\n'
    '      if (!hpHotFirstNameOk(name))\n'
    '        return;\n'
    '      HpHotFirst& s = hpHotFirst();\n'
    '      std::lock_guard<dxvk::mutex> lk(s.lock);\n'
    '      hpHotFirstLoadLocked(s);\n'
    '      if (!s.enabled || s.rank.count(name)\n'
    '          || !s.sessionSeen.insert(name).second)\n'
    '        return;\n'
    '      if (s.rank.size() >= 16384u)\n'
    '        return;\n'
    '      // Append-only, one line per shader, closed per record:\n'
    '      // at most once per shader per session, survives a kill.\n'
    '      // Elapsed seconds since load is curation metadata only.\n'
    '      long long elapsed = std::chrono::duration_cast<\n'
    '        std::chrono::seconds>(\n'
    '          std::chrono::steady_clock::now() - s.loadTime).count();\n'
    '      if (elapsed < 0)\n'
    '        elapsed = 0;\n'
    '      if (elapsed > 86400)\n'
    '        elapsed = 86400;\n'
    '      std::string line = name + " "\n'
    '        + std::to_string(elapsed) + "\\n";\n'
    '      if (FILE* f = std::fopen(s.path.c_str(), "ab")) {\n'
    '        std::fwrite(line.data(), 1, line.size(), f);\n'
    '        std::fclose(f);\n'
    '        s.rank.emplace(name, uint32_t(s.rank.size()));\n'
    '        s.recorded += 1;\n'
    '        if (s.recorded == 1u || (s.recorded % 256u) == 0u)\n'
    '          Logger::info(str::format("DXVK-321 hot-first: recorded ",\n'
    '            s.recorded, " new shader(s) this session, total=",\n'
    '            s.rank.size()));\n'
    '      }\n'
    '    }\n'
    '  }\n',
)
replace(
    "src/dxvk/dxvk_pipemanager.cpp",
    """    auto library = createShaderPipelineLibrary(key);
    m_workers.compilePipelineLibrary(library, DxvkPipelinePriority::Normal);""",
    """    auto library = createShaderPipelineLibrary(key);
    // HP hot-first (step 16): bucket from previous sessions'
    // first-bind order; Normal (upstream) when the gate is off.
    m_workers.compilePipelineLibrary(library,
      hpHotFirstPriority(shader->debugName()));""",
)
replace(
    "src/dxvk/dxvk_pipemanager.cpp",
    """  void DxvkPipelineManager::requestCompileShader(
    const Rc<DxvkShader>&         shader) {
    // Notify immediately so that this only gets called""",
    """  void DxvkPipelineManager::requestCompileShader(
    const Rc<DxvkShader>&         shader) {
    // HP hot-first (step 16): first bind needing compile is the
    // usage signal recorded for the next boot. No-op when off.
    hpHotFirstRecord(shader->debugName());

    // Notify immediately so that this only gets called""",
)

# 18. UAV swizzle warn-once (owner-authorized 2026-12-20): the
# "UAV format N has non-identity swizzle" warning in
# d3d11_view_uav.cpp fired 1,632x in one 6-minute session (format 26
# = R11G11B10_FLOAT, the kfail470 format; duplicated lines were
# 3,264 of 5,205 log lines), drowning real diagnostics and costing
# log IO on the render path. Warn once per DXGI format instead:
# atomic bitmask for format < 64 (format 26 covered); format >= 64
# keeps the exact upstream behavior (warn every time -- safe, no
# out-of-range shift, and those formats are not the spam source).
# Kill-switch HP_DXVK_UAV_WARN_ONCE=0 restores upstream exactly
# (env read once, cached; any other value/unset = warn-once on).
# Only the warning is gated: view creation, swizzle handling and
# every other behavior are untouched. DXVK 3.2.1 only; the other
# 13 backends keep their own prepare scripts unchanged.
HP_UAV_HELPER = """  // HP UAV warn-once (prepare_321.py step 18): true = warn now.
  // Once per DXGI format < 64; >= 64 always warns (upstream).
  // HP_DXVK_UAV_WARN_ONCE=0 restores upstream warn-every-time.
  static bool hpUavWarnOnce(uint32_t format) {
    static std::atomic<uint64_t> seen{0};
    static std::atomic<int> gate{-1};
    int g = gate.load(std::memory_order_relaxed);
    if (g < 0) {
      const char* env = std::getenv("HP_DXVK_UAV_WARN_ONCE");
      g = (env && env[0] == '0' && env[1] == '\\0') ? 0 : 1;
      gate.store(g, std::memory_order_relaxed);
    }
    if (!g || format >= 64)
      return true;
    uint64_t bit = uint64_t(1) << format;
    uint64_t prev = seen.fetch_or(bit, std::memory_order_relaxed);
    return !(prev & bit);
  }

"""
replace(
    "src/d3d11/d3d11_view_uav.cpp",
    '#include "d3d11_view_uav.h"\n',
    '#include "d3d11_view_uav.h"\n'
    '\n'
    '// HP UAV warn-once (prepare_321.py step 18)\n'
    '#include <atomic>\n'
    '#include <cstdint>\n'
    '#include <cstdlib>\n',
)
replace(
    "src/d3d11/d3d11_view_uav.cpp",
    "namespace dxvk {\n",
    "namespace dxvk {\n\n" + HP_UAV_HELPER,
)
HP_UAV_OLD_WARN = """      if (!util::isIdentityMapping(formatInfo.Swizzle))
        Logger::warn(str::format("UAV format ", pDesc->Format, " has non-identity swizzle, but UAV swizzles are not supported"));"""
HP_UAV_NEW_WARN = """      if (!util::isIdentityMapping(formatInfo.Swizzle)
          && hpUavWarnOnce(uint32_t(pDesc->Format)))
        Logger::warn(str::format("UAV format ", pDesc->Format, " has non-identity swizzle, but UAV swizzles are not supported"));"""
replace(
    "src/d3d11/d3d11_view_uav.cpp",
    HP_UAV_OLD_WARN,
    HP_UAV_NEW_WARN,
)

# 19. Opt-in read-only acquire/present latency probe in dxvk_presenter.cpp
# (HP_DXVK_PRESENT_PROBE=1, default OFF). Logs avg/max ms over 150 presents
# via Logger::info (hp_dxvk_log) without touching swapchain, HP_SWAPCHAIN_MAX3,
# ResizeBuffers, resolution, or present mode.
HP_PRES_PROBE_HELPER = """  namespace {
    struct HpPresProbeStat {
      std::atomic<uint64_t> n{0};
      std::atomic<uint64_t> sumUs{0};
      std::atomic<uint64_t> maxUs{0};

      void add(uint64_t us) {
        n.fetch_add(1u, std::memory_order_relaxed);
        sumUs.fetch_add(us, std::memory_order_relaxed);
        uint64_t prev = maxUs.load(std::memory_order_relaxed);
        while (us > prev && !maxUs.compare_exchange_weak(
            prev, us, std::memory_order_relaxed)) {}
      }

      void take(uint64_t& outN, uint64_t& outSum, uint64_t& outMax) {
        outN = n.exchange(0u, std::memory_order_relaxed);
        outSum = sumUs.exchange(0u, std::memory_order_relaxed);
        outMax = maxUs.exchange(0u, std::memory_order_relaxed);
      }
    };

    struct HpPresProbeState {
      HpPresProbeStat waitPend;
      HpPresProbeStat preWf;
      HpPresProbeStat acq;
      HpPresProbeStat acqRec;
      HpPresProbeStat qpres;
      HpPresProbeStat postWf;
      HpPresProbeStat postAcq;
      std::atomic<uint64_t> frames{0};
    };

    HpPresProbeState g_hpPresProbe;

    bool hpPresProbeEnabled() {
      static const bool on = []() {
        const char* e = std::getenv("HP_DXVK_PRESENT_PROBE");
        return e && e[0] == '1' && e[1] == '\\0';
      }();
      return on;
    }

    const char* hpPresModeName(VkPresentModeKHR mode) {
      switch (mode) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR:    return "IMMEDIATE";
        case VK_PRESENT_MODE_MAILBOX_KHR:      return "MAILBOX";
        case VK_PRESENT_MODE_FIFO_KHR:         return "FIFO";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
        default:                               return "OTHER";
      }
    }

    uint64_t hpPresProbeUsSince(std::chrono::steady_clock::time_point t0) {
      int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();
      return us > 0 ? uint64_t(us) : 0u;
    }

    void hpPresProbeMaybeLog(VkPresentModeKHR mode, size_t imageCount) {
      uint64_t f = g_hpPresProbe.frames.fetch_add(1u, std::memory_order_relaxed) + 1u;
      if (f % 150u != 0u)
        return;

      auto fmt = [](HpPresProbeStat& s, char* buf, size_t cap) {
        uint64_t n = 0, sum = 0, mx = 0;
        s.take(n, sum, mx);
        if (n == 0u) {
          std::snprintf(buf, cap, "0.00/0.00(0)");
        } else {
          double avgMs = (double(sum) / double(n)) / 1000.0;
          double maxMs = double(mx) / 1000.0;
          std::snprintf(buf, cap, "%.2f/%.2f(%llu)",
            avgMs, maxMs, (unsigned long long)n);
        }
      };

      char bWp[48], bPw[48], bAc[48], bAr[48], bQp[48], bFw[48], bFa[48];
      fmt(g_hpPresProbe.waitPend, bWp, sizeof(bWp));
      fmt(g_hpPresProbe.preWf,    bPw, sizeof(bPw));
      fmt(g_hpPresProbe.acq,      bAc, sizeof(bAc));
      fmt(g_hpPresProbe.acqRec,   bAr, sizeof(bAr));
      fmt(g_hpPresProbe.qpres,    bQp, sizeof(bQp));
      fmt(g_hpPresProbe.postWf,   bFw, sizeof(bFw));
      fmt(g_hpPresProbe.postAcq,  bFa, sizeof(bFa));

      Logger::info(str::format(
        "Presenter: [present-probe] 150f mode=", hpPresModeName(mode),
        " imgs=", imageCount,
        " wait_pend=", bWp,
        " pre_wf=", bPw,
        " acq=", bAc,
        " acq_rec=", bAr,
        " qpres=", bQp,
        " post_wf=", bFw,
        " post_acq=", bFa,
        " (avg/max ms)"));
    }
  }

"""
replace(
    "src/dxvk/dxvk_presenter.cpp",
    'extern "C" uint64_t hp_wsi_surface_gen(void);',
    '#include <atomic>\n'
    '#include <chrono>\n'
    '#include <cstdint>\n'
    '#include <cstdio>\n'
    'extern "C" uint64_t hp_wsi_surface_gen(void);',
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    "namespace dxvk {\n",
    "namespace dxvk {\n\n" + HP_PRES_PROBE_HELPER,
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """    // Don't acquire more than one image at a time
    VkResult status = VK_SUCCESS;

    m_surfaceCond.wait(lock, [this, &status] {
      status = m_device->getDeviceStatus();
      return !m_presentPending || status < 0;
    });""",
    """    // Don't acquire more than one image at a time
    VkResult status = VK_SUCCESS;
    const bool hpProbeOn = hpPresProbeEnabled();
    std::chrono::steady_clock::time_point hpWpT0;
    if (hpProbeOn)
      hpWpT0 = std::chrono::steady_clock::now();

    m_surfaceCond.wait(lock, [this, &status] {
      status = m_device->getDeviceStatus();
      return !m_presentPending || status < 0;
    });
    if (hpProbeOn)
      g_hpPresProbe.waitPend.add(hpPresProbeUsSince(hpWpT0));""",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """      waitForSwapchainFence(sync);

      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);""",
    """      std::chrono::steady_clock::time_point hpT0;
      if (hpProbeOn)
        hpT0 = std::chrono::steady_clock::now();
      waitForSwapchainFence(sync);
      if (hpProbeOn) {
        g_hpPresProbe.preWf.add(hpPresProbeUsSince(hpT0));
        hpT0 = std::chrono::steady_clock::now();
      }

      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);
      if (hpProbeOn)
        g_hpPresProbe.acq.add(hpPresProbeUsSince(hpT0));""",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """      PresenterSync sync = m_semaphores.at(m_frameIndex);

      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);""",
    """      PresenterSync sync = m_semaphores.at(m_frameIndex);
      std::chrono::steady_clock::time_point hpRecT0;
      if (hpProbeOn)
        hpRecT0 = std::chrono::steady_clock::now();

      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);
      if (hpProbeOn)
        g_hpPresProbe.acqRec.add(hpPresProbeUsSince(hpRecT0));""",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """    VkResult status = m_vkd->vkQueuePresentKHR(
      m_device->queues().graphics.queueHandle, &info);""",
    """    const bool hpProbeOn = hpPresProbeEnabled();
    std::chrono::steady_clock::time_point hpQpT0;
    if (hpProbeOn)
      hpQpT0 = std::chrono::steady_clock::now();
    VkResult status = m_vkd->vkQueuePresentKHR(
      m_device->queues().graphics.queueHandle, &info);
    if (hpProbeOn)
      g_hpPresProbe.qpres.add(hpPresProbeUsSince(hpQpT0));""",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """    if (status == VK_SUCCESS || status == VK_SUBOPTIMAL_KHR) {
      PresenterSync& nextSync = m_semaphores.at(m_frameIndex);
      waitForSwapchainFence(nextSync);

      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        nextSync.acquire, VK_NULL_HANDLE, &m_imageIndex);
    }

    // Recreate the swapchain on the next acquire, even if we get suboptimal.
    // There is no guarantee that suboptimal state is returned by both functions.
    std::lock_guard lock(m_surfaceMutex);""",
    """    if (status == VK_SUCCESS || status == VK_SUBOPTIMAL_KHR) {
      PresenterSync& nextSync = m_semaphores.at(m_frameIndex);
      std::chrono::steady_clock::time_point hpPostT0;
      if (hpProbeOn)
        hpPostT0 = std::chrono::steady_clock::now();
      waitForSwapchainFence(nextSync);
      if (hpProbeOn) {
        g_hpPresProbe.postWf.add(hpPresProbeUsSince(hpPostT0));
        hpPostT0 = std::chrono::steady_clock::now();
      }

      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        nextSync.acquire, VK_NULL_HANDLE, &m_imageIndex);
      if (hpProbeOn)
        g_hpPresProbe.postAcq.add(hpPresProbeUsSince(hpPostT0));
    }

    if (hpProbeOn)
      hpPresProbeMaybeLog(m_presentMode, m_images.size());

    // Recreate the swapchain on the next acquire, even if we get suboptimal.
    // There is no guarantee that suboptimal state is returned by both functions.
    std::lock_guard lock(m_surfaceMutex);""",
)

# Final sweep: no vkCreate*Pipelines site may still pass VK_NULL_HANDLE
# as the pipeline cache (same guard as prepare_269.py).
_unwired = []
for _cpp in sorted((dst / "src" / "dxvk").rglob("*.cpp")):
    for _ln, _line in enumerate(_cpp.read_text(errors="ignore").splitlines(), 1):
        if re.search(r"vkCreate(Graphics|Compute)Pipelines\b", _line) and "VK_NULL_HANDLE" in _line:
            _unwired.append(f"{_cpp.relative_to(dst)}:{_ln}: {_line.strip()}")
if _unwired:
    sys.exit("[dxvk-321] unwired vkCreate*Pipelines call-site(s):\n  " + "\n  ".join(_unwired))
print("[dxvk-321] pipeline-cache call-site check: all vkCreate*Pipelines wired")

sha = hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest()
(dst / "PREPARE_321_SHA256").write_text(sha + "\n")
print(f"[dxvk-321] prepared {dst} cleanly (sha={sha[:12]})")
