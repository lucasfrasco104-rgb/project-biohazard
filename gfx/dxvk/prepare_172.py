"""Prepare DXVK 1.7.2 (doitsujin/dxvk, tag v1.7.2) for ARM64 Android:
backend "1.7.2" (libhp_dxvk_172.so), an optional test backend. The
default stays 3.2.1 + FristOneRR and the fallback 2.6.9 -> 1.9.2;
nothing is removed and no FPS gain is claimed.

  prepare_172.py <dxvk 1.7.2 checkout> <output dir> [dxvk-native checkout]

The third argument is the dxvk-native checkout the native layer is
grafted from; it defaults to a sibling named "dxvk-native" next to the
1.7.2 checkout (tools/build.sh passes it explicitly). Same shape as
prepare_1103.py.

DXVK 1.7.2 upstream is Win32/mingw only: no include/native, no src/wsi,
and its vulkan presenter is the OLD API (PresenterSync carries a fence,
acquireNextImage(signal, fence, index), presentImage(wait),
getSyncSemaphores()/waitForFence()). That presenter/swapchain logic is
kept exactly as upstream 1.7.2 -- only its surface creation is routed
to the HP WSI (hp_wsi_172.cpp, the wsi:: free-function interface from
dxvk-native, same as the 1.9.2 backend). Grafted whole from
dxvk-native (tag native-1.9.2b, the checkout prepare.py builds the
1.9.2 backend from), because their interfaces did not change between
1.7.2 and 1.9.2 in ways the rest of the tree can see:
  - include/native/{windows,directx,wsi} headers,
  - src/wsi/*.h (wsi:: free functions hp_wsi_172.cpp implements),
  - src/util/thread.h (dxvk::thread/mutex = std::thread/std::mutex
    off Win32), src/util/util_env.{h,cpp} (DXVK_NATIVE branches),
  - src/util/platform/*_linux.cpp + thread_native.cpp,
  - src/util/util_monitor.{h,cpp} (wsi-backed),
  - src/dxgi/dxgi_swapchain.{h,cpp}, dxgi_output.cpp,
    dxgi_monitor.{h,cpp} (wsi-backed; dxgi_output.h is byte-identical
    between 1.7.2 and native).
Everything else is upstream 1.7.2 plus the minimal Android patch set
the other backends carry: custom-driver hook, log -> host hook,
Win32 waitable objects through the host runtime, surface-generation
tracking, VK_SUBOPTIMAL_KHR tolerance, the owner-authorized
HP_SWAPCHAIN_MAX3 image-count cap, 32 MiB memory chunks + freeing
empty chunks, and a persistent VkPipelineCache in its own
dxvk172_cache dir. Deliberately NOT ported in this first version:
async pipeline compilation (the project's dxvk-async patch; upstream
1.7.2 state-cache workers still precompile), the TBDR/render-pass
barrier switches, and the kfail470 R11G11B10->RGBA16F remap (1.7.2
has no formatsAreBufferCopyCompatible, same blocker as 2.7.1;
android_main logs a warning on Mali + FristOneRR).

Config keys that do NOT exist in 1.7.2 (verified in
dxvk_options.cpp/d3d11_options.cpp/dxgi_options.cpp; note
d3d11.maxFeatureLevel DOES exist, read in d3d11_device.cpp) and are therefore
never emitted for it: d3d11.disableMsaa, d3d11.samplerLodBias,
d3d11.floatControls, d3d11.ignoreGraphicsBarriers,
d3d11.forceSampleRateShading, dxvk.hideNvidiaGpu/dxgi.hideNvidiaGpu,
dxvk.enableAsync and every GPL key. dxvk.useEarlyDiscard DOES exist
in 1.7.2 (Tristate), so the locked useEarlyDiscard=False is emitted
for Mali; samplerLodBias has no equivalent control in this backend
(the white-foliage risk there is documented in DXVK172_REPORT.md).

Every patch is anchored on the exact v1.7.2 tree. A missing anchor is
fatal: all failures are collected, printed as one list, and the script
exits non-zero without writing PREPARE_172_SHA256 (CMake refuses the
tree), so one run reveals all anchor drift at once.
"""
import argparse, hashlib, pathlib, re, shutil, subprocess, sys

PIN = "7b9644f355428a07c42b94d6260ed8c3a09e6683"        # doitsujin/dxvk v1.7.2
NATIVE_PIN = "c8dc91fabd00cac11d697ccf07426e798393cd40"  # dxvk-native native-1.9.2b
ap = argparse.ArgumentParser()
ap.add_argument("source", type=pathlib.Path)
ap.add_argument("output", type=pathlib.Path)
ap.add_argument("native", type=pathlib.Path, nargs="?", default=None)
args = ap.parse_args()
if args.native is None:
    args.native = args.source.parent / "dxvk-native"


def git_rev(path):
    return subprocess.check_output(
        ["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()


rev = git_rev(args.source)
if rev != PIN:
    raise SystemExit("Unexpected DXVK 1.7.2 revision: " + rev)
native_rev = git_rev(args.native)
if native_rev != NATIVE_PIN:
    raise SystemExit("Unexpected dxvk-native revision: " + native_rev)
if args.output.exists():
    shutil.rmtree(args.output)
args.output.mkdir(parents=True)
for d in ("src", "include"):
    shutil.copytree(args.source / d, args.output / d)
shutil.copy2(args.source / "LICENSE", args.output / "LICENSE")

FAILURES = []


def graft(rel, is_dir=False):
    """Copy one file/dir from the dxvk-native checkout over the 1.7.2 tree."""
    src = args.native / rel
    dst = args.output / rel
    if not src.exists():
        FAILURES.append(f"graft missing in dxvk-native: {rel}")
        return
    dst.parent.mkdir(parents=True, exist_ok=True)
    if is_dir:
        if dst.exists():
            shutil.rmtree(dst)
        shutil.copytree(src, dst)
    else:
        shutil.copy2(src, dst)


# ---- graft the dxvk-native layer -------------------------------------------
graft("include/native", is_dir=True)
for _f in ("src/wsi/wsi_mode.h", "src/wsi/wsi_monitor.h",
           "src/wsi/wsi_presenter.h", "src/wsi/wsi_window.h",
           "src/util/thread.h",
           "src/util/util_env.h", "src/util/util_env.cpp",
           "src/util/platform/util_env_linux.cpp",
           "src/util/platform/util_luid_linux.cpp",
           "src/util/platform/util_string_linux.cpp",
           "src/util/platform/thread_native.cpp",
           # whole native files, interface unchanged 1.7.2 -> 1.9.2:
           "src/util/util_monitor.h", "src/util/util_monitor.cpp",
           "src/dxgi/dxgi_swapchain.h", "src/dxgi/dxgi_swapchain.cpp",
           "src/dxgi/dxgi_output.cpp",
           "src/dxgi/dxgi_monitor.h", "src/dxgi/dxgi_monitor.cpp",
           # native d3d11_include.h drops the mingw<6 fallback typedefs
           # the grafted directx headers already define:
           "src/d3d11/d3d11_include.h"):
    graft(_f)

here = pathlib.Path(__file__).parent
nfs = here / "include"
if not (nfs / "vulkan_android.h").is_file():
    nfs = here / ".." / ".." / "third_party" / "dxvk_android_include"
for h in ("vulkan_android.h", "vulkan_xlib.h"):
    shutil.copy2(nfs / h, args.output / "include/vulkan" / h)

# version.h (dxvk_instance.cpp includes <version.h>; upstream meson
# generates it from version.h.in). shaders.py fills generated/ with the
# built-in shader headers afterwards (tools/build.sh runs it).
gen = args.output / "generated"
gen.mkdir(exist_ok=True)
(gen / "version.h").write_text(
    '#pragma once\n#define DXVK_VERSION "1.7.2-android"\n')
(args.output / "PINNED_REVISION").write_text(PIN + "\n")


def replace(path, old, new, count=1):
    f = args.output / path
    if not f.is_file():
        FAILURES.append(f"{path}: file missing (anchor {old[:60]!r})")
        return
    t = f.read_text()
    if t.count(old) < 1:
        FAILURES.append(f"{path}: anchor not found: {old[:120]!r}")
        return
    f.write_text(t.replace(old, new, count) if count else t.replace(old, new))


def replace_all(path, old, new, expected):
    f = args.output / path
    if not f.is_file():
        FAILURES.append(f"{path}: file missing (anchor {old[:60]!r})")
        return
    t = f.read_text()
    found = t.count(old)
    if found != expected:
        FAILURES.append(
            f"{path}: expected {expected} occurrence(s) of {old[:120]!r}, "
            f"found {found}")
        return
    f.write_text(t.replace(old, new))


# ---- native-ize the 1.7.2 files that still call Win32 directly -------------
# Upstream vulkan_loader.h defines VK_USE_PLATFORM_WIN32_KHR
# unconditionally, so vulkan.h pulls <windows.h> + vulkan_win32.h into
# every TU that reaches dxvk_include.h. The grafted native
# windows_base.h provides HWND/HMONITOR/HMODULE -- everything except
# HINSTANCE (same fix as prepare_1103.py).
replace("include/native/windows/windows_base.h",
        "typedef HANDLE HWND;\n",
        "typedef HANDLE HWND;\ntypedef HANDLE HINSTANCE;\n")

# RecursiveSpinlock thread id: Win32 GetCurrentThreadId has no native
# equivalent; dxvk-native uses this_thread::get_id() (thread_native.cpp).
replace("src/util/sync/sync_recursive.cpp",
        '#include "sync_recursive.h"\n#include "sync_spinlock.h"\n',
        '#include "sync_recursive.h"\n#include "sync_spinlock.h"\n'
        '#include "../thread.h"\n')
replace("src/util/sync/sync_recursive.cpp",
        "    uint32_t threadId = GetCurrentThreadId();",
        "    uint32_t threadId = dxvk::this_thread::get_id();")

# State-cache workers set thread priority via the Win32 thread wrapper;
# on native dxvk::thread is std::thread and ThreadPriority is not even
# declared. Guard the call (same fix as prepare_1103.py).
replace("src/dxvk/dxvk_state_cache.cpp",
        "      m_workerThreads[i].set_priority(ThreadPriority::Lowest);",
        "      // hp: no thread priority on native (std::thread)")

# State cache file name is a std::wstring upstream (Win32 ofstream);
# narrow it like dxvk-native so the file lands in DXVK_STATE_CACHE_PATH
# (dxvk172_cache, set by android_main/hp_d3d11) on Android.
replace("src/dxvk/dxvk_state_cache.h",
        "    std::wstring getCacheFileName() const;",
        "    std::string getCacheFileName() const;")
replace("src/dxvk/dxvk_state_cache.cpp",
        "  std::wstring DxvkStateCache::getCacheFileName() const {",
        "  std::string DxvkStateCache::getCacheFileName() const {")
replace("src/dxvk/dxvk_state_cache.cpp",
        "    path += exeName + \".dxvk-cache\";\n"
        "    return str::tows(path.c_str());",
        "    path += exeName + \".dxvk-cache\";\n"
        "    return path;")

# util_string_linux.cpp (dxvk-native) lacks the std::wstring tows
# overload that d3d11_shader.cpp's dump paths use; add it (same fix as
# prepare_1103.py) and narrow those dump ofstreams to char paths.
replace("src/util/platform/util_string_linux.cpp",
        "  void tows(const char* mbs, WCHAR* wcs, size_t wcsLen) {\n"
        "    std::mbstowcs(wcs, mbs, wcsLen);\n"
        "  }\n",
        "  void tows(const char* mbs, WCHAR* wcs, size_t wcsLen) {\n"
        "    std::mbstowcs(wcs, mbs, wcsLen);\n"
        "  }\n"
        "\n"
        "  std::wstring tows(const char* mbs) {\n"
        "    std::wstring result(std::mbstowcs(nullptr, mbs, 0), L'\\0');\n"
        "    if (!result.empty())\n"
        "      std::mbstowcs(result.data(), mbs, result.size());\n"
        "    return result;\n"
        "  }\n")
replace("src/d3d11/d3d11_shader.cpp",
        "      reader.store(std::ofstream(str::tows(str::format(dumpPath, \"/\", name, \".dxbc\").c_str()).c_str(),",
        "      reader.store(std::ofstream(str::format(dumpPath, \"/\", name, \".dxbc\").c_str(),")
replace("src/d3d11/d3d11_shader.cpp",
        "        str::tows(str::format(dumpPath, \"/\", name, \".spv\").c_str()).c_str(),",
        "        str::format(dumpPath, \"/\", name, \".spv\").c_str(),")

# Wide-path fstreams in log/config: narrow on native (dxvk-native
# guards the same lines with _WIN32).
replace("src/util/log/log.cpp",
        "        m_fileStream = std::ofstream(str::tows(path.c_str()).c_str());",
        "        m_fileStream = std::ofstream(path.c_str());")
replace("src/util/config/config.cpp",
        "    std::ifstream stream(str::tows(filePath.c_str()).c_str());",
        "    std::ifstream stream(filePath.c_str());")

# apitrace detection via GetModuleHandle has no native equivalent; the
# config-driven branch stays.
replace("src/d3d11/d3d11_options.cpp",
        "    bool apitraceAttached = false;\n"
        "    #ifndef __WINE__\n"
        "    apitraceAttached = ::GetModuleHandle(\"dxgitrace.dll\") != nullptr;\n"
        "    #endif\n",
        "    bool apitraceAttached = false;\n")

# OpenVR provider loads openvr_api.dll; excluded from the CMake glob,
# so its registration must go too. No VR extensions on Android.
replace("src/dxvk/dxvk_instance.cpp",
        '#include "dxvk_openvr.h"\n', "")
replace("src/dxvk/dxvk_instance.cpp",
        "    if (m_options.enableOpenVR)\n"
        "      m_extProviders.push_back(&VrInstance::s_instance);\n",
        "    // hp: OpenVR provider not built on Android\n")

# DXGI adapter: default monitor through the HP WSI, and the video
# memory budget event through the host runtime (guest handle).
replace("src/dxgi/dxgi_adapter.cpp",
        "    HMONITOR monitor = ::MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);",
        "    HMONITOR monitor = GetDefaultMonitor();")
replace_all("src/dxgi/dxgi_adapter.cpp",
            "    SetEvent(hEvent);",
            "    hp_dxvk_event_set(hEvent);", expected=1)
replace_all("src/dxgi/dxgi_adapter.cpp",
            "          SetEvent(pair.second);",
            "          hp_dxvk_event_set(pair.second);", expected=1)
replace("src/dxgi/dxgi_adapter.cpp",
        '#include "dxgi_adapter.h"\n',
        '#include "dxgi_adapter.h"\n'
        '#include "../util/util_monitor.h"\n'
        'extern "C" void hp_dxvk_event_set(void* h);\n')

# std::exchange (dxvk_buffer.h and friends) relied on <windows.h>
# pulling in <utility>; include it centrally.
replace("src/dxvk/dxvk_include.h", "#pragma once\n",
        "#pragma once\n\n#include <utility>\n")

# DLLEXPORT is __declspec(dllexport) off Wine/MSVC upstream; on
# Android the export attribute is visibility.
replace("src/dxgi/dxgi_include.h",
        "#if defined(__WINE__)",
        "#if defined(__WINE__) || defined(DXVK_NATIVE)")

# D3D11Shader::GetDevice upcasts Com<D3D11Device> to ID3D11Device*
# while D3D11Device is only forward-declared here; mingw GCC accepts
# the incomplete-derived upcast, clang does not. The COM subobject
# sits at offset 0 (single-inheritance ID3D11Device5 chain), so the
# reinterpret_cast is the same pointer value.
replace("src/d3d11/d3d11_shader.h",
        "      *ppDevice = m_device.ref();",
        "      *ppDevice = reinterpret_cast<ID3D11Device*>(m_device.ref());")

# The grafted dxgi_swapchain.cpp calls presenter->NotifyModeChange,
# which the 1.7.2 IDXGIVkSwapChain does not declare (added upstream
# by 1.9.2 for the frame-rate limiter). Declare it in the same
# vtable position as dxvk-native and implement it as a no-op: the
# 1.7.2 presenter has no frame-rate limiter and display modes are
# meaningless on the Android WSI (hp_wsi reports a fixed mode).
replace("src/dxgi/dxgi_interfaces.h",
        """  virtual HRESULT STDMETHODCALLTYPE Present(
          UINT                      SyncInterval,
          UINT                      PresentFlags,
    const DXGI_PRESENT_PARAMETERS*  pPresentParameters) = 0;
};""",
        """  virtual HRESULT STDMETHODCALLTYPE Present(
          UINT                      SyncInterval,
          UINT                      PresentFlags,
    const DXGI_PRESENT_PARAMETERS*  pPresentParameters) = 0;

  virtual void STDMETHODCALLTYPE NotifyModeChange(
          BOOL                      Windowed,
    const DXGI_MODE_DESC*           pDisplayMode) = 0;
};""")
replace("src/d3d11/d3d11_swapchain.h",
        """    HRESULT STDMETHODCALLTYPE Present(
            UINT                      SyncInterval,
            UINT                      PresentFlags,
      const DXGI_PRESENT_PARAMETERS*  pPresentParameters);

  private:""",
        """    HRESULT STDMETHODCALLTYPE Present(
            UINT                      SyncInterval,
            UINT                      PresentFlags,
      const DXGI_PRESENT_PARAMETERS*  pPresentParameters);

    void STDMETHODCALLTYPE NotifyModeChange(
            BOOL                      Windowed,
      const DXGI_MODE_DESC*           pDisplayMode);

  private:""")
replace("src/d3d11/d3d11_swapchain.cpp",
        "  void D3D11SwapChain::DestroyFrameLatencyEvent() {",
        "  void STDMETHODCALLTYPE D3D11SwapChain::NotifyModeChange(\n"
        "          BOOL                      Windowed,\n"
        "    const DXGI_MODE_DESC*           pDisplayMode) {\n"
        "    // hp: no frame-rate limiter in the 1.7.2 presenter; the\n"
        "    // Android WSI reports a fixed display mode.\n"
        "    (void)Windowed; (void)pDisplayMode;\n"
        "  }\n\n\n"
        "  void D3D11SwapChain::DestroyFrameLatencyEvent() {")

# std::exchange without <utility> (same windows.h dependency).
replace("src/d3d10/d3d10_multithread.cpp",
        '#include "d3d10_device.h"\n',
        '#include "d3d10_device.h"\n\n#include <utility>\n')

# ---- ARM64: no x86 intrinsics (same patches as prepare.py) -----------------
replace("src/util/util_bit.h", "#pragma once", "#pragma once\n#include <cstdint>")
replace("src/util/util_bit.h", "#ifndef _MSC_VER",
        "#if defined(__i386__) || defined(__x86_64__)\n#ifndef _MSC_VER")
replace("src/util/util_bit.h", '#include "util_likely.h"',
        '#endif // x86 intrinsics\n#include "util_likely.h"')
replace("src/util/util_bit.h",
        "#elif defined(__GNUC__) || defined(__clang__)\n    uint32_t res;",
        "#elif defined(__aarch64__) || defined(__arm__)\n"
        "    return n ? __builtin_ctz(n) : 32;\n"
        "    #elif defined(__GNUC__) || defined(__clang__)\n    uint32_t res;")
replace("src/util/util_bit.h",
        "#if defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER)",
        "#if defined(__i386__) || defined(__x86_64__)")
replace("src/util/sync/sync_spinlock.h", "_mm_pause();",
        '#if defined(__aarch64__) || defined(__arm__)\n'
        '        asm volatile("yield");\n#else\n        _mm_pause();\n#endif')
replace("src/util/util_vector.h",
        "    __m128 value = _mm_load_ps(a.data);",
        "#if defined(__aarch64__) || defined(__arm__)\n"
        "    for (unsigned i = 0; i < 4; ++i) result.data[i] = a.data[i] == a.data[i] ? a.data[i] : 0.0f;\n"
        "#else\n    __m128 value = _mm_load_ps(a.data);")
replace("src/util/util_vector.h", "    _mm_store_ps(result.data, value);",
        "    _mm_store_ps(result.data, value);\n#endif")

# ---- logging: everything through one host hook (logcat / runtime log) ------
# Deduplicate high-frequency identical warn/err lines before writing so
# logs stay compact (same patch as prepare.py).
replace("src/util/log/log.cpp", '#include "log.h"\n',
        '#include "log.h"\n#include <unordered_map>\n'
        'extern "C" __attribute__((weak)) void hp_dxvk_log(int level, const char* line);\n')
replace("src/util/log/log.cpp",
        "        std::cerr << prefix << line << std::endl;\n",
        "        if (level >= LogLevel::Warn) {\n"
        "          static std::unordered_map<std::string, uint32_t> s_seen;\n"
        "          auto it = s_seen.find(line);\n"
        "          uint32_t cnt = (it != s_seen.end()) ? ++it->second : (s_seen.size() < 256 ? (s_seen[line] = 1) : 1);\n"
        "          if (cnt > 6) continue;\n"
        "          if (cnt == 6) line += \" (further identical messages suppressed)\";\n"
        "        }\n"
        "        std::cerr << prefix << line << std::endl;\n"
        "        if (hp_dxvk_log) hp_dxvk_log(int(level), line.c_str());\n")

# ---- d3d11 and dxgi live in one library here: one logger instance ----------
replace("src/dxgi/dxgi_main.cpp",
        '  Logger Logger::s_instance("dxgi.log");\n',
        '  // logger instance: see d3d11_main.cpp (single library)\n')

# ---- custom Vulkan driver hook (libadrenotools / PanVK ICD) ----------------
# 1.7.2's loader calls the linked vkGetInstanceProcAddr directly; make
# it settable by the host exactly like prepare.py does for 1.9.2, so
# the selected custom driver (FristOneRR/rc17/Turnip) is what creates
# the instance instead of the system loader.
replace("src/vulkan/vulkan_loader.cpp",
        "  static const PFN_vkGetInstanceProcAddr GetInstanceProcAddr = vkGetInstanceProcAddr;\n",
        "  static PFN_vkGetInstanceProcAddr GetInstanceProcAddr = vkGetInstanceProcAddr;\n"
        "  extern \"C\" void dxvkAndroidSetInstanceProcAddr(void* entry) {\n"
        "    if (entry) GetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(entry);\n"
        "  }\n")

# ---- presenter: HP WSI surface + generation tracking + MAX3 cap ------------
# The 1.7.2 presenter API itself is untouched (fence-carrying
# PresenterSync, acquireNextImage(signal, fence, index),
# presentImage(wait)); only createSurface() stops calling
# vkCreateWin32SurfaceKHR and routes to wsi::createSurface
# (hp_wsi_172.cpp). ResizeBuffers/resolution/swapchain creation
# semantics are upstream's; the only swapchain-count change is the
# owner-authorized HP_SWAPCHAIN_MAX3 gate in pickImageCount, same
# point as the other backends.
PH = "src/vulkan/vulkan_presenter.h"
PC = "src/vulkan/vulkan_presenter.cpp"
replace(PH,
        "    bool hasSwapChain() const {\n      return m_swapchain;\n    }\n",
        "    bool hasSwapChain() const {\n      return m_swapchain;\n    }\n\n"
        "    bool surfaceStale() const;\n")
replace(PH,
        "    uint32_t m_imageIndex = 0;\n",
        "    uint64_t m_surfaceGen = 0;\n    uint32_t m_imageIndex = 0;\n")
replace(PC,
        '#include "vulkan_presenter.h"\n',
        '#include "vulkan_presenter.h"\n\n'
        '#include <cstdlib>\n\n'
        '#include "../wsi/wsi_presenter.h"\n\n'
        'extern "C" __attribute__((weak)) uint64_t hp_wsi_surface_gen(void);\n')
replace(PC,
        "    // As of Wine 5.9, winevulkan provides this extension, but does\n"
        "    // not filter the pNext chain for VkSwapchainCreateInfoKHR properly\n"
        "    // before passing it to the Linux sude, which breaks RenderDoc.\n"
        "    if (::GetModuleHandle(\"winevulkan.dll\")) {\n"
        "      Logger::warn(\"winevulkan detected, disabling exclusive fullscreen support\");\n"
        "      m_device.features.fullScreenExclusive = false;\n"
        "    }\n",
        "    // hp: no winevulkan/fullscreen-exclusive on Android WSI\n"
        "    m_device.features.fullScreenExclusive = false;\n")
replace(PC,
        "  PresenterInfo Presenter::info() const {\n",
        "  bool Presenter::surfaceStale() const {\n"
        "    return hp_wsi_surface_gen && m_surfaceGen != hp_wsi_surface_gen();\n"
        "  }\n\n"
        "  PresenterInfo Presenter::info() const {\n")
# Recreate the surface when the ANativeWindow changed (background/
# resume): upstream only recreates on VK_ERROR_SURFACE_LOST_KHR, which
# Adreno/Mali do not reliably return before vkCreateSwapchainKHR fails.
replace(PC,
        "  VkResult Presenter::recreateSwapChain(const PresenterDesc& desc) {\n"
        "    if (m_swapchain)\n"
        "      destroySwapchain();\n",
        "  VkResult Presenter::recreateSwapChain(const PresenterDesc& desc) {\n"
        "    if (m_swapchain)\n"
        "      destroySwapchain();\n\n"
        "#ifdef __ANDROID__\n"
        "    if (m_surface && surfaceStale()) {\n"
        "      destroySurface();\n"
        "      m_surface = VK_NULL_HANDLE;\n"
        "    }\n"
        "    if (!m_surface) {\n"
        "      VkResult sr = createSurface();\n"
        "      if (sr != VK_SUCCESS) {\n"
        "        m_info.imageCount = 0;\n"
        "        m_info.format     = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };\n"
        "        return sr == VK_ERROR_SURFACE_LOST_KHR ? VK_SUCCESS : sr;\n"
        "      }\n"
        "    }\n"
        "#endif\n")
replace(PC,
        "    if ((status = m_vkd->vkCreateSwapchainKHR(m_vkd->device(),\n"
        "        &swapInfo, nullptr, &m_swapchain)) != VK_SUCCESS)\n"
        "      return status;\n",
        "    if ((status = m_vkd->vkCreateSwapchainKHR(m_vkd->device(),\n"
        "        &swapInfo, nullptr, &m_swapchain)) != VK_SUCCESS) {\n"
        "#ifdef __ANDROID__\n"
        "      if (status == VK_ERROR_SURFACE_LOST_KHR || status == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {\n"
        "        m_info.imageCount = 0;\n"
        "        m_info.format     = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };\n"
        "        return VK_SUCCESS;\n"
        "      }\n"
        "#endif\n"
        "      return status;\n"
        "    }\n")
replace(PC,
        """  VkResult Presenter::createSurface() {
    HINSTANCE instance = reinterpret_cast<HINSTANCE>(
      GetWindowLongPtr(m_window, GWLP_HINSTANCE));
    
    VkWin32SurfaceCreateInfoKHR info;
    info.sType      = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    info.pNext      = nullptr;
    info.flags      = 0;
    info.hinstance  = instance;
    info.hwnd       = m_window;
    
    VkResult status = m_vki->vkCreateWin32SurfaceKHR(
      m_vki->instance(), &info, nullptr, &m_surface);
""",
        """  VkResult Presenter::createSurface() {
    if (hp_wsi_surface_gen)
      m_surfaceGen = hp_wsi_surface_gen();

    VkResult status = wsi::createSurface(m_window, m_vki, &m_surface);
""")
# HP_SWAPCHAIN_MAX3=1 (owner-authorized 2026-12-17, this point only;
# same gate as the other backends): cap image count at 3,
# present-mode selection untouched. Vulkan floor: count must stay
# >= caps.minImageCount, so the cap is skipped+logged when that is > 3.
replace(PC,
        """    if (count > caps.maxImageCount && caps.maxImageCount != 0)
      count = caps.maxImageCount;
    
    return count;""",
        """    if (count > caps.maxImageCount && caps.maxImageCount != 0)
      count = caps.maxImageCount;

    {
      const char* hp_sc = std::getenv("HP_SWAPCHAIN_MAX3");
      bool hp_max3 = hp_sc && hp_sc[0] == '1' && hp_sc[1] == '\\0';
      uint32_t hp_before = count;
      if (hp_max3 && count > 3u && caps.minImageCount <= 3u)
        count = 3u;
      Logger::info(str::format("Presenter: swapchain image count min=", caps.minImageCount,
        " requested=", hp_before, " final=", count,
        " max3=", hp_max3 ? "on(HP_SWAPCHAIN_MAX3=1)" : "off",
        (hp_max3 && caps.minImageCount > 3u) ? " cap_skipped=minImageCount>3" : ""));
    }

    return count;""")

# ---- d3d11 swapchain: SUBOPTIMAL tolerance + stale surface -----------------
# Android presents landscape images as SUBOPTIMAL every frame
# (preTransform mismatch); upstream 1.7.2 SynchronizePresent recreates
# the swapchain on any non-SUCCESS present status.
SW = "src/d3d11/d3d11_swapchain.cpp"
replace(SW,
        "    VkResult status = m_device->waitForSubmission(&m_presentStatus);\n"
        "    \n"
        "    if (status != VK_SUCCESS)\n"
        "      RecreateSwapChain(m_vsync);",
        "    VkResult status = m_device->waitForSubmission(&m_presentStatus);\n"
        "    if ((status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)\n"
        "        || !m_presenter->hasSwapChain() || m_presenter->surfaceStale())\n"
        "      RecreateSwapChain(m_vsync);")

# ---- Win32 waitable objects through the host runtime -----------------------
# Frame-latency waitable object: upstream CreateEvent(auto-reset,
# initially signaled) + Win32Fence::setEvent. The guest waits on the
# handle through the recompiled runtime, so it is a host semaphore
# (initial count 1, same as the 1.9.2 backend), raised by
# SetFrameLatency when the latency grows; HP_FRAME_LATENCY sets a
# minimum. Flush1's event goes through Win32Fence too.
HOOKS = ('#include <cstdint>\n'
         'extern "C" void* hp_dxvk_sem_create(uint32_t initial, uint32_t max);\n'
         'extern "C" void hp_dxvk_sem_release(void* h);\n'
         'extern "C" void hp_dxvk_event_set(void* h);\n'
         'extern "C" void hp_dxvk_handle_close(void* h);\n')
replace(SW, '#include "d3d11_swapchain.h"\n',
        '#include "d3d11_swapchain.h"\n#include <cstdlib>\n' + HOOKS, 1)
replace(SW,
        "    if (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)\n"
        "      m_frameLatencyEvent = CreateEvent(nullptr, false, true, nullptr);",
        "    if (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {\n"
        "      if (const char* hpMin = getenv(\"HP_FRAME_LATENCY\"))\n"
        "        m_frameLatency = std::max<uint32_t>(m_frameLatency, uint32_t(std::atoi(hpMin)));\n"
        "      m_frameLatencyEvent = hp_dxvk_sem_create(1, 16);\n"
        "    }")
replace(SW,
        "  void D3D11SwapChain::DestroyFrameLatencyEvent() {\n"
        "    CloseHandle(m_frameLatencyEvent);\n  }",
        "  void D3D11SwapChain::DestroyFrameLatencyEvent() {\n"
        "    if (m_frameLatencyEvent) hp_dxvk_handle_close(m_frameLatencyEvent);\n"
        "    m_frameLatencyEvent = nullptr;\n  }")
replace(SW,
        "  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetFrameLatency(\n"
        "          UINT                      MaxLatency) {\n"
        "    if (MaxLatency == 0 || MaxLatency > DXGI_MAX_SWAP_CHAIN_BUFFERS)\n"
        "      return DXGI_ERROR_INVALID_CALL;\n\n"
        "    m_frameLatency = MaxLatency;",
        "  HRESULT STDMETHODCALLTYPE D3D11SwapChain::SetFrameLatency(\n"
        "          UINT                      MaxLatency) {\n"
        "    if (MaxLatency == 0 || MaxLatency > DXGI_MAX_SWAP_CHAIN_BUFFERS)\n"
        "      return DXGI_ERROR_INVALID_CALL;\n\n"
        "    if (const char* hpMin = getenv(\"HP_FRAME_LATENCY\"))\n"
        "      MaxLatency = std::max<UINT>(MaxLatency, UINT(std::atoi(hpMin)));\n"
        "    if (m_frameLatencyEvent && MaxLatency > m_frameLatency) {\n"
        "      for (UINT i = m_frameLatency; i < MaxLatency; i++)\n"
        "        hp_dxvk_sem_release(m_frameLatencyEvent);\n"
        "    }\n"
        "    m_frameLatency = MaxLatency;")
replace("src/util/sync/sync_signal_win32.h",
        '#include "../com/com_include.h"\n',
        '#include "../com/com_include.h"\n\n'
        'extern "C" void hp_dxvk_event_set(void* h);\n')
replace_all("src/util/sync/sync_signal_win32.h",
            "          SetEvent(i->first);",
            "          hp_dxvk_event_set(i->first);", expected=1)
replace_all("src/util/sync/sync_signal_win32.h",
            "        SetEvent(event);",
            "        hp_dxvk_event_set(event);", expected=1)

# ---- GetFrameStatistics: a real SyncQPCTime (grafted native swapchain) ----
DS = "src/dxgi/dxgi_swapchain.cpp"
replace(DS, '#include "dxgi_swapchain.h"\n',
        '#include "dxgi_swapchain.h"\n\nextern "C" uint64_t w64_qpc(void);\n', 1)
replace(DS,
        "    pStats->PresentRefreshCount = 0;\n"
        "    pStats->SyncRefreshCount = 0;\n"
        "#ifdef _WIN32\n"
        "    QueryPerformanceCounter(&pStats->SyncQPCTime);\n"
        "#endif\n",
        "    pStats->PresentRefreshCount = m_presentCount;\n"
        "    pStats->SyncRefreshCount = m_presentCount;\n"
        "#ifdef _WIN32\n"
        "    QueryPerformanceCounter(&pStats->SyncQPCTime);\n"
        "#else\n"
        "    pStats->SyncQPCTime.QuadPart = int64_t(w64_qpc());\n"
        "#endif\n")

# ---- memory: 32 MiB chunks + free empty chunks (same as prepare.py) --------
# 128 MiB chunks per memory type cost hundreds of MB on a phone where
# GPU memory is system memory; empty chunks are freed keeping one
# spare per memory type so loading peaks do not stay resident.
MH = "src/dxvk/dxvk_memory.h"
replace(MH,
        "    void free(\n            VkDeviceSize  offset,\n            VkDeviceSize  length);\n    \n  private:\n    \n    struct FreeSlice {",
        "    void free(\n            VkDeviceSize  offset,\n            VkDeviceSize  length);\n\n"
        "    /** hp: true when nothing in the chunk is allocated */\n"
        "    bool isEmpty() const {\n"
        "      return m_freeList.size() == 1 && m_freeList[0].offset == 0 && m_freeList[0].length == m_memory.memSize;\n"
        "    }\n    \n  private:\n    \n    struct FreeSlice {")
MC = "src/dxvk/dxvk_memory.cpp"
replace(MC,
        "          VkDeviceSize          length) {\n    chunk->free(offset, length);\n  }",
        "          VkDeviceSize          length) {\n    chunk->free(offset, length);\n\n"
        "    if (chunk->isEmpty()) {\n"
        "      uint32_t empty = 0;\n"
        "      for (const auto& c : type->chunks)\n"
        "        empty += c->isEmpty() ? 1 : 0;\n"
        "      if (empty > 1) {\n"
        "        for (auto i = type->chunks.begin(); i != type->chunks.end(); i++) {\n"
        "          if (i->ptr() == chunk) { type->chunks.erase(i); break; }   // the destructor frees the device memory\n"
        "        }\n"
        "      }\n"
        "    }\n  }")
replace(MC, '#include "dxvk_device.h"\n',
        '#include <cstdlib>\n\n#include "dxvk_device.h"\n', 1)
replace(MC,
        "    // Default to a chunk size of 128 MiB\n    VkDeviceSize chunkSize = 128 << 20;\n",
        "    // hp: 32 MiB chunks (HP_DXVK_CHUNK_MB)\n    VkDeviceSize chunkSize = 32 << 20;\n"
        "    std::string hpChunk = env::getEnvVar(\"HP_DXVK_CHUNK_MB\");\n"
        "    if (!hpChunk.empty() && std::atoi(hpChunk.c_str()) > 0)\n"
        "      chunkSize = VkDeviceSize(std::atoi(hpChunk.c_str())) << 20;\n")

# ---- persistent VkPipelineCache in its OWN cache dir -----------------------
# Upstream 1.7.2 creates an empty VkPipelineCache every launch (the
# graphics/compute pipeline sites already pass m_cache->handle(), the
# meta pipelines pass VK_NULL_HANDLE). Persist it to
# DXVK_STATE_CACHE_PATH/vk_pipeline.cache (dxvk172_cache, never mixed
# with the other backends) with the same load/save discipline as
# prepare.py, and wire the meta sites through a global handle accessor
# so every vkCreate*Pipelines site is cached (sweep below is fatal).
PCH = "src/dxvk/dxvk_pipecache.h"
PCC = "src/dxvk/dxvk_pipecache.cpp"
replace(PCH, "#include <fstream>\n", "#include <fstream>\n#include <mutex>\n")
replace(PCH,
        "    VkPipelineCache handle() const {\n      return m_handle;\n    }\n",
        "    VkPipelineCache handle() const {\n      return m_handle;\n    }\n\n"
        "    void noteCompiled();\n"
        "    void saveToDisk();\n")
replace(PCH,
        "    Rc<vk::DeviceFn>        m_vkd;\n    VkPipelineCache         m_handle;\n",
        "    Rc<vk::DeviceFn>        m_vkd;\n    VkPipelineCache         m_handle;\n"
        "    std::string             m_path;\n"
        "    std::mutex              m_saveMu;\n"
        "    std::atomic<uint32_t>   m_dirty{0};\n"
        "    std::atomic<bool>       m_anyCompiled{false};\n"
        "    std::atomic<int64_t>    m_lastSaveMs{0};\n"
        "    std::atomic<bool>       m_saving{false};\n")
replace(PCC,
        '#include "dxvk_pipecache.h"\n\nnamespace dxvk {',
        '#include "dxvk_pipecache.h"\n'
        '#include <cerrno>\n#include <cstdio>\n#include <cstring>\n#include <mutex>\n'
        '#include <thread>\n#include <vector>\n#include <fcntl.h>\n#include <unistd.h>\n\n'
        'namespace dxvk {\n'
        '  static std::mutex g_hpPipeCacheMu;\n'
        '  static DxvkPipelineCache* g_hpPipeCache = nullptr;\n'
        '}\n'
        'extern "C" void hp_dxvk_save_pipeline_cache(void) {\n'
        '  std::lock_guard<std::mutex> l(dxvk::g_hpPipeCacheMu);\n'
        '  if (dxvk::g_hpPipeCache) dxvk::g_hpPipeCache->saveToDisk();\n'
        '}\n'
        'extern "C" VkPipelineCache hp_dxvk_pipeline_cache_handle(void) {\n'
        '  std::lock_guard<std::mutex> l(dxvk::g_hpPipeCacheMu);\n'
        '  return dxvk::g_hpPipeCache ? dxvk::g_hpPipeCache->handle() : VK_NULL_HANDLE;\n'
        '}\n\n'
        'namespace dxvk {')
replace(PCC,
        "    info.initialDataSize  = 0;\n    info.pInitialData     = nullptr;\n    \n"
        "    if (m_vkd->vkCreatePipelineCache(m_vkd->device(),\n"
        "        &info, nullptr, &m_handle) != VK_SUCCESS)\n"
        "      throw DxvkError(\"DxvkPipelineCache: Failed to create cache\");\n  }",
        r"""    std::vector<char> blob;
    std::string dir = env::getEnvVar("DXVK_STATE_CACHE_PATH");
    long fileLen = 0;
    int loadErrno = 0;
    const char* reason = dir.empty() ? "no_path" : "absent";
    if (!dir.empty()) {
      m_path = dir + (*dir.rbegin() == '/' ? "" : "/") + "vk_pipeline.cache";
      errno = 0;
      FILE* in = std::fopen(m_path.c_str(), "rb");
      if (!in) {
        loadErrno = errno;
        reason = loadErrno == ENOENT ? "absent" : "open_error";
      } else {
        if (std::fseek(in, 0, SEEK_END) == 0) {
          long sz = std::ftell(in);
          fileLen = sz > 0 ? sz : 0;
          if (sz <= 0) {
            reason = "empty";
          } else if (sz > (64l << 20)) {
            reason = "too_big";
          } else {
            std::rewind(in);
            blob.resize(size_t(sz));
            if (std::fread(blob.data(), 1, blob.size(), in) != blob.size()) {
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
        std::fclose(in);
      }
    }
    info.initialDataSize  = blob.size();
    info.pInitialData     = blob.empty() ? nullptr : blob.data();
    VkResult vr = m_vkd->vkCreatePipelineCache(m_vkd->device(), &info, nullptr, &m_handle);
    if (vr != VK_SUCCESS) {
      Logger::warn(str::format("DXVK-172: VkPipelineCache create failed vr=", int(vr),
        " path=", m_path, " file_len=", fileLen, " blob_len=", blob.size(), " reason=", reason));
      info.initialDataSize = 0; info.pInitialData = nullptr;
      if (m_vkd->vkCreatePipelineCache(m_vkd->device(), &info, nullptr, &m_handle) != VK_SUCCESS)
        throw DxvkError("DxvkPipelineCache: Failed to create cache");
      Logger::warn(str::format("DXVK-172: loaded VkPipelineCache (0 KB) path=", m_path,
        " reason=rejected_saved_blob"));
    } else {
      Logger::warn(str::format("DXVK-172: loaded VkPipelineCache (", blob.size() >> 10,
        " KB) path=", m_path, " file_len=", fileLen, " reason=", reason,
        " errno=", loadErrno, loadErrno ? std::strerror(loadErrno) : ""));
    }
    std::lock_guard<std::mutex> l(g_hpPipeCacheMu);
    g_hpPipeCache = this;
  }

  void DxvkPipelineCache::noteCompiled() {
    if (m_path.empty()) return;
    m_anyCompiled.store(true, std::memory_order_relaxed);
    uint32_t d = m_dirty.fetch_add(1, std::memory_order_relaxed) + 1;
    if (d < 32) return;
    auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      dxvk::high_resolution_clock::now().time_since_epoch()).count();
    int64_t prev = m_lastSaveMs.load(std::memory_order_relaxed);
    if (nowMs - prev < 15000) return;
    if (!m_lastSaveMs.compare_exchange_strong(prev, nowMs)) return;
    m_dirty.store(0, std::memory_order_relaxed);
    if (m_saving.exchange(true)) return;
    Rc<DxvkPipelineCache> self(this);
    std::thread([self] () {
      self->saveToDisk();
      self->m_saving.store(false);
    }).detach();
  }

  void DxvkPipelineCache::saveToDisk() {
    if (m_path.empty() || !m_handle) {
      Logger::warn(str::format("DXVK-172: VkPipelineCache save skipped reason=",
        m_path.empty() ? "no_path" : "no_cache_handle", " path=", m_path));
      return;
    }
    if (!m_anyCompiled.load(std::memory_order_relaxed)) {
      Logger::warn(str::format("DXVK-172: VkPipelineCache save skipped reason=no_new_compiles path=", m_path));
      return;
    }
    std::lock_guard<std::mutex> sl(m_saveMu);
    size_t sz = 0;
    VkResult vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_handle, &sz, nullptr);
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("DXVK-172: VkPipelineCache save failed stage=getdata_size vr=", int(vr),
        " sz=", sz, " path=", m_path));
      return;
    }
    std::vector<char> buf(sz);
    vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_handle, &sz, buf.data());
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("DXVK-172: VkPipelineCache save failed stage=getdata vr=", int(vr),
        " sz=", sz, " path=", m_path));
      return;
    }
    std::string tmp = m_path + ".tmp";
    errno = 0;
    FILE* out = std::fopen(tmp.c_str(), "wb");
    if (!out) {
      int e = errno;
      Logger::warn(str::format("DXVK-172: VkPipelineCache save failed stage=fopen path=", tmp,
        " errno=", e, " ", std::strerror(e)));
      return;
    }
    bool ok = (std::fwrite(buf.data(), 1, sz, out) == sz);
    const char* stage = "fwrite";
    if (ok && std::fflush(out) != 0) { ok = false; stage = "fflush"; }
    if (ok && ::fsync(::fileno(out)) != 0) { ok = false; stage = "fsync"; }
    int saveErrno = errno;
    if (std::fclose(out) != 0 && ok) { ok = false; stage = "fclose"; saveErrno = errno; }
    if (!ok) {
      std::remove(tmp.c_str());
      Logger::warn(str::format("DXVK-172: VkPipelineCache save failed stage=", stage,
        " path=", tmp, " errno=", saveErrno, " ", std::strerror(saveErrno)));
      return;
    }
    if (std::rename(tmp.c_str(), m_path.c_str()) != 0) {
      int e = errno;
      std::remove(tmp.c_str());
      Logger::warn(str::format("DXVK-172: VkPipelineCache save failed stage=rename path=", m_path,
        " errno=", e, " ", std::strerror(e)));
      return;
    }
    std::string parent = m_path.substr(0, m_path.find_last_of('/'));
    int dfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
    Logger::warn(str::format("DXVK-172: VkPipelineCache saved (", sz >> 10, " KB) path=", m_path));
  }""")
replace(PCC,
        "  DxvkPipelineCache::~DxvkPipelineCache() {\n"
        "    m_vkd->vkDestroyPipelineCache(\n      m_vkd->device(), m_handle, nullptr);\n  }",
        "  DxvkPipelineCache::~DxvkPipelineCache() {\n"
        "    { std::lock_guard<std::mutex> l(g_hpPipeCacheMu);\n"
        "      if (g_hpPipeCache == this) g_hpPipeCache = nullptr; }\n"
        "    saveToDisk();\n"
        "    m_vkd->vkDestroyPipelineCache(\n      m_vkd->device(), m_handle, nullptr);\n  }")
# noteCompiled on the two main pipeline sites (already cache-wired
# upstream) so the periodic save actually fires.
replace("src/dxvk/dxvk_graphics.cpp",
        "    if (Logger::logLevel() <= LogLevel::Debug) {\n"
        "      t1 = dxvk::high_resolution_clock::now();\n"
        "      auto td = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0);\n"
        "      Logger::debug(str::format(\"DxvkGraphicsPipeline: Finished in \", td.count(), \" ms\"));\n"
        "    }",
        "    m_pipeMgr->m_cache->noteCompiled();\n\n"
        "    if (Logger::logLevel() <= LogLevel::Debug) {\n"
        "      t1 = dxvk::high_resolution_clock::now();\n"
        "      auto td = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0);\n"
        "      Logger::debug(str::format(\"DxvkGraphicsPipeline: Finished in \", td.count(), \" ms\"));\n"
        "    }")
replace("src/dxvk/dxvk_compute.cpp",
        "    if (Logger::logLevel() <= LogLevel::Debug) {\n"
        "      t1 = dxvk::high_resolution_clock::now();\n"
        "      auto td = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0);\n"
        "      Logger::debug(str::format(\"DxvkComputePipeline: Finished in \", td.count(), \" ms\"));\n"
        "    }",
        "    m_pipeMgr->m_cache->noteCompiled();\n\n"
        "    if (Logger::logLevel() <= LogLevel::Debug) {\n"
        "      t1 = dxvk::high_resolution_clock::now();\n"
        "      auto td = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0);\n"
        "      Logger::debug(str::format(\"DxvkComputePipeline: Finished in \", td.count(), \" ms\"));\n"
        "    }")
# Wire the meta pipeline sites (VK_NULL_HANDLE upstream) through the
# global cache handle; exact counts for v1.7.2.
for _meta, _old, _new in (
    ("src/dxvk/dxvk_meta_blit.cpp",
     "    if (m_vkd->vkCreateGraphicsPipelines(m_vkd->device(), VK_NULL_HANDLE, 1, &info, nullptr, &result) != VK_SUCCESS)",
     "    if (m_vkd->vkCreateGraphicsPipelines(m_vkd->device(), hp_dxvk_pipeline_cache_handle(), 1, &info, nullptr, &result) != VK_SUCCESS)"),
    ("src/dxvk/dxvk_meta_copy.cpp",
     "    if (m_vkd->vkCreateGraphicsPipelines(m_vkd->device(), VK_NULL_HANDLE, 1, &info, nullptr, &result) != VK_SUCCESS)",
     "    if (m_vkd->vkCreateGraphicsPipelines(m_vkd->device(), hp_dxvk_pipeline_cache_handle(), 1, &info, nullptr, &result) != VK_SUCCESS)"),
    ("src/dxvk/dxvk_meta_resolve.cpp",
     "    if (m_vkd->vkCreateGraphicsPipelines(m_vkd->device(), VK_NULL_HANDLE, 1, &info, nullptr, &result) != VK_SUCCESS)",
     "    if (m_vkd->vkCreateGraphicsPipelines(m_vkd->device(), hp_dxvk_pipeline_cache_handle(), 1, &info, nullptr, &result) != VK_SUCCESS)"),
    ("src/dxvk/dxvk_meta_clear.cpp",
     "      m_vkd->device(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &result);",
     "      m_vkd->device(), hp_dxvk_pipeline_cache_handle(), 1, &pipeInfo, nullptr, &result);"),
    ("src/dxvk/dxvk_meta_pack.cpp",
     "      m_vkd->device(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &result);",
     "      m_vkd->device(), hp_dxvk_pipeline_cache_handle(), 1, &pipeInfo, nullptr, &result);"),
):
    replace_all(_meta, _old, _new, expected=1)
    # declaration for the accessor, right after the first include
    _f = args.output / _meta
    if _f.is_file():
        _t = _f.read_text()
        _first = _t.split("\n", 1)[0] + "\n"
        _t = _t.replace(_first, _first +
                        'extern "C" VkPipelineCache hp_dxvk_pipeline_cache_handle(void);\n', 1)
        _f.write_text(_t)

# GDI surface (CI run 50409224182 link failure, 1.0.13/code 85): the
# CMakeLists for this backend excludes d3d11_gdi.cpp/util_gdi.cpp, same
# as the 1.9.2 backend, but upstream D3D11DXGISurface creates/uses
# D3D11GDISurface unguarded, so ctor/dtor/Acquire/Release were undefined
# at link. dxvk-native guards exactly these four call sites with
# #ifndef DXVK_NATIVE (its meson only adds d3d11_gdi.cpp to non-native
# builds); replicate that diff, same as prepare_1103.py patch 9.
# m_gdiSurface then stays nullptr and GetDC/ReleaseDC return
# DXGI_ERROR_INVALID_CALL, the native behaviour.
replace("src/d3d11/d3d11_texture.cpp",
        "    if (pTexture->Desc()->MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE)\n"
        "      m_gdiSurface = new D3D11GDISurface(m_resource, 0);\n",
        "#ifndef DXVK_NATIVE\n"
        "    if (pTexture->Desc()->MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE)\n"
        "      m_gdiSurface = new D3D11GDISurface(m_resource, 0);\n"
        "#endif\n")
replace("src/d3d11/d3d11_texture.cpp",
        "  D3D11DXGISurface::~D3D11DXGISurface() {\n"
        "    if (m_gdiSurface)\n"
        "      delete m_gdiSurface;\n"
        "  }\n",
        "  D3D11DXGISurface::~D3D11DXGISurface() {\n"
        "#ifndef DXVK_NATIVE\n"
        "    if (m_gdiSurface)\n"
        "      delete m_gdiSurface;\n"
        "#endif\n"
        "  }\n")
replace("src/d3d11/d3d11_texture.cpp",
        "    if (!m_gdiSurface)\n"
        "      return DXGI_ERROR_INVALID_CALL;\n"
        "    \n"
        "    return m_gdiSurface->Acquire(Discard, phdc);\n",
        "#ifndef DXVK_NATIVE\n"
        "    if (m_gdiSurface)\n"
        "      return m_gdiSurface->Acquire(Discard, phdc);\n"
        "#endif\n"
        "    \n"
        "    return DXGI_ERROR_INVALID_CALL;\n")
replace("src/d3d11/d3d11_texture.cpp",
        "    if (!m_gdiSurface)\n"
        "      return DXGI_ERROR_INVALID_CALL;\n"
        "\n"
        "    return m_gdiSurface->Release(pDirtyRect);\n",
        "#ifndef DXVK_NATIVE\n"
        "    if (m_gdiSurface)\n"
        "      return m_gdiSurface->Release(pDirtyRect);\n"
        "#endif\n"
        "\n"
        "    return DXGI_ERROR_INVALID_CALL;\n")


# Final sweep: no vkCreate*Pipelines site may still pass VK_NULL_HANDLE
# as the pipeline cache (same guard as prepare_271.py).
_unwired = []
for _cpp in sorted((args.output / "src" / "dxvk").rglob("*.cpp")):
    for _ln, _line in enumerate(_cpp.read_text(errors="ignore").splitlines(), 1):
        if re.search(r"vkCreate(Graphics|Compute)Pipelines\b", _line) and "VK_NULL_HANDLE" in _line:
            _unwired.append(f"{_cpp.relative_to(args.output)}:{_ln}: {_line.strip()}")
if _unwired:
    FAILURES.append("unwired vkCreate*Pipelines call-site(s):\n  "
                    + "\n  ".join(_unwired))

if FAILURES:
    print(f"[dxvk-172] {len(FAILURES)} anchor failure(s):", file=sys.stderr)
    for _f in FAILURES:
        print("  " + _f, file=sys.stderr)
    sys.exit(1)
print("[dxvk-172] pipeline-cache call-site check: all vkCreate*Pipelines wired")

sha = hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest()
(args.output / "PREPARE_172_SHA256").write_text(sha + "\n")
print(f"[dxvk-172] prepared {args.output} cleanly (sha={sha[:12]})")
