#!/usr/bin/env python3
"""Prepare Ph42oN/dxvk-gplasync (DXVK 2.4.1, GPL + Async) for Android arm64
DXVK-Native shared library build (libhp_dxvk_241.so).

Adapted from prepare_269.py. 2.4.1 is the most compatible DXVK 2.x on Mali
(Bifrost + Valhall per the FristOneRR table) and the oldest 2.x with the
GPLAsync fork, so it is the A/B alternative to 2.6.9 on the G57. It does NOT
escape the DXVK 2.x gate: VK_EXT_robustness2 + nullDescriptor are required
since 2.0, same as 2.6.9.

Differences vs 2.6.9 that this script accounts for:
  - No framepacer (added in 2.5.x): the dxvk_device.cpp include anchor is
    "dxvk_device.h" instead of the framepacer include.
  - No m_kmtLocal / D3DKMT member in DxvkDevice: the pipeline cache keeps its
    handles in file-scope statics instead of a device-pointer global, so no
    constructor-end anchor is needed at all.
  - Presenter / EDID / pipeline-cache call-site patterns may differ slightly
    from 2.6.9. Functional steps fail loudly (the build log names the missing
    pattern); cosmetic/perf-only steps are marked optional=True so a small
    2.4.1 difference does not block the first build.

Usage: prepare_241.py <src third_party/dxvk-gplasync-241> <dst build/dxvk-241>
"""
import hashlib, pathlib, re, shutil, subprocess, sys

src = pathlib.Path(sys.argv[1]).resolve()
dst = pathlib.Path(sys.argv[2]).resolve()

if not (src / "src" / "dxvk").is_dir():
    sys.exit(f"Missing dxvk-gplasync source at {src}")

if dst.exists():
    shutil.rmtree(dst)
dst.mkdir(parents=True)

for sub in ("include", "src"):
    shutil.copytree(src / sub, dst / sub, symlinks=True)

# 0. Overlay missing MinGW Windows/DirectX headers from dxvk-native.
#    doitsujin/dxvk 2.4.1 vendors include/native/* only up to dxgi1_5.h, yet
#    its own dxgi_include.h needs <dxgi1_6.h> (run 5 failed at 4/7 on exactly
#    that). Joshua-Ashton/dxvk-native vendors the full WIDL-generated MinGW
#    header set, proven to compile with this NDK Clang (1.9.2 builds fine).
#    Copy only files MISSING in dst, so this backend keeps its own headers
#    where it has them. Nothing is committed: this only fills the ephemeral
#    build dir in CI. (Same overlay in prepare_269.py: gplall vendors no
#    native/ tree at all, so it needs the whole set.)
def _overlay_native_headers(tag):
    nsrc = src.parent / "dxvk-native" / "include" / "native"
    ndst = dst / "include" / "native"
    have = {p.relative_to(ndst) for p in ndst.rglob("*") if p.is_file()} if ndst.is_dir() else set()
    want = {p.relative_to(nsrc) for p in nsrc.rglob("*") if p.is_file()} if nsrc.is_dir() else set()
    missing = sorted(want - have)
    if not missing:
        return
    if not nsrc.is_dir():
        sys.exit(f"{tag}: missing native headers {[str(m) for m in missing[:3]]} and no dxvk-native checkout at {nsrc}")
    for rel in missing:
        target = ndst / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(nsrc / rel, target)
    print(f"[{tag}] overlaid {len(missing)} native header(s) from dxvk-native")

_overlay_native_headers("dxvk-241")

def replace(rel, old, new, optional=False, warn_if_multiple=False):
    p = dst / rel
    t = p.read_text()
    if old not in t:
        if optional:
            print(f"[dxvk-241] NOTE: optional pattern skipped in {rel}")
            return
        sys.exit(f"prepare_241.py: pattern not found in {rel}:\n{old[:200]}")
    if warn_if_multiple and t.count(old) > 1:
        print(f"[dxvk-241] WARNING: pattern occurs {t.count(old)}x in {rel} (only the first is patched): {old[:120]}")
    p.write_text(t.replace(old, new, 1))

def replace_any(rel, options, optional=False):
    """Try each (old, new) in order; use the first that matches."""
    p = dst / rel
    t = p.read_text()
    for old, new in options:
        if old in t:
            p.write_text(t.replace(old, new, 1))
            return
    if optional:
        print(f"[dxvk-241] NOTE: optional pattern skipped in {rel}")
        return
    sys.exit(f"prepare_241.py: no pattern matched in {rel}")

def replace_re(rel, pattern, repl, optional=False):
    """Regex replace (first match). repl may be a string or a function."""
    p = dst / rel
    t = p.read_text()
    nt, n = re.subn(pattern, repl, t, count=1)
    if n == 0:
        if optional:
            print(f"[dxvk-241] NOTE: optional regex skipped in {rel}: {pattern[:120]}")
            return
        sys.exit(f"prepare_241.py: regex not found in {rel}:\n{pattern[:200]}")
    p.write_text(nt)

# 1. Generate version.h & buildenv.h
gen = dst / "generated"
gen.mkdir(exist_ok=True)
(gen / "version.h").write_text('#pragma once\n#define DXVK_VERSION "2.4.1-gplasync-android"\n')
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
print(f"[dxvk-241] compiled {n_sh} built-in shaders for Vulkan 1.3")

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

# 7. Stub wsi_edid.cpp on Android (no libdisplay-info dependency needed).
# 2.4.1 may not have the parseColorimetryInfo entry point yet; only stub when
# the file exists and declares it, otherwise leave the file alone.
edid_cpp = dst / "src" / "wsi" / "wsi_edid.cpp"
if edid_cpp.is_file() and "parseColorimetryInfo" in edid_cpp.read_text():
    edid_cpp.write_text(
        '#include "wsi_edid.h"\n'
        'namespace dxvk::wsi {\n'
        '  std::optional<WsiDisplayMetadata> parseColorimetryInfo(const WsiEdidData&) {\n'
        '    return std::nullopt;\n'
        '  }\n'
        '}\n'
    )
else:
    print("[dxvk-241] NOTE: wsi_edid.cpp has no parseColorimetryInfo, stub skipped")

# 8. Android ANativeWindow surface-generation tracking in dxvk_presenter.h/.cpp
# The m_surface member alignment differs between DXVK versions; try all known forms.
# 2.4.1 uses recreateSurface()/recreateSwapChain() (no createSurface()/createSwapChain()/
# updateSwapChain()), so the generation is recorded where the surface is (re)created.
replace_any(
    "src/dxvk/dxvk_presenter.h",
    [
        ("    VkSurfaceKHR                m_surface     = VK_NULL_HANDLE;",
         "    VkSurfaceKHR                m_surface     = VK_NULL_HANDLE;\n"
         "    uint64_t                    m_surfaceGen  = 0;"),
        ("    VkSurfaceKHR m_surface = VK_NULL_HANDLE;",
         "    VkSurfaceKHR m_surface = VK_NULL_HANDLE;\n"
         "    uint64_t m_surfaceGen = 0;"),
        ("    VkSurfaceKHR      m_surface     = VK_NULL_HANDLE;",
         "    VkSurfaceKHR      m_surface     = VK_NULL_HANDLE;\n"
         "    uint64_t          m_surfaceGen  = 0;"),
    ],
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    '#include "dxvk_presenter.h"',
    '#include "dxvk_presenter.h"\n\n'
    'extern "C" uint64_t hp_wsi_surface_gen(void);',
)
# 2.4.1 has no createSurface()/createSwapChain() call sites: the surface is
# (re)created in Presenter::recreateSurface(fn), so record the generation there.
replace(
    "src/dxvk/dxvk_presenter.cpp",
    "    return fn(&m_surface);",
    "    VkResult vr = fn(&m_surface);\n"
    "    if (vr == VK_SUCCESS)\n"
    "      m_surfaceGen = hp_wsi_surface_gen();\n"
    "    return vr;",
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

# 9. Android: ignore VK_SUBOPTIMAL_KHR (landscape preTransform mismatch) and cap swapchain image bloat.
# Best-effort on 2.4.1: the presenter acquire/present flow differs from 2.6.9,
# so a missing pattern only loses this tweak, it must not block the build.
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
    optional=True,
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    """    if (status == VK_SUCCESS) {
      PresenterSync& nextSync = m_semaphores.at(m_frameIndex);""",
    """    if (status == VK_SUCCESS || status == VK_SUBOPTIMAL_KHR) {
      PresenterSync& nextSync = m_semaphores.at(m_frameIndex);""",
    optional=True,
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
    optional=True,
)
replace(
    "src/dxvk/dxvk_presenter.cpp",
    "    uint32_t count = options.minSwapchainLatency ? minImageCount : (minImageCount + 1);",
    "    uint32_t count = (options.minSwapchainLatency || minImageCount >= 3u) ? minImageCount : (minImageCount + 1);",
    optional=True,
)

# 10. Android/ARM64: portable prefetch shim, 32 MiB chunk cap, AND thread-safety lock in import*Resource()
# 2.4.1 has no <xmmintrin.h> include and no importBufferResource/importImageResource
# entry points (added in a later DXVK), so those two are best-effort only.
replace(
    "src/dxvk/dxvk_memory.cpp",
    "#include <xmmintrin.h>",
    "#if defined(__x86_64__) || defined(__i386__)\n#include <xmmintrin.h>\n#else\n#define _MM_HINT_T0 3\nstatic inline void _mm_prefetch(const char* p, int) { __builtin_prefetch(p, 0, 3); }\n#endif",
    optional=True,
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
    optional=True,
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
    optional=True,
)

# 11. Single shared library: avoid duplicate Logger::s_instance between d3d11_main and dxgi_main
replace(
    "src/dxgi/dxgi_main.cpp",
    '  Logger Logger::s_instance("dxgi.log");\n',
    '  // logger instance: see d3d11_main.cpp (single library)\n',
)

# 12. Quiet harmless stubbed EDID metadata warning (cosmetic; best-effort on 2.4.1)
replace(
    "src/dxgi/dxgi_output.cpp",
    'Logger::err("DXGI: Failed to parse display metadata + colorimetry info, using blank.");',
    'Logger::info("DXGI: Using default display metadata on Android WSI.");',
    optional=True,
)

# 13. Persistent on-disk VkPipelineCache for DXVK 2.4.1 (saves compiled GPU binaries across restarts).
# Unlike the 2.6.9 script, the cache handles live in file-scope statics (set by
# initHpPipelineCache during the constructor init list), so 2.4.1 needs no
# m_kmtLocal member and no constructor-end anchor.
replace(
    "src/dxvk/dxvk_device.h",
    "    void waitForIdle();",
    "    void waitForIdle();\n"
    "\n"
    "    VkPipelineCache hpPipelineCache() const { return m_hpPipeCache; }\n"
    "    void saveHpPipelineCache();",
)
replace_re(
    "src/dxvk/dxvk_device.h",
    r"Rc<vk::DeviceFn>\s+m_vkd;",
    lambda m: m.group(0)
    + "\n    VkPipelineCache             m_hpPipeCache = VK_NULL_HANDLE;"
    + "\n    static VkPipelineCache initHpPipelineCache(const Rc<vk::DeviceFn>& vkd);",
)
replace(
    "src/dxvk/dxvk_device.cpp",
    '#include "dxvk_device.h"\n',
    """#include "dxvk_device.h"
#include <cstdio>
#include <cstdlib>
#include <vector>

extern "C" const char* hp_userdir(void);

// File-scope pipeline-cache state for the 2.4.1 backend. initHpPipelineCache
// (called from the DxvkDevice init list) fills these in; the C export below
// and the destructor save through them. A mutex guards the save path because
// the host may call hp_dxvk_save_pipeline_cache at shutdown.
// NOTE: this block sits at file scope, OUTSIDE namespace dxvk, so every DXVK
// name here must be dxvk::-qualified (Rc, vk::DeviceFn, DxvkDevice::) —
// run 7 failed at 4/7 with unqualified names here.
static VkPipelineCache g_hpPipeCache = VK_NULL_HANDLE;
static dxvk::Rc<dxvk::vk::DeviceFn> g_hpPipeVkd;
static dxvk::mutex g_hpPipeCacheMu;

static std::string hpPipeCachePath() {
  const char* dir = std::getenv("DXVK_STATE_CACHE_PATH");
  if (dir && *dir) return std::string(dir) + "/vk_pipeline.cache";
  const char* u = hp_userdir();
  if (u && *u) return std::string(u) + "/dxvk241_cache/vk_pipeline.cache";
  return std::string();
}

static void hpSavePipelineCacheStatic() {
  std::lock_guard<dxvk::mutex> lk(g_hpPipeCacheMu);
  if (!g_hpPipeCache || g_hpPipeVkd == nullptr) return;
  std::string p = hpPipeCachePath();
  if (p.empty()) return;
  size_t sz = 0;
  if (g_hpPipeVkd->vkGetPipelineCacheData(g_hpPipeVkd->device(), g_hpPipeCache, &sz, nullptr) != VK_SUCCESS || sz == 0)
    return;
  std::vector<char> blob(sz);
  if (g_hpPipeVkd->vkGetPipelineCacheData(g_hpPipeVkd->device(), g_hpPipeCache, &sz, blob.data()) != VK_SUCCESS || sz == 0)
    return;
  std::string tmp = p + ".tmp";
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) {
    dxvk::Logger::warn("DXVK-241: cannot write pipeline cache file");
    return;
  }
  bool ok = (std::fwrite(blob.data(), 1, sz, f) == sz);
  std::fclose(f);
  if (ok) {
    std::rename(tmp.c_str(), p.c_str());
    dxvk::Logger::info(dxvk::str::format("DXVK-241: VkPipelineCache saved (", blob.size() / 1024, " KiB)"));
  } else std::remove(tmp.c_str());
}

extern "C" void hp_dxvk_save_pipeline_cache(void) {
  hpSavePipelineCacheStatic();
}

VkPipelineCache dxvk::DxvkDevice::initHpPipelineCache(const dxvk::Rc<dxvk::vk::DeviceFn>& vkd) {
  std::vector<char> blob;
  std::string p = hpPipeCachePath();
  if (!p.empty()) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (f) {
      if (std::fseek(f, 0, SEEK_END) == 0) {
        long sz = std::ftell(f);
        if (sz > 0 && sz < (128l << 20)) {
          std::rewind(f);
          blob.resize(size_t(sz));
          if (std::fread(blob.data(), 1, blob.size(), f) != blob.size()) blob.clear();
        }
      }
      std::fclose(f);
    }
  }
  VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
  ci.initialDataSize = blob.size();
  ci.pInitialData = blob.empty() ? nullptr : blob.data();
  VkPipelineCache cache = VK_NULL_HANDLE;
  if (vkd->vkCreatePipelineCache(vkd->device(), &ci, nullptr, &cache) == VK_SUCCESS) {
    Logger::info(str::format("DXVK-241: VkPipelineCache loaded (", blob.size() / 1024, " KiB)"));
    g_hpPipeCache = cache;
    g_hpPipeVkd = vkd;
    return cache;
  }
  if (!blob.empty()) {
    Logger::warn("DXVK-241: saved pipeline cache rejected by driver, discarding it");
    std::remove(p.c_str());
  }
  return VK_NULL_HANDLE;
}

void dxvk::DxvkDevice::saveHpPipelineCache() {
  hpSavePipelineCacheStatic();
}
""",
)
replace_re(
    "src/dxvk/dxvk_device.cpp",
    r"m_vkd\s+\(vkd\),",
    r"\g<0>" + "\n    m_hpPipeCache       (initHpPipelineCache(vkd)),",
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

    saveHpPipelineCache();
    if (m_hpPipeCache) {
      m_vkd->vkDestroyPipelineCache(m_vkd->device(), m_hpPipeCache, nullptr);
      m_hpPipeCache = VK_NULL_HANDLE;
    }
    g_hpPipeCache = VK_NULL_HANDLE;
    g_hpPipeVkd = nullptr;
  }""",
)
# Pipeline-cache call sites: perf-only, best-effort on 2.4.1 (the game runs
# without them; only the cache benefit is lost for that path).
replace(
    "src/dxvk/dxvk_graphics.cpp",
    "vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateGraphicsPipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    optional=True, warn_if_multiple=True,
)
replace(
    "src/dxvk/dxvk_shader.cpp",
    "vk->vkCreateGraphicsPipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateGraphicsPipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    optional=True, warn_if_multiple=True,
)
replace(
    "src/dxvk/dxvk_shader.cpp",
    "vk->vkCreateComputePipelines(vk->device(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);",
    "vk->vkCreateComputePipelines(vk->device(), m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);",
    optional=True, warn_if_multiple=True,
)
replace(
    "src/dxvk/dxvk_compute.cpp",
    """    VkResult vr = vk->vkCreateComputePipelines(vk->device(),
          VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);""",
    """    VkResult vr = vk->vkCreateComputePipelines(vk->device(),
          m_device->hpPipelineCache(), 1, &info, nullptr, &pipeline);""",
    optional=True, warn_if_multiple=True,
)

# Record SHA256 of prepare_241.py for incremental builds
sha = hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest()
(dst / "PREPARE_241_SHA256").write_text(sha + "\n")
print(f"[dxvk-241] prepared {dst} cleanly (sha={sha[:12]})")
