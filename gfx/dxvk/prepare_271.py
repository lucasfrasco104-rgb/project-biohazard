#!/usr/bin/env python3
"""Prepare official DXVK 2.7.1 (doitsujin/dxvk, tag v2.7.1, commit
c3dd74be6baec53786d4e064a572185b70347a17) for the Android arm64
DXVK-Native shared-library build (libhp_dxvk_271.so), following the
same pattern as prepare_269.py / prepare_321.py.

Usage: prepare_271.py <src third_party/dxvk-271> <dst build/dxvk-271>

2.7.1 is upstream (not the dxvk-gplall fork the 2.6.9 backend uses):
no framepacer, no gplAsyncCache/minSwapchainLatency/useEarlyDiscard/
enableAsync keys, the DXBC->SPIR-V compiler is still the in-tree
src/dxbc (no dxbc-spirv subproject yet), and there is no upstream
shader-cache env (only this project's VkPipelineCache patch, in its
own dxvk271_cache). Anchor audit vs prepare_269.py on the v2.7.1
tree: 25/33 anchors match as-is; the 8 misses are fork-vs-upstream
differences whose fixes already exist in prepare_321.py (win32-compat
Logger::warn stubs, pickImageCount, no xmmintrin shim,
determineMaxChunkSize, device ctor/header shape) and are adapted
here. Every patch below is anchored on the exact v2.7.1 tree and
fails the build if an anchor moves.

The kfail470 R11G11B10->RGBA16F remap (prepare_321.py step 14) is
deliberately NOT ported: 2.7.1 has no formatsAreBufferCopyCompatible
(the 3.2.1 companion patch anchor), so its upload/readback copy
paths would need their own audit before a 4->8 B/texel remap is
safe. android_main logs a warning when 2.7.1 runs on Mali +
FristOneRR (the Kraid panic combo); the panic class there was
non-fatal in the 6.0.4 session (Kraid off, game continued).
"""
import hashlib, pathlib, re, shutil, subprocess, sys

src = pathlib.Path(sys.argv[1]).resolve()
dst = pathlib.Path(sys.argv[2]).resolve()

if not (src / "src" / "dxvk").is_dir():
    sys.exit(f"Missing DXVK 2.7.1 source at {src}")
for sub in ("include/vulkan/include", "include/spirv/include",
            "include/native/directx"):
    if not (src / sub).is_dir():
        sys.exit(f"Missing submodule dir {sub} in {src} (run tools/fetch_deps.sh)")

if dst.exists():
    shutil.rmtree(dst)
dst.mkdir(parents=True)

for sub in ("include", "src"):
    shutil.copytree(src / sub, dst / sub, symlinks=True)

def replace(rel, old, new, optional=False, count=1):
    p = dst / rel
    t = p.read_text()
    found = t.count(old)
    if found < count:
        if optional:
            return 0
        sys.exit(f"prepare_271.py: pattern not found in {rel} "
                 f"(wanted {count}, found {found}):\n{old[:200]}")
    p.write_text(t.replace(old, new, count))
    return count

def replace_all(rel, old, new, expected):
    p = dst / rel
    t = p.read_text()
    found = t.count(old)
    if found != expected:
        sys.exit(f"prepare_271.py: {rel}: expected {expected} occurrence(s) "
                 f"of {old[:120]!r}, found {found}")
    p.write_text(t.replace(old, new))

# 1. Generate version.h & buildenv.h (same as prepare_269.py step 1).
gen = dst / "generated"
gen.mkdir(exist_ok=True)
(gen / "version.h").write_text('#pragma once\n#define DXVK_VERSION "2.7.1-android"\n')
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
print(f"[dxvk-271] compiled {n_sh} built-in shaders for Vulkan 1.3")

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
    # opt-in presenter probe (step 14); forward only those info lines (plus
    # Warn and above as before) so HP_DXVK_PRESENT_PROBE=1 alone reaches the
    # runtime log. hp_dxvk_log still filters by HP_DXVK_LOG / the probe env.
    '    if (level >= LogLevel::Warn || (level == LogLevel::Info && message.find("[present-probe]") != std::string::npos))\n'
    '      hp_dxvk_log(int(level), message.c_str());\n',
)

# 5. Wire Win32 Semaphore / Event / CloseHandle compatibility to host
# Win64 runtime handles (269 step 5; upstream stub bodies warn with
# Logger::warn instead of the commented-out form in gplall -- one of
# the 8 fork-vs-upstream anchor fixes, same as prepare_321.py).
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
# (269 step 6; upstream also lists SDL3/SDL2/GLFW, all off).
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
# dxvk_presenter.h/.cpp (269 step 8, anchors revalidated on 2.7.1:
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
# (269 step 9; upstream the count lives in pickImageCount() and there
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

# 10. 32 MiB chunk cap + import thread-safety locks (269 step 10).
# Upstream 2.7.1 has no xmmintrin prefetch shim to port (that was a
# gplall-fork addition) and its chunk sizing is determineMaxChunkSize()
# starting from the 256 MiB pool maximum (same anchor as 3.2.1), but
# unlike 3.2.1 it does NOT lock importBufferResource/
# importImageResource, so the 2.6.9 lock patches apply as-is.
replace(
    "src/dxvk/dxvk_memory.cpp",
    "    VkDeviceSize size = DxvkMemoryPool::MaxChunkSize;",
    "    // HP: 32 MiB chunk cap on Mali-class unified memory (same cap\n"
    "    // as prepare_269.py); the mappable/heap reductions below and\n"
    "    // the MinChunkSize floor still apply on top of it.\n"
    "    VkDeviceSize size = std::min<VkDeviceSize>(DxvkMemoryPool::MaxChunkSize, 32u << 20);",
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
# (dxvk271_cache, never mixed with dxvk269_cache/dxvk321_cache),
# adapted from prepare_269.py step 13 with the upstream device
# shape (no framepacer header, no m_kmtLocal, empty ctor body --
# the same class of fix as in prepare_321.py).
# Pipeline creation sites (GPL libraries + built-in pipelines)
# are ALL wired below with exact occurrence counts, verified on
# the v2.7.1 tree (same counts as v3.2.1).
replace(
    "src/dxvk/dxvk_device.h",
    "    void waitForIdle();",
    "    void waitForIdle();\n\n"
    "    VkPipelineCache hpPipelineCache() const { return m_hpPipeCache; }\n"
    "    void saveHpPipelineCache();",
)
replace(
    "src/dxvk/dxvk_device.h",
    "    Rc<vk::DeviceFn>            m_vkd;",
    "    Rc<vk::DeviceFn>            m_vkd;\n"
    "    VkPipelineCache             m_hpPipeCache = VK_NULL_HANDLE;\n"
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
    """    m_submissionQueue   (this, queueCallback) {

  }""",
    """    m_submissionQueue   (this, queueCallback) {
    std::lock_guard<dxvk::mutex> lk(g_hpPipeCacheMu);
    g_hpPipeCacheDev = this;
  }""",
)
# Append the cache implementation right after the ctor (before dtor).
replace(
    "src/dxvk/dxvk_device.cpp",
    "  DxvkDevice::~DxvkDevice() {",
    """  static std::string hpPipeCachePath() {
    const char* dir = std::getenv("DXVK_STATE_CACHE_PATH");
    if (dir && *dir) return std::string(dir) + "/vk_pipeline.cache";
    const char* u = hp_userdir();
    if (u && *u) return std::string(u) + "/dxvk271_cache/vk_pipeline.cache";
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
      Logger::info(str::format("DXVK-271: VkPipelineCache loaded (", blob.size() / 1024,
        " KiB) path=", p, " file_len=", fileLen, " reason=", reason,
        " errno=", loadErrno, loadErrno ? std::strerror(loadErrno) : ""));
      return cache;
    }
    Logger::warn(str::format("DXVK-271: VkPipelineCache create failed vr=", int(vr),
      " path=", p, " file_len=", fileLen, " blob_len=", blob.size(), " reason=", reason));
    if (!blob.empty()) {
      ci.initialDataSize = 0;
      ci.pInitialData = nullptr;
      cache = VK_NULL_HANDLE;
      vr = vkd->vkCreatePipelineCache(vkd->device(), &ci, nullptr, &cache);
      if (vr == VK_SUCCESS) {
        Logger::warn(str::format("DXVK-271: VkPipelineCache loaded (0 KiB) path=", p,
          " reason=rejected_saved_blob"));
        return cache;
      }
      Logger::warn(str::format("DXVK-271: VkPipelineCache empty retry failed vr=", int(vr), " path=", p));
    }
    return VK_NULL_HANDLE;
  }

  void DxvkDevice::saveHpPipelineCache() {
    if (!m_hpPipeCache) {
      Logger::warn("DXVK-271: VkPipelineCache save skipped reason=no_cache_handle");
      return;
    }
    std::string p = hpPipeCachePath();
    if (p.empty()) {
      Logger::warn("DXVK-271: VkPipelineCache save skipped reason=no_path");
      return;
    }
    size_t sz = 0;
    VkResult vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_hpPipeCache, &sz, nullptr);
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("DXVK-271: VkPipelineCache save failed stage=getdata_size vr=", int(vr),
        " sz=", sz, " path=", p));
      return;
    }
    std::vector<char> blob(sz);
    vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_hpPipeCache, &sz, blob.data());
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("DXVK-271: VkPipelineCache save failed stage=getdata vr=", int(vr),
        " sz=", sz, " path=", p));
      return;
    }
    std::string tmp = p + ".tmp";
    errno = 0;
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
      int e = errno;
      Logger::warn(str::format("DXVK-271: VkPipelineCache save failed stage=fopen path=", tmp,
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
      Logger::warn(str::format("DXVK-271: VkPipelineCache save failed stage=", stage,
        " path=", tmp, " errno=", saveErrno, " ", std::strerror(saveErrno)));
      return;
    }
    if (std::rename(tmp.c_str(), p.c_str()) != 0) {
      int e = errno;
      std::remove(tmp.c_str());
      Logger::warn(str::format("DXVK-271: VkPipelineCache save failed stage=rename path=", p,
        " errno=", e, " ", std::strerror(e)));
      return;
    }
    std::string dir = p.substr(0, p.find_last_of('/'));
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
    Logger::info(str::format("DXVK-271: VkPipelineCache saved (", sz / 1024, " KiB) path=", p));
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
# Counts are exact for v2.7.1; a future upstream change fails loudly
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

# 14. Opt-in read-only acquire/present latency probe in dxvk_presenter.cpp
# (HP_DXVK_PRESENT_PROBE=1; same probe as prepare_321.py step 19, anchors
# revalidated on the v2.7.1 tree: the upstream file has blank lines inside
# the acquire/present blocks and no SUBOPTIMAL present branch, so every
# anchor below is the exact 2.7.1 text). Logs avg/max ms over 150 presents
# via Logger::info (hp_dxvk_log) without touching swapchain,
# HP_SWAPCHAIN_MAX3, ResizeBuffers, resolution, or present mode. Purely a
# measurement: default OFF, rollback = HP_DXVK_PRESENT_PROBE=0.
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
    '#include <cstdlib>\n\nextern "C" uint64_t hp_wsi_surface_gen(void);',
    '#include <cstdlib>\n'
    '#include <atomic>\n'
    '#include <chrono>\n'
    '#include <cstdint>\n'
    '#include <cstdio>\n\n'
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
    """      PresenterSync sync = m_semaphores.at(m_frameIndex);

      waitForSwapchainFence(sync);

      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);
    }""",
    """      PresenterSync sync = m_semaphores.at(m_frameIndex);

      std::chrono::steady_clock::time_point hpT0;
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
        g_hpPresProbe.acq.add(hpPresProbeUsSince(hpT0));
    }""",
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """      PresenterSync sync = m_semaphores.at(m_frameIndex);

      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);

      if (m_acquireStatus < 0) {""",
    """      PresenterSync sync = m_semaphores.at(m_frameIndex);

      std::chrono::steady_clock::time_point hpRecT0;
      if (hpProbeOn)
        hpRecT0 = std::chrono::steady_clock::now();
      m_acquireStatus = m_vkd->vkAcquireNextImageKHR(m_vkd->device(),
        m_swapchain, std::numeric_limits<uint64_t>::max(),
        sync.acquire, VK_NULL_HANDLE, &m_imageIndex);
      if (hpProbeOn)
        g_hpPresProbe.acqRec.add(hpPresProbeUsSince(hpRecT0));

      if (m_acquireStatus < 0) {""",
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
    }""",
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
      hpPresProbeMaybeLog(m_presentMode, m_images.size());""",
)


# Final sweep: no vkCreate*Pipelines site may still pass VK_NULL_HANDLE
# as the pipeline cache (same guard as prepare_269.py).
_unwired = []
for _cpp in sorted((dst / "src" / "dxvk").rglob("*.cpp")):
    for _ln, _line in enumerate(_cpp.read_text(errors="ignore").splitlines(), 1):
        if re.search(r"vkCreate(Graphics|Compute)Pipelines\b", _line) and "VK_NULL_HANDLE" in _line:
            _unwired.append(f"{_cpp.relative_to(dst)}:{_ln}: {_line.strip()}")
if _unwired:
    sys.exit("[dxvk-271] unwired vkCreate*Pipelines call-site(s):\n  " + "\n  ".join(_unwired))
print("[dxvk-271] pipeline-cache call-site check: all vkCreate*Pipelines wired")

sha = hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest()
(dst / "PREPARE_271_SHA256").write_text(sha + "\n")
print(f"[dxvk-271] prepared {dst} cleanly (sha={sha[:12]})")
