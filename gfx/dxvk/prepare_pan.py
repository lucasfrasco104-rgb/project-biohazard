"""Prepare panDXVK v1.10.3-panVK.5 (isygold/panDXVK, zlib) for ARM64
Android: backend "1.10 Mali" (libhp_dxvk_pan.so), an optional test
backend. The default stays DXVK 3.2.1 + FristOneRR, fallback 2.6.9;
nothing is removed and this backend is never the default/preset.

  prepare_pan.py <panDXVK checkout> <output dir> [dxvk-native checkout]

Source is pinned and compiled from source -- never a prebuilt binary:
isygold/panDXVK tag v1.10.3-panVK.5, commit
3b5becc02e39d4c0883be2a12c982dec39237c93 (verified with git ls-remote;
the tag ref points straight at that commit), fetched by
tools/fetch_deps.sh into third_party/dxvk-pan. License: zlib/libpng
(see THIRD_PARTY_NOTICES.md). panDXVK is based on DXVK v1.10.3 (via
dxvk-sarek) and adds a BC1-BC7 -> ASTC 4x4 CPU transcode for PanVK/Mali
(vendor 0x13B5 without textureCompressionBC; PANDXVK_FORCE_TRANSCODE=1
forces it). Benefit here is doubtful and unproven: on this phone the
3.2.1 default already renders, and the transcode is per-texture CPU
decode+encode work -- see PANDXVK_REPORT.md.

The native layer is grafted from dxvk-native exactly as in
prepare_1103.py (same graft list, same patch set: project async
pipeline compilation via DXVK_ASYNC, persistent pipeline cache, TBDR,
Mali/Adreno switches), with every anchor revalidated against the
pinned panDXVK tree. The panDXVK BC->ASTC code itself is untouched.

FATAL on any drift: a missing anchor/graft collects into FAILURES and
the script exits non-zero WITHOUT writing PREPARE_PAN_SHA256, so CMake
refuses the tree. ResizeBuffers/resolution/swapchain creation and
re7.exe are not touched; the five black-screen flags and the
re2jit-v8 cache are outside this script and unchanged.
"""
import argparse, hashlib, pathlib, shutil, subprocess, sys

PIN = "3b5becc02e39d4c0883be2a12c982dec39237c93"       # isygold/panDXVK v1.10.3-panVK.5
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
    raise SystemExit("Unexpected panDXVK revision: " + rev)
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
    """Copy one file/dir from the dxvk-native checkout over the 1.10.3 tree."""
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
           "src/util/platform/util_env_linux.cpp",
           "src/util/platform/util_luid_linux.cpp",
           "src/util/platform/util_string_linux.cpp",
           "src/util/platform/thread_native.cpp",
           # whole native files, interface unchanged 1.9.2 -> 1.10.3:
           "src/util/util_monitor.h", "src/util/util_monitor.cpp",
           "src/dxgi/dxgi_swapchain.h", "src/dxgi/dxgi_swapchain.cpp",
           "src/dxgi/dxgi_output.cpp",
           "src/dxgi/dxgi_monitor.h", "src/dxgi/dxgi_monitor.cpp",
           "src/vulkan/vulkan_presenter.cpp",
           "src/dxvk/dxvk_pipecache.h", "src/dxvk/dxvk_pipecache.cpp"):
    graft(_f)

here = pathlib.Path(__file__).parent
nfs = here / "include"
if not (nfs / "vulkan_android.h").is_file():
    nfs = here / ".." / ".." / "third_party" / "dxvk_android_include"
for h in ("vulkan_android.h", "vulkan_xlib.h"):
    shutil.copy2(nfs / h, args.output / "include/vulkan" / h)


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


# ---- native-ize the 1.10.3 files that still call Win32 directly ------------
# (dxgi_swapchain/dxgi_output/util_monitor/presenter came from dxvk-native
# above; these are the remaining upstream files with Win32 calls.)
# Upstream vulkan_loader.h defines VK_USE_PLATFORM_WIN32_KHR unconditionally
# (dxvk-native guards it with _WIN32 and includes vulkan_native.h instead),
# so vulkan.h pulls <windows.h> + vulkan_win32.h into every TU that reaches
# dxvk_include.h. The grafted native windows_base.h already provides HWND,
# HMONITOR, LPCWSTR and SECURITY_ATTRIBUTES for that header -- everything
# except HINSTANCE, which is the one type the 1.9.2 backend never needed
# (its loader never includes vulkan_win32.h). CI run 32 died on exactly
# that in com_guid.cpp, the TU that reaches vulkan.h before any directx
# header. Add the missing typedef next to its siblings instead of
# suppressing vulkan_win32.h: dxvk_extensions.h uses the extension-name
# macros only that header defines (VK_KHR_EXTERNAL_MEMORY_WIN32_*,
# VK_KHR_EXTERNAL_SEMAPHORE_WIN32_*, VK_EXT_FULL_SCREEN_EXCLUSIVE_*), and
# grafting dxvk-native's include/vulkan would not help either -- its
# vulkan.h/vulkan_win32.h are byte-identical to upstream's and its
# vulkan_core.h is the older 1.9.2 one.
replace("include/native/windows/windows_base.h",
        "typedef HANDLE HWND;\n",
        "typedef HANDLE HWND;\ntypedef HANDLE HINSTANCE;\n")
# CI run 33 + anti-repetition sweep of the whole compiled 1.10.3 tree
# (grep for Win32 APIs/types + syntax-compiling all 142 TUs of the CMake
# globs against the prepared tree). Findings, all in code that is new or
# changed since 1.9.2 -- the native layer provides Win32 *types* only, no
# functions and not even INVALID_HANDLE_VALUE:
# 1. util_fps_limiter.cpp (the run 33 failure): initialize() resolves
#    ntdll NtDelayExecution/NtQueryTimerResolution/NtSetTimerResolution via
#    GetModuleHandleW/GetProcAddress unguarded. dxvk-native guards exactly
#    this block with #ifdef _WIN32 and falls into the "1ms sleep
#    granularity" branch otherwise; replicate that diff byte for byte.
#    NtDelayExecution then stays nullptr, so sleep() uses
#    std::this_thread::sleep_for -- the native behaviour, no semantic
#    change to the limiter itself.
replace("src/util/util_fps_limiter.cpp",
        "  void FpsLimiter::initialize() {\n"
        "    HMODULE ntdll = ::GetModuleHandleW(L\"ntdll.dll\");\n",
        "  void FpsLimiter::initialize() {\n"
        "#ifdef _WIN32\n"
        "    HMODULE ntdll = ::GetModuleHandleW(L\"ntdll.dll\");\n")
replace("src/util/util_fps_limiter.cpp",
        "    } else {\n"
        "      // Assume 1ms sleep granularity by default\n",
        "    } else\n"
        "#endif\n"
        "    {\n"
        "      // Assume 1ms sleep granularity by default\n")
# 2. INVALID_HANDLE_VALUE is used unguarded across the shared-resource /
#    shared-fence code new in 1.10 (d3d11_device/fence/resource/texture,
#    dxvk_fence/image/memory) but defined nowhere in the native headers.
#    Same class of fix as HINSTANCE above: provide the missing macro.
replace("include/native/windows/windows_base.h",
        "typedef HANDLE HINSTANCE;\n",
        "typedef HANDLE HINSTANCE;\n"
        "#define INVALID_HANDLE_VALUE ((HANDLE)-1)\n")
# 3. DxvkFenceCreateInfo::sharedHandle and DxvkSharedHandleInfo::handle
#    exist only under #ifdef _WIN32 (a void* dummy otherwise), but the
#    .cpp files assign/read them unguarded (d3d11_fence, d3d11_texture,
#    dxvk_fence). Let the real member exist on DXVK_NATIVE too: the
#    import/export paths stay gated by the driver's external
#    semaphore/memory feature bits, which PanVK does not advertise for
#    Win32 handle types, so they degrade to the upstream warnings.
replace("src/dxvk/dxvk_fence.h",
        "#ifdef _WIN32\n"
        "      HANDLE          sharedHandle = INVALID_HANDLE_VALUE;\n",
        "#if defined(_WIN32) || defined(DXVK_NATIVE)\n"
        "      HANDLE          sharedHandle = INVALID_HANDLE_VALUE;\n")
replace("src/dxvk/dxvk_memory.h",
        "#ifdef _WIN32\n"
        "      HANDLE                             handle = INVALID_HANDLE_VALUE;\n",
        "#if defined(_WIN32) || defined(DXVK_NATIVE)\n"
        "      HANDLE                             handle = INVALID_HANDLE_VALUE;\n")
# 4. d3d11_annotation.cpp registers the annotation object with d3d9.dll
#    via LoadLibraryA/GetProcAddress (new in 1.10; dxvk-native has no
#    registration at all). No d3d9.dll on Android: make it a no-op, the
#    debug-label paths in BeginEvent/EndEvent/SetMarker are unaffected.
replace("src/d3d11/d3d11_annotation.cpp",
        "  static void RegisterUserDefinedAnnotation(IDXVKUserDefinedAnnotation* annotation) {\n",
        "  static void RegisterUserDefinedAnnotation(IDXVKUserDefinedAnnotation* annotation) {\n"
        "#ifdef DXVK_NATIVE\n"
        "    (void)annotation;  // hp: no d3d9.dll to register with on native\n"
        "#else\n")
replace("src/d3d11/d3d11_annotation.cpp",
        "    registrationFunction(annotation);\n"
        "  }\n",
        "    registrationFunction(annotation);\n"
        "#endif\n"
        "  }\n")
# 5. D3D11Fence::SetEventOnCompletion signals a guest event with SetEvent;
#    route it through the host hook like dxgi_adapter and Flush1 do.
replace("src/d3d11/d3d11_fence.cpp",
        '#include "d3d11_fence.h"\n#include "d3d11_device.h"\n',
        '#include "d3d11_fence.h"\n#include "d3d11_device.h"\n'
        'extern "C" void hp_dxvk_event_set(void* h);\n')
replace("src/d3d11/d3d11_fence.cpp",
        "      SetEvent(hEvent);",
        "      hp_dxvk_event_set(hEvent);")
# 6. ExportImageInfo closes the shared handle with CloseHandle. On native
#    the handle is always INVALID_HANDLE_VALUE (openKmtHandle stub above,
#    DxvkImage::sharedHandle's Win32 block compiled out), so there is
#    never anything to close -- same treatment as ntHandle in
#    d3d11_device.cpp below.
replace("src/d3d11/d3d11_texture.cpp",
        "    if (hSharedHandle != INVALID_HANDLE_VALUE)\n"
        "      CloseHandle(hSharedHandle);",
        "    // hp: no CloseHandle on native; hSharedHandle is always\n"
        "    // INVALID_HANDLE_VALUE here (see util_shared_res stub)")
# 7. Not Win32, found by the same sweep: the GPU_PROF patch below calls
#    m_cmd->cmdResetQueryPool(), which dxvk-native's DxvkCommandList has
#    but upstream 1.10.3 dropped (only host-side resetQuery() remains).
#    Restore the native method verbatim (init buffer + used-flag) so the
#    prof code keeps its 1.9.2 semantics.
replace("src/dxvk/dxvk_cmdlist.h",
        "    void cmdBeginDebugUtilsLabel(VkDebugUtilsLabelEXT *pLabelInfo);\n",
        "    void cmdResetQueryPool(\n"
        "            VkQueryPool             queryPool,\n"
        "            uint32_t                firstQuery,\n"
        "            uint32_t                queryCount) {\n"
        "      m_cmdBuffersUsed.set(DxvkCmdBuffer::InitBuffer);\n"
        "      \n"
        "      m_vkd->vkCmdResetQueryPool(m_initBuffer,\n"
        "        queryPool, firstQuery, queryCount);\n"
        "    }\n"
        "    \n"
        "    \n"
        "    void cmdBeginDebugUtilsLabel(VkDebugUtilsLabelEXT *pLabelInfo);\n")
# 8. DxvkStateCache sets worker-thread priority via
#    dxvk::thread::set_priority(ThreadPriority::Lowest), which only exists
#    in the Win32 thread wrapper (on native dxvk::thread is std::thread
#    and ThreadPriority is not even declared). dxvk-native guards the
#    call with #ifndef DXVK_NATIVE; upstream dropped the guard.
replace("src/dxvk/dxvk_state_cache.cpp",
        "        m_workerThreads[i].set_priority(ThreadPriority::Lowest);\n",
        "#ifndef DXVK_NATIVE\n"
        "        m_workerThreads[i].set_priority(ThreadPriority::Lowest);\n"
        "#endif\n")
# 9. GDI surface (CI run 34 link failure): CMakeLists_1103.txt excludes
#    d3d11_gdi.cpp/util_gdi.cpp, same as the 1.9.2 backend, but upstream
#    1.10.3's D3D11DXGISurface creates/uses D3D11GDISurface unguarded, so
#    ctor/dtor/Acquire/Release were undefined at link. dxvk-native guards
#    exactly these four call sites with #ifndef DXVK_NATIVE (and its
#    meson only adds d3d11_gdi.cpp to non-native builds: "We don't want
#    to allow GDI interop on *any* native builds"); replicate that diff.
#    m_gdiSurface then stays nullptr and GetDC/ReleaseDC return
#    DXGI_ERROR_INVALID_CALL, the native behaviour. QueryInterface for
#    IDXGISurface/1/2 is untouched: the surface object still exists and
#    Map/Unmap/GetDesc/GetResource keep working, only the GDI DC
#    (IDXGISurface1::GetDC) is unavailable, as on the 1.9.2 backend.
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
# 10. OpenVR/OpenXR extension providers (same run 34 link failure):
#     dxvk_openvr.cpp/dxvk_openxr.cpp are excluded in the CMake (they
#     load openvr_api/wineopenxr DLLs and read the registry), but
#     upstream 1.10.3 registers VrInstance::s_instance and
#     DxvkXrProvider::s_instance unguarded in DxvkInstance's ctor.
#     dxvk-native guards both push_backs with #ifndef DXVK_NATIVE (its
#     meson likewise only compiles the two files for the win32 WSI);
#     replicate the guard. The native version also gates each provider
#     on m_options.enableOpenVR/enableOpenXR, but those DxvkOptions
#     fields no longer exist in 1.10.3, so only the DXVK_NATIVE guard
#     carries over. No VR/XR extensions are requested on Android --
#     same as the 1.9.2 backend.
replace("src/dxvk/dxvk_instance.cpp",
        "    m_extProviders.push_back(&DxvkPlatformExts::s_instance);\n"
        "    m_extProviders.push_back(&VrInstance::s_instance);\n"
        "    m_extProviders.push_back(&DxvkXrProvider::s_instance);\n",
        "    m_extProviders.push_back(&DxvkPlatformExts::s_instance);\n"
        "#ifndef DXVK_NATIVE\n"
        "    m_extProviders.push_back(&VrInstance::s_instance);\n"
        "    m_extProviders.push_back(&DxvkXrProvider::s_instance);\n"
        "#endif\n")
replace("src/dxgi/dxgi_include.h",
        "#if defined(__WINE__)\n  #define DLLEXPORT __attribute__((visibility(\"default\")))",
        "#if defined(__WINE__) || (defined(DXVK_NATIVE) && !defined(_WIN32))\n"
        "  #define DLLEXPORT __attribute__((visibility(\"default\")))")
# apitrace detection via GetModuleHandle has no native equivalent; the
# config-driven branch below it stays.
replace("src/d3d11/d3d11_options.cpp",
        '    if (::GetModuleHandle("dxgitrace.dll")) {',
        '    if (false) {  // hp: no GetModuleHandle on native (apitrace check)')
# DXGI output enumeration through wsi::enumMonitors (hp_wsi_1103.cpp).
replace("src/dxgi/dxgi_adapter.cpp",
        '#include "../util/util_luid.h"',
        '#include "../wsi/wsi_monitor.h"\n#include "../util/util_luid.h"\n'
        'extern "C" void hp_dxvk_event_set(void* h);')
replace("src/dxgi/dxgi_adapter.cpp",
        "    MonitorEnumInfo info;\n"
        "    info.iMonitorId = Output;\n"
        "    info.oMonitor   = nullptr;\n"
        "    \n"
        "    ::EnumDisplayMonitors(\n"
        "      nullptr, nullptr, &MonitorEnumProc,\n"
        "      reinterpret_cast<LPARAM>(&info));\n"
        "    \n"
        "    if (info.oMonitor == nullptr)\n"
        "      return DXGI_ERROR_NOT_FOUND;\n"
        "    \n"
        "    *ppOutput = ref(new DxgiOutput(m_factory, this, info.oMonitor));",
        "    HMONITOR monitor = wsi::enumMonitors(Output);\n"
        "    \n"
        "    if (!monitor)\n"
        "      return DXGI_ERROR_NOT_FOUND;\n"
        "    \n"
        "    *ppOutput = ref(new DxgiOutput(m_factory, this, monitor));")
replace("src/dxgi/dxgi_adapter.cpp", "    SetEvent(hEvent);",
        "    hp_dxvk_event_set(hEvent);")
replace("src/dxgi/dxgi_adapter.cpp", "          SetEvent(pair.second);",
        "          hp_dxvk_event_set(pair.second);")
replace("src/dxgi/dxgi_adapter.cpp",
        "  BOOL CALLBACK DxgiAdapter::MonitorEnumProc(\n"
        "          HMONITOR                  hmon,\n"
        "          HDC                       hdc,\n"
        "          LPRECT                    rect,\n"
        "          LPARAM                    lp) {\n"
        "    auto data = reinterpret_cast<MonitorEnumInfo*>(lp);\n"
        "    \n"
        "    if (data->iMonitorId--)\n"
        "      return TRUE; /* continue */\n"
        "    \n"
        "    data->oMonitor = hmon;\n"
        "    return FALSE; /* stop */\n"
        "  }\n",
        "")
replace("src/dxgi/dxgi_adapter.h",
        "    struct MonitorEnumInfo {\n"
        "      UINT      iMonitorId;\n"
        "      HMONITOR  oMonitor;\n"
        "    };\n"
        "    \n"
        "    static BOOL CALLBACK MonitorEnumProc(\n"
        "            HMONITOR                  hmon,\n"
        "            HDC                       hdc,\n"
        "            LPRECT                    rect,\n"
        "            LPARAM                    lp);\n"
        "    \n",
        "")
# Shared-resource KMT metadata (new in 1.10) is a Win32 DeviceIoControl
# path; there are no KMT handles on Android, so stub it out. OpenSharedResource
# then fails cleanly instead of not compiling.
(args.output / "src/util/util_shared_res.cpp").write_text(
    '#include "util_shared_res.h"\n\n'
    'namespace dxvk {\n\n'
    '  // hp: no KMT shared-resource metadata on Android/native.\n'
    '  HANDLE openKmtHandle(HANDLE) {\n'
    '    return reinterpret_cast<HANDLE>(intptr_t(-1));  // INVALID_HANDLE_VALUE\n'
    '  }\n\n'
    '  bool setSharedMetadata(HANDLE, void*, uint32_t) {\n'
    '    return false;\n'
    '  }\n\n'
    '  bool getSharedMetadata(HANDLE, void*, uint32_t, uint32_t* metadataSize) {\n'
    '    if (metadataSize)\n'
    '      *metadataSize = 0;\n'
    '    return false;\n'
    '  }\n\n'
    '}\n')
replace("src/d3d11/d3d11_device.cpp",
        "    if (IsKmtHandle)\n      ::CloseHandle(ntHandle);",
        "    // hp: ntHandle is a stub on native, nothing to close")

# util_string_linux.cpp (dxvk-native) lacks the std::wstring tows overload
# that log.cpp/state_cache use; the 1.9.2 .so links with it undefined.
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
# upstream util_env.cpp calls pthread_setname_np on non-Windows.
replace("src/util/util_env.cpp", "#include <filesystem>\n",
        "#include <filesystem>\n#include <pthread.h>\n")

# ---- ARM64: no x86 intrinsics -------------------------------------------
replace("src/util/util_bit.h", "#pragma once", "#pragma once\n#include <cstdint>")
replace("src/util/util_bit.h", "#ifndef _MSC_VER", "#if defined(__i386__) || defined(__x86_64__)\n#ifndef _MSC_VER")
replace("src/util/util_bit.h", '#include "util_likely.h"', '#endif // x86 intrinsics\n#include "util_likely.h"')
replace("src/util/util_bit.h", "#elif defined(__GNUC__) || defined(__clang__)\n    uint32_t res;",
        "#elif defined(__aarch64__) || defined(__arm__)\n    return n ? __builtin_ctz(n) : 32;\n    #elif defined(__GNUC__) || defined(__clang__)\n    uint32_t res;")
replace("src/util/util_bit.h", "#if defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER)", "#if defined(__i386__) || defined(__x86_64__)")
replace("src/util/sync/sync_spinlock.h", "_mm_pause();",
        '#if defined(__aarch64__) || defined(__arm__)\n        asm volatile("yield");\n#else\n        _mm_pause();\n#endif')
replace("src/util/util_vector.h", "    __m128 value = _mm_load_ps(a.data);",
        "#if defined(__aarch64__) || defined(__arm__)\n    for (unsigned i = 0; i < 4; ++i) result.data[i] = a.data[i] == a.data[i] ? a.data[i] : 0.0f;\n#else\n    __m128 value = _mm_load_ps(a.data);")
replace("src/util/util_vector.h", "    _mm_store_ps(result.data, value);", "    _mm_store_ps(result.data, value);\n#endif")

# ---- logging: everything through one host hook (logcat / runtime log) ----
# Deduplicate high-frequency identical warn/err lines (e.g. 60 Hz CopyImage format mismatches)
# before writing to stderr.log or runtime.log so logs stay compact and I/O overhead stays zero.
replace("src/util/log/log.cpp", '#include "log.h"\n',
        '#include "log.h"\n#include <unordered_map>\nextern "C" __attribute__((weak)) void hp_dxvk_log(int level, const char* line);\n')
replace("src/util/log/log.cpp", "        std::cerr << prefix << line << std::endl;\n",
        "        if (level >= LogLevel::Warn) {\n"
        "          static std::unordered_map<std::string, uint32_t> s_seen;\n"
        "          auto it = s_seen.find(line);\n"
        "          uint32_t cnt = (it != s_seen.end()) ? ++it->second : (s_seen.size() < 256 ? (s_seen[line] = 1) : 1);\n"
        "          if (cnt > 6) continue;\n"
        "          if (cnt == 6) line += \" (further identical messages suppressed)\";\n"
        "        }\n"
        "        std::cerr << prefix << line << std::endl;\n        if (hp_dxvk_log) hp_dxvk_log(int(level), line.c_str());\n")

# ---- Android presents landscape images as SUBOPTIMAL every frame ----------
replace("src/d3d11/d3d11_swapchain.cpp",
        "    if (status != VK_SUCCESS)\n      RecreateSwapChain(m_vsync);",
        "    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)\n      RecreateSwapChain(m_vsync);")

# ---- d3d11 and dxgi live in one library here: one logger instance ---------
replace("src/dxgi/dxgi_main.cpp", '  Logger Logger::s_instance("dxgi.log");\n', '  // logger instance: see d3d11_main.cpp (single library)\n')

# DXVK caps allocations at 80% of the reported heap on unified-memory devices.
# That presumes a real heap size; lavapipe (host tests) reports a fixed 2 GB,
# less than the game uses for one track. HP_DXVK_NO_HEAP_BUDGET=1 lifts the cap.
replace("src/dxvk/dxvk_memory.cpp",
        "        m_memHeaps[i].budget = (8 * m_memProps.memoryHeaps[i].size) / 10;",
        "        m_memHeaps[i].budget = env::getEnvVar(\"HP_DXVK_NO_HEAP_BUDGET\").empty() ? (8 * m_memProps.memoryHeaps[i].size) / 10 : 0;")

# Qualcomm's proprietary driver (seen on Adreno 830, driver 512.800.72): a fragment
# shader that declares the SignedZeroInfNanPreserve execution mode
# (VK_KHR_shader_float_controls) reads gl_FragCoord as (0,0). Every full-screen
# pass of the engine derives its texture coordinates from SV_Position, so the
# whole post-processing chain collapsed to one texel. d3d11.floatControls
# therefore defaults to off on that driver (a dxvk.conf entry still overrides).
replace("src/d3d11/d3d11_options.cpp",
        "    this->floatControls         = config.getOption<bool>(\"d3d11.floatControls\", true);",
        "    this->floatControls         = config.getOption<bool>(\"d3d11.floatControls\",\n"
        "      devInfo.khrDeviceDriverProperties.driverID != VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR);")
# ---- implicit flush at render-target changes under the bridge's control ----------
replace("src/d3d11/d3d11_context_imm.cpp", '          ID3D11DepthStencilView*           pDepthStencilView) {\n    FlushImplicit(TRUE);\n    \n    D3D11DeviceContext::OMSetRenderTargets(', '          ID3D11DepthStencilView*           pDepthStencilView) {\n    if (int m = hp_rp_mode()) { if (m == 2) Flush(); else TmBarrier(); } else if (hp_rt_change_flush()) FlushImplicit(TRUE);\n    \n    D3D11DeviceContext::OMSetRenderTargets(')
replace("src/d3d11/d3d11_context_imm.cpp", '    const UINT*                             pUAVInitialCounts) {\n    FlushImplicit(TRUE);\n\n    D3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews(', '    const UINT*                             pUAVInitialCounts) {\n    if (int m = hp_rp_mode()) { if (m == 2) Flush(); else TmBarrier(); } else if (hp_rt_change_flush()) FlushImplicit(TRUE);\n\n    D3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews(')
replace("src/d3d11/d3d11_context_imm.cpp", 'namespace dxvk {\n  \n  D3D11ImmediateContext::D3D11ImmediateContext(', '// tm: the bridge places the submission boundaries between render passes itself (rp_split\n// in gfx/d3d11_bridge.cpp), because on Adreno a boundary between certain passes decides\n// whether a frame comes out right. DXVK\'s timer-driven flush at a render-target change\n// would add one wherever 750 us happen to have passed. g_hp_dxvk_implicit_flush = 0 turns\n// that one off (the other implicit flushes -- query polls, busy resources -- stay);\n// HP_DXVK_IMPLICIT_FLUSH sets it, the bridge chooses the default.\nextern "C" { int g_hp_dxvk_implicit_flush = -1; int hp_rp_mode(void); }\nstatic inline bool hp_rt_change_flush() {\n  if (g_hp_dxvk_implicit_flush < 0) {\n    const char* e = getenv("HP_DXVK_IMPLICIT_FLUSH");\n    g_hp_dxvk_implicit_flush = e && *e ? atoi(e) : 1;\n  }\n  return g_hp_dxvk_implicit_flush != 0;\n}\n\nnamespace dxvk {\n  \n  D3D11ImmediateContext::D3D11ImmediateContext(')
replace("src/d3d11/d3d11_context_imm.cpp", '#include "d3d11_cmdlist.h"', '#include <cstdlib>\n#include "d3d11_cmdlist.h"')

# ---- Command buffers in flight ---------------------------------------------
# The bridge splits render passes with a Flush (one submission each) where Adreno needs it
# (gfx/d3d11_bridge.cpp, rp_split): ~40 submissions per frame in a race. DXVK 1.9 lets only
# 18 command buffers be submitted-but-unfinished; beyond that the CS thread waits for the
# GPU, so the next frame could not be recorded while the GPU drew this one and CPU and GPU
# ran one after the other (frame time = CPU + GPU, "in Present" ~ GPU time). 96 covers
# about two frames; the frame latency limit (3 frames) still bounds how far ahead the CPU runs.
replace("src/dxvk/dxvk_limits.h", "    MaxNumQueuedCommandBuffers  =    18,", "    MaxNumQueuedCommandBuffers  =    96,")

# ---- Render-pass split without a submission (TM_RP_BARRIER) --------------------
# The bridge's Adreno render-pass splits (rp_split) were Flushes: ~40 submissions per frame,
# costing CPU time and about a third of the GPU time. hp_dxvk_barrier() ends the render
# pass and records a full memory barrier instead, in the same command buffer.
replace("src/dxvk/dxvk_context.h", "    void flushCommandList();\n",
        "    void flushCommandList();\n\n    /** tm: end the render pass, full memory barrier (render-pass split without a submission) */\n    void tmFullBarrier();\n")
replace("src/dxvk/dxvk_context.cpp", "  void DxvkContext::beginQuery(const Rc<DxvkGpuQuery>& query) {",
        "  void DxvkContext::tmFullBarrier() {\n"
        "    this->spillRenderPass(true);\n"
        "    m_execBarriers.recordCommands(m_cmd);\n"
        "    this->emitMemoryBarrier(0,\n"
        "      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,\n"
        "      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);\n"
        "  }\n\n\n"
        "  void DxvkContext::beginQuery(const Rc<DxvkGpuQuery>& query) {")
replace("src/d3d11/d3d11_context_imm.h", "    void STDMETHODCALLTYPE Flush();\n",
        "    void STDMETHODCALLTYPE Flush();\n\n    void TmBarrier();\n")
replace("src/d3d11/d3d11_context_imm.cpp", "  void STDMETHODCALLTYPE D3D11ImmediateContext::Flush() {",
        "  void D3D11ImmediateContext::TmBarrier() {\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    EmitCs([] (DxvkContext* ctx) { ctx->tmFullBarrier(); });\n"
        "  }\n\n\n"
        "  void STDMETHODCALLTYPE D3D11ImmediateContext::Flush() {")
f = args.output / "src/d3d11/d3d11_context_imm.cpp"
f.write_text(f.read_text() + '\n// tm: called by the bridge (gfx/d3d11_bridge.cpp, rp_split)\n'
             'extern "C" void hp_dxvk_barrier(ID3D11DeviceContext* c) {\n'
             '  if (c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) static_cast<dxvk::D3D11ImmediateContext*>(c)->TmBarrier();\n'
             '  else c->Flush();\n'
             '}\n')

# ---- Feature levels on smaller Adreno GPUs --------------------------------
# DXVK 1.9 asks for a set of Vulkan features per D3D feature level and offers the highest
# level whose set the GPU has. The Adreno 710 driver of the iPlay60 mini Turbo (driver
# 0615.84) lacks some of the 9_3..11_0 ones, so the game got level 9_2, took its low-end
# render path and crashed in it (0x007D1F40). Trackmania does not use stream output,
# multiple viewports or the other "nice to have" features below, so they are enabled when
# present and no longer decide the level. GPUs that have them all (Odin3, Adreno 830)
# behave exactly as before. The ones a GPU lacks are logged once.
D = "src/d3d11/d3d11_device.cpp"
import re
for feat in ("independentBlend", "multiViewport", "shaderImageGatherExtended", "dualSrcBlend", "imageCubeArray",
             "drawIndirectFirstInstance", "fragmentStoresAndAtomics", "multiDrawIndirect", "tessellationShader"):
    m = re.search(r"\n( +enabled\.core\.features\.%s +)= VK_TRUE;" % feat, (args.output / D).read_text())
    if not m:
        FAILURES.append("Patch mismatch: %s: %s" % (D, feat))
        continue
    replace(D, m.group(1) + "= VK_TRUE;", m.group(1) + "= supported.core.features.%s;" % feat)
replace(D, "      enabled.extTransformFeedback.transformFeedback              = VK_TRUE;\n      enabled.extTransformFeedback.geometryStreams                = VK_TRUE;",
        "      enabled.extTransformFeedback.transformFeedback              = supported.extTransformFeedback.transformFeedback;\n"
        "      enabled.extTransformFeedback.geometryStreams                = supported.extTransformFeedback.geometryStreams;")
replace(D, "      enabled.core.features.vertexPipelineStoresAndAtomics        = VK_TRUE;\n    }\n    \n    return enabled;",
        "      enabled.core.features.vertexPipelineStoresAndAtomics        = VK_TRUE;\n    }\n    \n"
        "    static bool tmLogged = false;\n"
        "    if (!tmLogged && featureLevel >= D3D_FEATURE_LEVEL_11_0) {\n"
        "      tmLogged = true;\n"
        "      std::string m;\n"
        "      const auto& f = supported.core.features;\n"
        "      if (!f.independentBlend) m += \" independentBlend\";\n"
        "      if (!f.multiViewport) m += \" multiViewport\";\n"
        "      if (!f.shaderImageGatherExtended) m += \" shaderImageGatherExtended\";\n"
        "      if (!f.dualSrcBlend) m += \" dualSrcBlend\";\n"
        "      if (!f.imageCubeArray) m += \" imageCubeArray\";\n"
        "      if (!f.drawIndirectFirstInstance) m += \" drawIndirectFirstInstance\";\n"
        "      if (!f.fragmentStoresAndAtomics) m += \" fragmentStoresAndAtomics\";\n"
        "      if (!f.multiDrawIndirect) m += \" multiDrawIndirect\";\n"
        "      if (!f.tessellationShader) m += \" tessellationShader\";\n"
        "      if (!supported.extTransformFeedback.transformFeedback) m += \" transformFeedback\";\n"
        "      if (!m.empty()) Logger::warn(str::format(\"tm: GPU lacks optional features:\", m));\n"
        "    }\n"
        "    return enabled;")

# ---- House Party: Win32 waitable objects through the recompiled runtime ---------------------
# DXVK native has no Win32 events, so the frame latency waitable object (Unity's flip-model
# swap chain asks for one) threw, and ID3D11DeviceContext3::Flush1 never signalled its event.
# The runtime provides them as guest handles (runtime/src/k32_sync.c, hp_dxvk_* hooks).
HOOKS = ('#include <cstdint>\n'
         'extern "C" void* hp_dxvk_sem_create(uint32_t initial, uint32_t max);\n'
         'extern "C" void hp_dxvk_sem_release(void* h);\n'
         'extern "C" void hp_dxvk_event_set(void* h);\n'
         'extern "C" void hp_dxvk_handle_close(void* h);\n')
SW = "src/d3d11/d3d11_swapchain.cpp"
replace(SW, '#include "d3d11_swapchain.h"\n', '#include "d3d11_swapchain.h"\n' + HOOKS, 1)
replace(SW,
        "    if (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)\n"
        "      m_frameLatencyEvent = CreateSemaphore(nullptr, m_frameLatency, DXGI_MAX_SWAP_CHAIN_BUFFERS, nullptr);",
        "    if (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {\n"
        "      if (const char* hpMin = getenv(\"HP_FRAME_LATENCY\")) m_frameLatency = std::max<uint32_t>(m_frameLatency, uint32_t(std::atoi(hpMin)));\n"
        "      m_frameLatencyEvent = hp_dxvk_sem_create(m_frameLatency ? m_frameLatency : 1, 16);\n"
        "    }")
replace(SW,
        "  void D3D11SwapChain::DestroyFrameLatencyEvent() {\n"
        "    CloseHandle(m_frameLatencyEvent);\n"
        "  }",
        "  void D3D11SwapChain::DestroyFrameLatencyEvent() {\n"
        "    if (m_frameLatencyEvent) hp_dxvk_handle_close(m_frameLatencyEvent);\n"
        "    m_frameLatencyEvent = nullptr;\n"
        "  }")
replace(SW,
        "    if (m_frameLatencyEvent) {\n"
        "      m_frameLatencySignal->setCallback(m_frameId, [cFrameLatencyEvent = m_frameLatencyEvent] () {\n"
        "        ReleaseSemaphore(cFrameLatencyEvent, 1, nullptr);\n"
        "      });\n"
        "    }",
        "    if (m_frameLatencyEvent) {\n"
        "      m_frameLatencySignal->setCallback(m_frameId, [cFrameLatencyEvent = m_frameLatencyEvent] () {\n"
        "        hp_dxvk_sem_release(cFrameLatencyEvent);\n"
        "      });\n"
        "    }")
CI = "src/d3d11/d3d11_context_imm.cpp"
replace(CI, '#include <cstdlib>\n', '#include <cstdlib>\n' + HOOKS, 1)
replace(CI,
        "    m_eventSignal->setCallback(value, [hEvent] {\n"
        "      SetEvent(hEvent);\n"
        "    });",
        "    m_eventSignal->setCallback(value, [hEvent] {\n"
        "      hp_dxvk_event_set(hEvent);\n"
        "    });")

# ---- HP_DXVK_ADRENO_SIM=1: a desktop GPU reports what the Adreno 730 lacks ----------------
# Host test aid (lavapipe): without these the game takes other paths than on the device.
AD = "src/dxvk/dxvk_adapter.cpp"
replace(AD, "    m_deviceExtensions = DxvkNameSet::enumDeviceExtensions(m_vki, m_handle);",
        "    m_deviceExtensions = DxvkNameSet::enumDeviceExtensions(m_vki, m_handle);\n"
        "    if (!env::getEnvVar(\"HP_DXVK_ADRENO_SIM\").empty()) {\n"
        "      DxvkExt a = { VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME, DxvkExtMode::Optional };\n"
        "      DxvkExt b = { VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, DxvkExtMode::Optional };\n"
        "      DxvkExt c = { VK_EXT_4444_FORMATS_EXTENSION_NAME, DxvkExtMode::Optional };\n"
        "      m_deviceExtensions.disableExtension(a); m_deviceExtensions.disableExtension(b); m_deviceExtensions.disableExtension(c);\n"
        "    }")
replace(AD, "    this->queryDeviceFeatures();\n    this->queryDeviceQueues();",
        "    this->queryDeviceFeatures();\n"
        "    if (!env::getEnvVar(\"HP_DXVK_ADRENO_SIM\").empty()) {\n"
        "      auto& f = m_deviceFeatures.core.features;\n"
        "      f.multiViewport = VK_FALSE; f.shaderFloat64 = VK_FALSE; f.shaderInt64 = VK_FALSE;\n"
        "      Logger::warn(\"HP_DXVK_ADRENO_SIM: no multiViewport, float64/int64, viewport index layer, depth clip enable, 4444\");\n"
        "    }\n"
        "    this->queryDeviceQueues();")

# ---- HP_DXVK_EDS=0: without VK_EXT_extended_dynamic_state (dynamic vertex strides) -----------
# A debugging switch: some Qualcomm drivers are reported to fetch vertices with wrong dynamic
# strides. It was not the cause of the Tab S8 mosaic (odd swap chain height, HouseActivity).
replace(AD, "    this->queryDeviceFeatures();\n    if (!env::getEnvVar(\"HP_DXVK_ADRENO_SIM\").empty()) {",
        "    {\n"
        "      std::string eds = env::getEnvVar(\"HP_DXVK_EDS\");\n"
                "      if (eds == \"0\") {\n"
        "        DxvkExt e = { VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, DxvkExtMode::Optional };\n"
        "        m_deviceExtensions.disableExtension(e);\n"
        "        Logger::info(\"VK_EXT_extended_dynamic_state disabled (HP_DXVK_EDS=0)\");\n"
        "      }\n"
        "    }\n"
        "    this->queryDeviceFeatures();\n    if (!env::getEnvVar(\"HP_DXVK_ADRENO_SIM\").empty()) {")

# ---- free empty memory chunks ----------------------------------------------------------------
# DXVK 1.9 never returns a 128 MB chunk to the driver once allocated, so loading peaks (staging
# buffers for texture uploads) stay resident: House Party's menu held 2.8 GB of GPU memory for
# 1.25 GB in use, and Android killed the game while it loaded the house on an 8 GB tablet.
# Empty chunks are freed now, keeping one spare per memory type.
MH = "src/dxvk/dxvk_memory.h"
# 1.10.3 upstream already frees empty chunks (DxvkMemoryChunk::isEmpty +
# shouldFreeChunk/freeEmptyChunks), so the 1.9.2 free-empty-chunks patch is
# not carried over.
MC = "src/dxvk/dxvk_memory.cpp"

# ---- HP_MEMLOG: device memory allocations (sizes, memory type, heap totals) ---------------------
replace(MC, "namespace dxvk {\n", "namespace dxvk {\n\n"
        "  // hp: HP_MEMLOG=1 logs device memory allocations of 8 MB and more and every 64 MB step of a heap\n"
        "  static void hpMemLog(const char* op, uint32_t typeId, VkDeviceSize size, bool dedicated, VkDeviceSize heapTotal) {\n"
        "    static int on = -1;\n"
        "    if (on < 0) on = env::getEnvVar(\"HP_MEMLOG\").empty() ? 0 : 1;\n"
        "    static VkDeviceSize lastStep = 0;\n"
        "    VkDeviceSize step = heapTotal >> 26;\n"
        "    if (!on || (size < (8u << 20) && step == lastStep)) return;\n"
        "    lastStep = step;\n"
        "    Logger::warn(str::format(\"hp mem \", op, \" type \", typeId, dedicated ? \" dedicated \" : \" \", size >> 10, \" KB, heap now \", heapTotal >> 20, \" MB\"));\n"
        "  }\n", 1)
replace(MC, "    type->heap->stats.memoryAllocated += size;\n    m_device->adapter()->notifyHeapMemoryAlloc(type->heapId, size);\n",
        "    type->heap->stats.memoryAllocated += size;\n    m_device->adapter()->notifyHeapMemoryAlloc(type->heapId, size);\n"
        "    hpMemLog(\"alloc\", type->memTypeId, size, dedAllocInfo != nullptr, type->heap->stats.memoryAllocated);\n")
replace(MC, "    type->heap->stats.memoryAllocated -= memory.memSize;\n    m_device->adapter()->notifyHeapMemoryFree(type->heapId, memory.memSize);\n",
        "    type->heap->stats.memoryAllocated -= memory.memSize;\n    m_device->adapter()->notifyHeapMemoryFree(type->heapId, memory.memSize);\n"
        "    hpMemLog(\"free\", type->memTypeId, memory.memSize, false, type->heap->stats.memoryAllocated);\n")

# ---- smaller memory chunks ----------------------------------------------------------------------
# 128 MB chunks per memory type (and per priority) cost hundreds of MB on a phone where GPU memory
# is system memory: a D3D11 device that Unity only creates to probe the GPU held 768 MB. Chunks
# are 32 MB now (HP_DXVK_CHUNK_MB overrides); bigger allocations get their own device memory.
replace(MC, "#include \"dxvk_device.h\"\n", "#include <cstdlib>\n\n#include \"dxvk_device.h\"\n", 1)
replace(MC,
        "    // Default to a chunk size of 128 MiB\n"
        "    VkDeviceSize chunkSize = 128 << 20;\n"
        "\n"
        "    if (hints.test(DxvkMemoryFlag::Small))\n"
        "      chunkSize = 16 << 20;\n"
        "\n"
        "    // Try to waste a bit less system memory especially in\n"
        "    // 32-bit applications due to address space constraints\n"
        "    if (type.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)\n"
        "      chunkSize = (env::is32BitHostPlatform() ? 16 : 64) << 20;\n",
        "    // hp: 32 MiB chunks (HP_DXVK_CHUNK_MB); upstream default is 128 MiB\n"
        "    VkDeviceSize chunkSize = 32 << 20;\n"
        "    std::string hpChunk = env::getEnvVar(\"HP_DXVK_CHUNK_MB\");\n"
        "    if (!hpChunk.empty() && std::atoi(hpChunk.c_str()) > 0)\n"
        "      chunkSize = VkDeviceSize(std::atoi(hpChunk.c_str())) << 20;\n"
        "\n"
        "    if (hints.test(DxvkMemoryFlag::Small) && chunkSize > (16 << 20))\n"
        "      chunkSize = 16 << 20;\n")
replace(MC, "  DxvkMemoryAllocator::~DxvkMemoryAllocator() {\n    \n  }",
        "  DxvkMemoryAllocator::~DxvkMemoryAllocator() {\n"
        "    if (!env::getEnvVar(\"HP_MEMLOG\").empty())\n"
        "      Logger::warn(\"hp mem allocator destroyed\");\n  }")

# Device-local resources of a quarter chunk and more get their own device memory: freed render
# targets and shadow maps would otherwise leave holes in the chunks that smaller allocations rarely
# fill. Host-visible memory (staging, dynamic buffers - short-lived, every frame) stays in chunks:
# a vkAllocateMemory per upload cost ~5 % of the main thread on Adreno (kgsl ioctls).
replace(MC,
        "    if (size >= chunkSize || dedAllocInfo) {",
        "    if (size >= ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? chunkSize / 4 : chunkSize) || dedAllocInfo) {")

# ---- GetFrameStatistics: a real SyncQPCTime ------------------------------------------------------
# DXVK native fills SyncQPCTime only on Windows. Unity derives its unscaled clock from it: with the
# caller's uninitialised stack value Time.unscaledTime froze (43080.6 s) and unscaledDeltaTime sat at
# its 1e-5 minimum, so every UI pop-in animation (settings, dialogue, game menu) stayed at ~0 scale.
# The guest's QueryPerformanceCounter clock (runtime) is used now; the refresh counts follow the
# present count (one refresh per present).
DS = "src/dxgi/dxgi_swapchain.cpp"
replace(DS, '#include "dxgi_swapchain.h"\n', '#include "dxgi_swapchain.h"\n\nextern "C" uint64_t w64_qpc(void);\n', 1)
replace(DS, "    pStats->PresentRefreshCount = 0;\n    pStats->SyncRefreshCount = 0;\n#ifdef _WIN32\n    QueryPerformanceCounter(&pStats->SyncQPCTime);\n#endif\n",
        "    pStats->PresentRefreshCount = m_presentCount;\n    pStats->SyncRefreshCount = m_presentCount;\n#ifdef _WIN32\n    QueryPerformanceCounter(&pStats->SyncQPCTime);\n#else\n"
        "    pStats->SyncQPCTime.QuadPart = int64_t(w64_qpc());\n#endif\n")

# ---- SetMaximumFrameLatency on the waitable object --------------------------------------------
# DXVK native raised the waitable semaphore only on Windows: when Unity asked for 2 queued frames
# after creating the swap chain the guest still waited for every frame to be presented before
# starting the next (CPU and GPU each ~30 % busy on the Odin 3). The runtime semaphore is raised
# now; HP_FRAME_LATENCY sets a minimum.
replace(SW,
        "    if (m_frameLatencyEvent) {\n"
        "      // Windows DXGI does not seem to handle the case where the new maximum\n"
        "      // latency is less than the current value, and some games relying on\n"
        "      // this behaviour will hang if we attempt to decrement the semaphore.\n"
        "      // Thus, only increment the semaphore as necessary.\n"
        "      if (MaxLatency > m_frameLatency)\n"
        "        ReleaseSemaphore(m_frameLatencyEvent, MaxLatency - m_frameLatency, nullptr);\n"
        "    }",
        "    if (const char* hpMin = getenv(\"HP_FRAME_LATENCY\"))\n"
        "      MaxLatency = std::max<UINT>(MaxLatency, UINT(std::atoi(hpMin)));\n"
        "    Logger::warn(str::format(\"hp: SetMaximumFrameLatency \", MaxLatency, \" (was \", m_frameLatency, \")\"));\n"
        "    if (m_frameLatencyEvent && MaxLatency > m_frameLatency) {\n"
        "      for (UINT i = m_frameLatency; i < MaxLatency; i++)\n"
        "        hp_dxvk_sem_release(m_frameLatencyEvent);\n"
        "    }")

# ---- Android background/resume: recreate VkSurfaceKHR when ANativeWindow changes ----------------
# On Android, leaving the app destroys the ANativeWindow and returning provides a new one. DXVK 1.9
# only recreates m_surface when vkGetPhysicalDeviceSurfaceCapabilitiesKHR returns SURFACE_LOST,
# which Adreno does not reliably return before vkCreateSwapchainKHR fails (killing Unity on resume).
PH = "src/vulkan/vulkan_presenter.h"
PC = "src/vulkan/vulkan_presenter.cpp"
replace(PH, "    bool hasSwapChain() const {\n      return m_swapchain;\n    }\n",
        "    bool hasSwapChain() const {\n      return m_swapchain;\n    }\n\n"
        "    bool surfaceStale() const;\n")
replace(PH, "    uint32_t m_imageIndex = 0;\n",
        "    uint64_t m_surfaceGen = 0;\n    uint32_t m_imageIndex = 0;\n")
replace(PC, '#include "../wsi/wsi_presenter.h"\n',
        '#include "../wsi/wsi_presenter.h"\n\n'
        'extern "C" __attribute__((weak)) uint64_t hp_wsi_surface_gen(void);\n')
replace(PC, "  PresenterInfo Presenter::info() const {\n",
        "  bool Presenter::surfaceStale() const {\n"
        "    return hp_wsi_surface_gen && m_surfaceGen != hp_wsi_surface_gen();\n"
        "  }\n\n"
        "  PresenterInfo Presenter::info() const {\n")
replace(PC, "    if (m_swapchain)\n      destroySwapchain();\n",
        "    if (m_swapchain)\n      destroySwapchain();\n\n"
        "#ifdef __ANDROID__\n"
        "    if (m_surface)\n"
        "      destroySurface();\n"
        "    {\n"
        "      VkResult sr = createSurface();\n"
        "      if (sr != VK_SUCCESS) {\n"
        "        m_info.imageCount = 0;\n"
        "        m_info.format     = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };\n"
        "        return sr == VK_ERROR_SURFACE_LOST_KHR ? VK_SUCCESS : sr;\n"
        "      }\n"
        "      if (hp_wsi_surface_gen)\n"
        "        m_surfaceGen = hp_wsi_surface_gen();\n"
        "    }\n"
        "#endif\n")
replace(PC, "    if ((status = m_vkd->vkCreateSwapchainKHR(m_vkd->device(),\n        &swapInfo, nullptr, &m_swapchain)) != VK_SUCCESS)\n      return status;\n",
        "    if ((status = m_vkd->vkCreateSwapchainKHR(m_vkd->device(),\n        &swapInfo, nullptr, &m_swapchain)) != VK_SUCCESS) {\n"
        "#ifdef __ANDROID__\n"
        "      if (status == VK_ERROR_SURFACE_LOST_KHR || status == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {\n"
        "        m_info.imageCount = 0;\n"
        "        m_info.format     = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };\n"
        "        return VK_SUCCESS;\n"
        "      }\n"
        "#endif\n"
        "      return status;\n"
        "    }\n")
replace(SW, "    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)\n      RecreateSwapChain(m_vsync);",
        "    if ((status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) || !m_presenter->hasSwapChain() || m_presenter->surfaceStale())\n      RecreateSwapChain(m_vsync);")

CH = "src/d3d11/d3d11_context_imm.h"
# 1.10.3 already includes sync_signal.h / m_eventSignal unconditionally.

# ---- HP_STUTTER: lightweight pipeline compile timing hook (no-op when HP_STUTTER unset) --------
for _pf, _is_c in (("src/dxvk/dxvk_graphics.cpp", "0"), ("src/dxvk/dxvk_compute.cpp", "1")):
    replace(_pf, "namespace dxvk {\n", 'extern "C" __attribute__((weak)) void hp_stutter_add_pipe(int is_compute, uint64_t us);\n\nnamespace dxvk {\n', 1)
    replace(_pf,
            "    // Time pipeline compilation for debugging purposes\n"
            "    dxvk::high_resolution_clock::time_point t0, t1;\n\n"
            "    if (Logger::logLevel() <= LogLevel::Debug)\n"
            "      t0 = dxvk::high_resolution_clock::now();\n",
            "    // Time pipeline compilation for debugging purposes\n"
            "    dxvk::high_resolution_clock::time_point t0 = dxvk::high_resolution_clock::now(), t1;\n", 1)
    replace(_pf,
            "    if (Logger::logLevel() <= LogLevel::Debug) {\n"
            "      t1 = dxvk::high_resolution_clock::now();\n",
            "    t1 = dxvk::high_resolution_clock::now();\n"
            "    if (hp_stutter_add_pipe) {\n"
            "      auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();\n"
            f"      hp_stutter_add_pipe({_is_c}, uint64_t(us > 0 ? us : 0));\n"
            "    }\n"
            "    if (Logger::logLevel() <= LogLevel::Debug) {\n", 1)

# ---- Persistent Vulkan pipeline cache (VkPipelineCache -> vk_pipeline.cache) --------------------
# DXVK 1.9 creates an empty VkPipelineCache every launch and never persists Adreno's compiled
# binary shaders to disk, so every launch recompiles all SPIR-V pipelines from scratch.
PCH = "src/dxvk/dxvk_pipecache.h"
PCC = "src/dxvk/dxvk_pipecache.cpp"
replace(PCH,
        "#include <fstream>\n",
        "#include <fstream>\n#include <mutex>\n")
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
        '#include <cerrno>\n#include <cstdio>\n#include <cstring>\n#include <mutex>\n#include <thread>\n#include <vector>\n#include <fcntl.h>\n#include <unistd.h>\n\n'
        'namespace dxvk {\n'
        '  static std::mutex g_hpPipeCacheMu;\n'
        '  static DxvkPipelineCache* g_hpPipeCache = nullptr;\n'
        '}\n'
        'extern "C" void hp_dxvk_save_pipeline_cache(void) {\n'
        '  std::lock_guard<std::mutex> l(dxvk::g_hpPipeCacheMu);\n'
        '  if (dxvk::g_hpPipeCache) dxvk::g_hpPipeCache->saveToDisk();\n'
        '}\n\n'
        'namespace dxvk {')
replace(PCC,
        "    info.initialDataSize  = 0;\n    info.pInitialData     = nullptr;\n    \n"
        "    if (m_vkd->vkCreatePipelineCache(m_vkd->device(),\n        &info, nullptr, &m_handle) != VK_SUCCESS)\n"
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
      Logger::warn(str::format("hp: VkPipelineCache create failed vr=", int(vr),
        " path=", m_path, " file_len=", fileLen, " blob_len=", blob.size(), " reason=", reason));
      info.initialDataSize = 0; info.pInitialData = nullptr;
      if (m_vkd->vkCreatePipelineCache(m_vkd->device(), &info, nullptr, &m_handle) != VK_SUCCESS)
        throw DxvkError("DxvkPipelineCache: Failed to create cache");
      Logger::warn(str::format("hp: loaded VkPipelineCache (0 KB) path=", m_path,
        " reason=rejected_saved_blob"));
    } else {
      Logger::warn(str::format("hp: loaded VkPipelineCache (", blob.size() >> 10,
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
      Logger::warn(str::format("hp: VkPipelineCache save skipped reason=",
        m_path.empty() ? "no_path" : "no_cache_handle", " path=", m_path));
      return;
    }
    if (!m_anyCompiled.load(std::memory_order_relaxed)) {
      Logger::warn(str::format("hp: VkPipelineCache save skipped reason=no_new_compiles path=", m_path));
      return;
    }
    std::lock_guard<std::mutex> sl(m_saveMu);
    size_t sz = 0;
    VkResult vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_handle, &sz, nullptr);
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("hp: VkPipelineCache save failed stage=getdata_size vr=", int(vr),
        " sz=", sz, " path=", m_path));
      return;
    }
    std::vector<char> buf(sz);
    vr = m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_handle, &sz, buf.data());
    if (vr != VK_SUCCESS || sz == 0) {
      Logger::warn(str::format("hp: VkPipelineCache save failed stage=getdata vr=", int(vr),
        " sz=", sz, " path=", m_path));
      return;
    }
    std::string tmp = m_path + ".tmp";
    errno = 0;
    FILE* out = std::fopen(tmp.c_str(), "wb");
    if (!out) {
      int e = errno;
      Logger::warn(str::format("hp: VkPipelineCache save failed stage=fopen path=", tmp,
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
      Logger::warn(str::format("hp: VkPipelineCache save failed stage=", stage,
        " path=", tmp, " errno=", saveErrno, " ", std::strerror(saveErrno)));
      return;
    }
    if (std::rename(tmp.c_str(), m_path.c_str()) != 0) {
      int e = errno;
      std::remove(tmp.c_str());
      Logger::warn(str::format("hp: VkPipelineCache save failed stage=rename path=", m_path,
        " errno=", e, " ", std::strerror(e)));
      return;
    }
    std::string parent = m_path.substr(0, m_path.find_last_of('/'));
    int dfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
    Logger::warn(str::format("hp: VkPipelineCache saved (", sz >> 10, " KB) path=", m_path));
  }""")
replace(PCC,
        "  DxvkPipelineCache::~DxvkPipelineCache() {\n"
        "    m_vkd->vkDestroyPipelineCache(\n      m_vkd->device(), m_handle, nullptr);\n  }",
        "  DxvkPipelineCache::~DxvkPipelineCache() {\n"
        "    { std::lock_guard<std::mutex> l(g_hpPipeCacheMu);\n"
        "      if (g_hpPipeCache == this) g_hpPipeCache = nullptr; }\n"
        "    saveToDisk();\n"
        "    m_vkd->vkDestroyPipelineCache(\n      m_vkd->device(), m_handle, nullptr);\n  }")

# ---- Lock-free pipeline compile + Async graphics pipeline compilation (dxvk-async) --------------
# 1) Never hold sync::Spinlock m_mutex across vkCreateGraphicsPipelines / vkCreateComputePipelines
#    (previously a background state-cache compile stalled the render thread on a 100%-CPU spinlock).
# 2) Compile new graphics pipelines asynchronously on low-priority worker threads (default on
#    Android; DXVK_ASYNC=0 disables) so camera turns / new NPCs don't hitch for 30-150 ms.
GH = "src/dxvk/dxvk_graphics.h"
GC = "src/dxvk/dxvk_graphics.cpp"
CC = "src/dxvk/dxvk_compute.cpp"
PMH = "src/dxvk/dxvk_pipemanager.h"
PMC = "src/dxvk/dxvk_pipemanager.cpp"
SCC = "src/dxvk/dxvk_state_cache.cpp"

replace(GH,
        "    VkPipeline pipeline() const {\n      return m_pipeline;\n    }\n",
        "    VkPipeline pipeline() const {\n      return m_pipeline;\n    }\n\n"
        "    void setPipeline(VkPipeline pipe) {\n      m_pipeline = pipe;\n    }\n")
replace(GH,
        "    void compilePipeline(\n      const DxvkGraphicsPipelineStateInfo&    state,\n      const DxvkRenderPass*                   renderPass);\n",
        "    void compilePipeline(\n      const DxvkGraphicsPipelineStateInfo&    state,\n      const DxvkRenderPass*                   renderPass);\n\n"
        "    void compilePipelineAsync(\n      const DxvkGraphicsPipelineStateInfo&    state,\n      const DxvkRenderPass*                   renderPass);\n")

replace(PMH,
        "#include <mutex>\n#include <unordered_map>\n",
        "#include <atomic>\n#include <condition_variable>\n#include <mutex>\n#include <queue>\n#include <unordered_map>\n#include <vector>\n")
replace(PMH,
        "    void stopWorkerThreads() const;\n",
        "    void stopWorkerThreads();\n\n"
        "    bool asyncEnabled() const { return m_asyncEnabled; }\n\n"
        "    void queueAsyncCompile(\n"
        "            DxvkGraphicsPipeline*           pipe,\n"
        "      const DxvkGraphicsPipelineStateInfo&  state,\n"
        "      const DxvkRenderPass*                 renderPass);\n")
replace(PMH,
        "    std::unordered_map<\n"
        "      DxvkGraphicsPipelineShaders,\n"
        "      DxvkGraphicsPipeline,\n"
        "      DxvkHash, DxvkEq> m_graphicsPipelines;\n",
        "    std::unordered_map<\n"
        "      DxvkGraphicsPipelineShaders,\n"
        "      DxvkGraphicsPipeline,\n"
        "      DxvkHash, DxvkEq> m_graphicsPipelines;\n\n"
        "    struct AsyncJob {\n"
        "      DxvkGraphicsPipeline*         pipe;\n"
        "      DxvkGraphicsPipelineStateInfo state;\n"
        "      const DxvkRenderPass*         renderPass;\n"
        "    };\n"
        "    bool                            m_asyncEnabled = false;\n"
        "    std::atomic<bool>               m_asyncStop{false};\n"
        "    dxvk::mutex                     m_asyncMu;\n"
        "    dxvk::condition_variable        m_asyncCv;\n"
        "    std::queue<AsyncJob>            m_asyncQueue;\n"
        "    std::vector<dxvk::thread>       m_asyncThreads;\n"
        "    void asyncWorkerFunc();\n")

replace(PMC,
        '#include "dxvk_state_cache.h"\n',
        '#include "dxvk_state_cache.h"\n#include <sys/resource.h>\n')
replace(PMC,
        "    if (useStateCache != \"0\" && device->config().enableStateCache)\n      m_stateCache = new DxvkStateCache(device, this, passManager);\n  }",
        "    if (useStateCache != \"0\" && device->config().enableStateCache)\n      m_stateCache = new DxvkStateCache(device, this, passManager);\n\n"
        "    std::string asyncEnv = env::getEnvVar(\"DXVK_ASYNC\");\n"
        "#ifdef __ANDROID__\n"
        "    m_asyncEnabled = asyncEnv.empty() || asyncEnv != \"0\";\n"
        "#else\n"
        "    m_asyncEnabled = !asyncEnv.empty() && asyncEnv != \"0\";\n"
        "#endif\n"
        "    if (m_asyncEnabled) {\n"
        "      uint32_t n = 2;\n"
        "      std::string asyncThreads = env::getEnvVar(\"HP_DXVK_ASYNC_THREADS\");\n"
        "      if (!asyncThreads.empty()) {\n"
        "        int v = std::atoi(asyncThreads.c_str());\n"
        "        if (v >= 1 && v <= 4) n = uint32_t(v);\n"
        "      }\n"
        "      Logger::warn(str::format(\"hp: DXVK async pipeline compiler enabled (\", n, \" threads)\"));\n"
        "      for (uint32_t i = 0; i < n; i++)\n"
        "        m_asyncThreads.emplace_back([this] () { asyncWorkerFunc(); });\n"
        "    }\n  }")
replace(PMC,
        "  DxvkPipelineManager::~DxvkPipelineManager() {\n    \n  }",
        "  DxvkPipelineManager::~DxvkPipelineManager() {\n    stopWorkerThreads();\n  }\n\n"
        "  void DxvkPipelineManager::queueAsyncCompile(\n"
        "          DxvkGraphicsPipeline*           pipe,\n"
        "    const DxvkGraphicsPipelineStateInfo&  state,\n"
        "    const DxvkRenderPass*                 renderPass) {\n"
        "    { std::lock_guard<dxvk::mutex> lock(m_asyncMu);\n"
        "      if (m_asyncStop.load()) return;\n"
        "      m_asyncQueue.push({ pipe, state, renderPass });\n"
        "    }\n"
        "    m_asyncCv.notify_one();\n"
        "  }\n\n"
        "  void DxvkPipelineManager::asyncWorkerFunc() {\n"
        "    env::setThreadName(\"dxvk-async\");\n"
        "    setpriority(PRIO_PROCESS, 0, 10);\n"
        "    for (;;) {\n"
        "      AsyncJob job;\n"
        "      { std::unique_lock<dxvk::mutex> lock(m_asyncMu);\n"
        "        m_asyncCv.wait(lock, [this] () { return !m_asyncQueue.empty() || m_asyncStop.load(); });\n"
        "        if (m_asyncQueue.empty()) break;\n"
        "        job = std::move(m_asyncQueue.front());\n"
        "        m_asyncQueue.pop();\n"
        "      }\n"
        "      job.pipe->compilePipelineAsync(job.state, job.renderPass);\n"
        "    }\n"
        "  }")
replace(PMC,
        "  void DxvkPipelineManager::stopWorkerThreads() const {\n"
        "    if (m_stateCache != nullptr)\n"
        "      m_stateCache->stopWorkerThreads();\n  }",
        "  void DxvkPipelineManager::stopWorkerThreads() {\n"
        "    if (m_stateCache != nullptr)\n"
        "      m_stateCache->stopWorkerThreads();\n"
        "    { std::lock_guard<dxvk::mutex> lock(m_asyncMu);\n"
        "      m_asyncStop.store(true);\n"
        "    }\n"
        "    m_asyncCv.notify_all();\n"
        "    for (auto& t : m_asyncThreads)\n"
        "      if (t.joinable()) t.join();\n"
        "    m_asyncThreads.clear();\n  }")

replace(GC,
        "  DxvkGraphicsPipeline::~DxvkGraphicsPipeline() {\n"
        "    for (const auto& instance : m_pipelines)\n"
        "      this->destroyPipeline(instance.pipeline());\n  }",
        "  DxvkGraphicsPipeline::~DxvkGraphicsPipeline() {\n"
        "    for (const auto& instance : m_pipelines)\n"
        "      if (instance.pipeline())\n"
        "        this->destroyPipeline(instance.pipeline());\n  }")
# 1.10.3: getPipelineHandle/compilePipeline already double-check under
# dxvk::mutex and m_pipelines is a sync::List; the async path below keeps
# this project's design (placeholder instance + worker compile, create
# outside the lock) on the 1.10.3 signatures.
replace(GC, r'''  VkPipeline DxvkGraphicsPipeline::getPipelineHandle(
    const DxvkGraphicsPipelineStateInfo& state,
    const DxvkRenderPass*                renderPass) {
    DxvkGraphicsPipelineInstance* instance = this->findInstance(state, renderPass);

    if (unlikely(!instance)) {
      // Exit early if the state vector is invalid
      if (!this->validatePipelineState(state, true))
        return VK_NULL_HANDLE;

      // Prevent other threads from adding new instances and check again
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      instance = this->findInstance(state, renderPass);

      if (!instance) {
        // Keep pipeline object locked, at worst we're going to stall
        // a state cache worker and the current thread needs priority.
        instance = this->createInstance(state, renderPass);
        this->writePipelineStateToCache(state, renderPass->format());
      }
    }

    return instance->pipeline();
  }


  void DxvkGraphicsPipeline::compilePipeline(
    const DxvkGraphicsPipelineStateInfo& state,
    const DxvkRenderPass*                renderPass) {
    // Exit early if the state vector is invalid
    if (!this->validatePipelineState(state, false))
      return;

    // Keep the object locked while compiling a pipeline since compiling
    // similar pipelines concurrently is fragile on some drivers
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (!this->findInstance(state, renderPass))
      this->createInstance(state, renderPass);
  }''',
r'''  VkPipeline DxvkGraphicsPipeline::getPipelineHandle(
    const DxvkGraphicsPipelineStateInfo& state,
    const DxvkRenderPass*                renderPass) {
    DxvkGraphicsPipelineInstance* instance = this->findInstance(state, renderPass);
    if (instance)
      return instance->pipeline();

    if (!this->validatePipelineState(state, true))
      return VK_NULL_HANDLE;

    if (m_pipeMgr->asyncEnabled()
     && !m_flags.test(DxvkGraphicsPipelineFlag::HasTransformFeedback)) {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      instance = this->findInstance(state, renderPass);
      if (instance)
        return instance->pipeline();
      m_pipelines.emplace(state, renderPass, VK_NULL_HANDLE);
      m_pipeMgr->queueAsyncCompile(this, state, renderPass);
      return VK_NULL_HANDLE;
    }

    VkPipeline handle = this->createPipeline(state, renderPass);
    if (!handle)
      return VK_NULL_HANDLE;

    bool inserted = false;
    {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      instance = this->findInstance(state, renderPass);
      if (instance) {
        if (!instance->pipeline()) { instance->setPipeline(handle); inserted = true; }
        else { this->destroyPipeline(handle); handle = instance->pipeline(); }
      } else {
        m_pipelines.emplace(state, renderPass, handle);
        inserted = true;
      }
    }
    if (inserted) {
      m_pipeMgr->m_numGraphicsPipelines += 1;
      this->writePipelineStateToCache(state, renderPass->format());
      m_pipeMgr->m_cache->noteCompiled();
    }
    return handle;
  }


  void DxvkGraphicsPipeline::compilePipeline(
    const DxvkGraphicsPipelineStateInfo& state,
    const DxvkRenderPass*                renderPass) {
    {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      DxvkGraphicsPipelineInstance* instance = this->findInstance(state, renderPass);
      if (instance && instance->pipeline())
        return;
    }
    if (!this->validatePipelineState(state, false))
      return;
    VkPipeline handle = this->createPipeline(state, renderPass);
    if (!handle)
      return;
    bool inserted = false;
    {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      DxvkGraphicsPipelineInstance* instance = this->findInstance(state, renderPass);
      if (instance) {
        if (!instance->pipeline()) { instance->setPipeline(handle); inserted = true; }
        else { this->destroyPipeline(handle); }
      } else {
        m_pipelines.emplace(state, renderPass, handle);
        inserted = true;
      }
    }
    if (inserted) {
      m_pipeMgr->m_numGraphicsPipelines += 1;
      m_pipeMgr->m_cache->noteCompiled();
    }
  }


  void DxvkGraphicsPipeline::compilePipelineAsync(
    const DxvkGraphicsPipelineStateInfo& state,
    const DxvkRenderPass*                renderPass) {
    this->compilePipeline(state, renderPass);
    this->writePipelineStateToCache(state, renderPass->format());
  }''')

# Also release spinlock during compute pipeline creation & mark cache dirty
replace(CC, r'''  VkPipeline DxvkComputePipeline::getPipelineHandle(
    const DxvkComputePipelineStateInfo& state) {
    DxvkComputePipelineInstance* instance = this->findInstance(state);

    if (unlikely(!instance)) {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      instance = this->findInstance(state);

      if (!instance) {
        instance = this->createInstance(state);
        this->writePipelineStateToCache(state);
      }
    }

    return instance->pipeline();
  }


  void DxvkComputePipeline::compilePipeline(
    const DxvkComputePipelineStateInfo& state) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (!this->findInstance(state))
      this->createInstance(state);
  }''',
r'''  VkPipeline DxvkComputePipeline::getPipelineHandle(
    const DxvkComputePipelineStateInfo& state) {
    DxvkComputePipelineInstance* instance = this->findInstance(state);
    if (instance)
      return instance->pipeline();

    VkPipeline handle = this->createPipeline(state);
    if (!handle)
      return VK_NULL_HANDLE;

    bool inserted = false;
    {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      instance = this->findInstance(state);
      if (instance) { this->destroyPipeline(handle); handle = instance->pipeline(); }
      else { m_pipelines.emplace(state, handle); inserted = true; }
    }
    if (inserted) {
      m_pipeMgr->m_numComputePipelines += 1;
      this->writePipelineStateToCache(state);
      m_pipeMgr->m_cache->noteCompiled();
    }
    return handle;
  }


  void DxvkComputePipeline::compilePipeline(
    const DxvkComputePipelineStateInfo& state) {
    {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      if (this->findInstance(state))
        return;
    }
    VkPipeline handle = this->createPipeline(state);
    if (!handle)
      return;
    bool inserted = false;
    {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      if (this->findInstance(state)) { this->destroyPipeline(handle); }
      else { m_pipelines.emplace(state, handle); inserted = true; }
    }
    if (inserted) {
      m_pipeMgr->m_numComputePipelines += 1;
      m_pipeMgr->m_cache->noteCompiled();
    }
  }''')

# Lower state-cache compiler thread count (2 on Android) & priority (nice +10) so pre-warming
# does not starve Unity's main thread or job workers.
replace(SCC,
        '#include "dxvk_state_cache.h"\n',
        '#include "dxvk_state_cache.h"\n#include <sys/resource.h>\n')
replace(SCC,
        "      if (numWorkers <  1) numWorkers =  1;\n"
        "      if (numWorkers > 32) numWorkers = 32;\n"
        "\n"
        "      if (m_device->config().numCompilerThreads > 0)\n"
        "        numWorkers = m_device->config().numCompilerThreads;\n",
        "      if (numWorkers <  1) numWorkers =  1;\n"
        "      if (numWorkers > 32) numWorkers = 32;\n"
        "\n"
        "      if (m_device->config().numCompilerThreads > 0)\n"
        "        numWorkers = m_device->config().numCompilerThreads;\n"
        "\n"
        "#ifdef __ANDROID__\n"
        "      {\n"
        "        uint32_t maxAndroidWorkers = 2;\n"
        "        std::string scThreads = env::getEnvVar(\"HP_DXVK_ASYNC_THREADS\");\n"
        "        if (!scThreads.empty()) {\n"
        "          int v = std::atoi(scThreads.c_str());\n"
        "          if (v >= 1 && v <= 4) maxAndroidWorkers = uint32_t(v);\n"
        "        }\n"
        "        if (numWorkers > maxAndroidWorkers) numWorkers = maxAndroidWorkers;\n"
        "      }\n"
        "#endif\n")
replace(SCC,
        '    env::setThreadName("dxvk-shader");\n',
        '    env::setThreadName("dxvk-shader");\n    setpriority(PRIO_PROCESS, 0, 10);\n')

# ---- Android/Adreno: fence-backed DxvkGpuEvent (avoid broken host vkGetEventStatus) -------------
# Qualcomm Adreno Vulkan drivers fail to observe GPU vkCmdSetEvent via host vkGetEventStatus
# (returns VK_EVENT_RESET forever), causing UE5's D3D11_QUERY_EVENT sync loop to stall ~1.2 s/frame.
# Track the event with DxvkAccess::Write on the command list so isInUse(Write) clears as soon as
# the command list's VkFence completes on the GPU.
replace("src/dxvk/dxvk_context.cpp",
        "    m_cmd->trackResource<DxvkAccess::None>(event);\n",
        "#ifdef __ANDROID__\n"
        "    m_cmd->trackResource<DxvkAccess::Write>(event);\n"
        "#else\n"
        "    m_cmd->trackResource<DxvkAccess::None>(event);\n"
        "#endif\n")
replace("src/dxvk/dxvk_gpu_event.cpp",
        "    VkResult status = m_vkd->vkGetEventStatus(\n"
        "      m_vkd->device(), m_handle.event);\n",
        "#ifdef __ANDROID__\n"
        "    return this->isInUse(DxvkAccess::Write)\n"
        "      ? DxvkGpuEventStatus::Pending\n"
        "      : DxvkGpuEventStatus::Signaled;\n"
        "#endif\n"
        "    VkResult status = m_vkd->vkGetEventStatus(\n"
        "      m_vkd->device(), m_handle.event);\n")

# ---- Android SurfaceFlinger: force opaque alpha = 1.0 on swapchain present ---------------------
# UE5's PostProcessTonemap writes alpha=0 into DXGI_FORMAT_R10G10B10A2_UNORM backbuffers while
# 2D UMG UI writes alpha=1. Android SurfaceFlinger / screencap composites SurfaceView RGBA_8888
# alpha over the black window background, making the entire 3D scene invisible unless present
# forces o_color.a = 1.0f.
for _pf in (
    "src/dxvk/shaders/dxvk_present_frag.frag",
    "src/dxvk/shaders/dxvk_present_frag_blit.frag",
    "src/dxvk/shaders/dxvk_present_frag_ms.frag",
    "src/dxvk/shaders/dxvk_present_frag_ms_amd.frag",
):
    replace(_pf,
            "      o_color.a);\n"
            "  }\n"
            "}",
            "      1.0f);\n"
            "  }\n"
            "  o_color.a = 1.0f;\n"
            "}")

# ---- Qualcomm Adreno proprietary driver: guard mega compute uber-shaders -----------------------
# Adreno 830 proprietary compiler (E031.47.18.49 / driver 0800.72) hangs the GPU watchdog
# (Adreno-GSL log_gpu_snapshot -> VK_ERROR_DEVICE_LOST) on >200 KB single-workgroup compute
# uber-shaders with dozens of nested loops and OpControlBarriers (e.g. RE Engine 310 KB
# GPU cloth/chain solver). Record uncompressed SPIR-V size once at shader creation and skip
# dispatching mega compute shaders on Qualcomm proprietary drivers (HP_ADRENO_SAFE_CS=0 opts out).
replace("src/dxvk/dxvk_shader.h",
        "    std::string debugName() const {\n      return m_key.toString();\n    }\n",
        "    std::string debugName() const {\n      return m_key.toString();\n    }\n\n"
        "    size_t spirvBytes() const {\n      return m_spirvBytes;\n    }\n")
replace("src/dxvk/dxvk_shader.h",
        "    DxvkShaderCreateInfo          m_info;\n"
        "    SpirvCompressedBuffer         m_code;\n",
        "    DxvkShaderCreateInfo          m_info;\n"
        "    SpirvCompressedBuffer         m_code;\n"
        "    size_t                        m_spirvBytes = 0;\n")
replace("src/dxvk/dxvk_shader.cpp",
        "  : m_info(info), m_code(spirv) {",
        "  : m_info(info), m_code(spirv), m_spirvBytes(spirv.size()) {")
replace("src/dxvk/dxvk_context.cpp",
        '#include "dxvk_context.h"\n',
        '#include "dxvk_context.h"\n#include <algorithm>\n#include <cstdlib>\n#include <cstring>\n#include <mutex>\n#include <unordered_set>\n')
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::dispatch(\n          uint32_t x,\n          uint32_t y,\n          uint32_t z) {\n",
        "  static bool hpAdrenoSkipMegaCs(const Rc<DxvkDevice>& dev, const Rc<DxvkShader>& cs) {\n"
        "    if (cs == nullptr) return false;\n"
        "    if (const char* sk = getenv(\"HP_SKIP_SHADERS\")) {\n"
        "      if (*sk && cs->debugName().find(sk) != std::string::npos) return true;\n"
        "    }\n"
        "    static int safeCs = -1;\n"
        "    if (safeCs < 0) { const char* e = getenv(\"HP_ADRENO_SAFE_CS\"); safeCs = (e && *e) ? atoi(e) : 1; }\n"
        "    if (!safeCs) return false;\n"
        "    const auto& drv = dev->adapter()->devicePropertiesExt().khrDeviceDriverProperties;\n"
        "    if (drv.driverID != VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR) return false;\n"
        "    if (cs->spirvBytes() < 200000u) return false;\n"
        "    static std::mutex mu;\n"
        "    static std::unordered_set<size_t> logged;\n"
        "    size_t h = cs->getHash();\n"
        "    std::lock_guard<std::mutex> lk(mu);\n"
        "    if (logged.insert(h).second)\n"
        "      Logger::warn(str::format(\"hp: Qualcomm Adreno guard skipping mega compute shader \", cs->debugName(), \" (\", cs->spirvBytes(), \" B)\"));\n"
        "    return true;\n"
        "  }\n\n"
        "  void DxvkContext::dispatch(\n          uint32_t x,\n          uint32_t y,\n          uint32_t z) {\n"
        "    if (hpAdrenoSkipMegaCs(m_device, m_state.cp.shaders.cs)) return;\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::dispatchIndirect(\n          VkDeviceSize      offset) {\n",
        "  void DxvkContext::dispatchIndirect(\n          VkDeviceSize      offset) {\n"
        "    if (hpAdrenoSkipMegaCs(m_device, m_state.cp.shaders.cs)) return;\n")

# ---- Qualcomm Adreno VK_EXT_memory_budget quirk & UMA Android VRAM cap ---------
# Adreno proprietary Vulkan drivers advertise VK_EXT_memory_budget but can report
# heapBudget[i] == 0, causing DXGI QueryVideoMemoryInfo() to return 0.00 GB Budget
# and forcing RE Engine into Low-VRAM eviction mode with a red "0.00 GB" warning.
# Fall back to 60% of the physical heap size whenever heapBudget is 0, and cap
# reported local VRAM on Android UMA devices at 8 GiB so high-RAM handhelds stay
# safely inside Android LMK headroom while unlocking High textures cleanly.
replace("src/dxvk/dxvk_adapter.cpp",
        "      if (m_hasMemoryBudget) {\n"
        "        info.heaps[i].memoryBudget    = memBudget.heapBudget[i];\n"
        "        info.heaps[i].memoryAllocated = memBudget.heapUsage[i];\n"
        "      } else {\n"
        "        info.heaps[i].memoryBudget    = memProps.memoryProperties.memoryHeaps[i].size;\n"
        "        info.heaps[i].memoryAllocated = m_heapAlloc[i].load();\n"
        "      }",
        "      VkDeviceSize heapSize = memProps.memoryProperties.memoryHeaps[i].size;\n"
        "      if (m_hasMemoryBudget && memBudget.heapBudget[i] > 0) {\n"
        "        info.heaps[i].memoryBudget    = memBudget.heapBudget[i];\n"
        "        info.heaps[i].memoryAllocated = memBudget.heapUsage[i];\n"
        "      } else {\n"
        "        info.heaps[i].memoryBudget    = (heapSize * 6) / 10;\n"
        "        info.heaps[i].memoryAllocated = m_heapAlloc[i].load();\n"
        "      }")
replace("src/dxgi/dxgi_adapter.cpp",
        "    pVideoMemoryInfo->AvailableForReservation = pVideoMemoryInfo->Budget / 2;\n"
        "    pVideoMemoryInfo->CurrentReservation      = m_memReservation[segmentId];\n"
        "    return S_OK;",
        "#ifdef __ANDROID__\n"
        "    if (MemorySegmentGroup == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {\n"
        "      const UINT64 kUmaMax = 8ull << 30;\n"
        "      if (pVideoMemoryInfo->Budget > kUmaMax)\n"
        "        pVideoMemoryInfo->Budget = kUmaMax;\n"
        "    }\n"
        "#endif\n"
        "    static bool s_loggedVmem = false;\n"
        "    if (!s_loggedVmem && MemorySegmentGroup == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {\n"
        "      s_loggedVmem = true;\n"
        "      Logger::info(str::format(\"DXGI: QueryVideoMemoryInfo(LOCAL) budget=\",\n"
        "        (pVideoMemoryInfo->Budget >> 20), \" MiB usage=\",\n"
        "        (pVideoMemoryInfo->CurrentUsage >> 20), \" MiB\"));\n"
        "    }\n"
        "    pVideoMemoryInfo->AvailableForReservation = pVideoMemoryInfo->Budget / 2;\n"
        "    pVideoMemoryInfo->CurrentReservation      = m_memReservation[segmentId];\n"
        "    return S_OK;")
replace("src/dxgi/dxgi_adapter.cpp",
        "    pDesc->DedicatedVideoMemory           = deviceMemory;",
        "#ifdef __ANDROID__\n"
        "    if (deviceMemory > (8ull << 30))\n"
        "      deviceMemory = (8ull << 30);\n"
        "#endif\n"
        "    pDesc->DedicatedVideoMemory           = deviceMemory;")

# ---- Custom Vulkan driver hook (libadrenotools / Turnip / user custom .zip/.so) ----------------
replace("src/vulkan/vulkan_loader.cpp",
        "  static const PFN_vkGetInstanceProcAddr GetInstanceProcAddr = vkGetInstanceProcAddr;\n",
        "  static PFN_vkGetInstanceProcAddr GetInstanceProcAddr = vkGetInstanceProcAddr;\n"
        "  extern \"C\" void dxvkAndroidSetInstanceProcAddr(void* entry) {\n"
        "    if (entry) GetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(entry);\n"
        "  }\n")

# ---- Rc<T> noexcept move + self-assignment skip + DxvkBufferTracker pre-reserve + redundant VB/IB bind skip ----
replace("src/util/rc/util_rc_ptr.h",
        "    Rc(Rc&& other)\n"
        "    : m_object(other.m_object) {\n"
        "      other.m_object = nullptr;\n"
        "    }\n"
        "    \n"
        "    template<typename Tx>\n"
        "    Rc(Rc<Tx>&& other)\n"
        "    : m_object(other.m_object) {\n"
        "      other.m_object = nullptr;\n"
        "    }\n"
        "    \n"
        "    Rc& operator = (std::nullptr_t) {\n"
        "      this->decRef();\n"
        "      m_object = nullptr;\n"
        "      return *this;\n"
        "    }\n"
        "    \n"
        "    Rc& operator = (const Rc& other) {\n"
        "      other.incRef();\n"
        "      this->decRef();\n"
        "      m_object = other.m_object;\n"
        "      return *this;\n"
        "    }\n"
        "    \n"
        "    template<typename Tx>\n"
        "    Rc& operator = (const Rc<Tx>& other) {\n"
        "      other.incRef();\n"
        "      this->decRef();\n"
        "      m_object = other.m_object;\n"
        "      return *this;\n"
        "    }\n"
        "    \n"
        "    Rc& operator = (Rc&& other) {\n"
        "      this->decRef();\n"
        "      this->m_object = other.m_object;\n"
        "      other.m_object = nullptr;\n"
        "      return *this;\n"
        "    }\n"
        "    \n"
        "    template<typename Tx>\n"
        "    Rc& operator = (Rc<Tx>&& other) {\n"
        "      this->decRef();\n"
        "      this->m_object = other.m_object;\n"
        "      other.m_object = nullptr;\n"
        "      return *this;\n"
        "    }",
        "    Rc(Rc&& other) noexcept\n"
        "    : m_object(other.m_object) {\n"
        "      other.m_object = nullptr;\n"
        "    }\n"
        "    \n"
        "    template<typename Tx>\n"
        "    Rc(Rc<Tx>&& other) noexcept\n"
        "    : m_object(other.m_object) {\n"
        "      other.m_object = nullptr;\n"
        "    }\n"
        "    \n"
        "    Rc& operator = (std::nullptr_t) {\n"
        "      this->decRef();\n"
        "      m_object = nullptr;\n"
        "      return *this;\n"
        "    }\n"
        "    \n"
        "    Rc& operator = (const Rc& other) {\n"
        "      if (m_object != other.m_object) {\n"
        "        other.incRef();\n"
        "        this->decRef();\n"
        "        m_object = other.m_object;\n"
        "      }\n"
        "      return *this;\n"
        "    }\n"
        "    \n"
        "    template<typename Tx>\n"
        "    Rc& operator = (const Rc<Tx>& other) {\n"
        "      if (m_object != other.m_object) {\n"
        "        other.incRef();\n"
        "        this->decRef();\n"
        "        m_object = other.m_object;\n"
        "      }\n"
        "      return *this;\n"
        "    }\n"
        "    \n"
        "    Rc& operator = (Rc&& other) noexcept {\n"
        "      if (this != &other) {\n"
        "        this->decRef();\n"
        "        this->m_object = other.m_object;\n"
        "        other.m_object = nullptr;\n"
        "      }\n"
        "      return *this;\n"
        "    }\n"
        "    \n"
        "    template<typename Tx>\n"
        "    Rc& operator = (Rc<Tx>&& other) noexcept {\n"
        "      this->decRef();\n"
        "      this->m_object = other.m_object;\n"
        "      other.m_object = nullptr;\n"
        "      return *this;\n"
        "    }")
replace("src/dxvk/dxvk_buffer.cpp",
        "  DxvkBufferTracker:: DxvkBufferTracker() { }\n"
        "  DxvkBufferTracker::~DxvkBufferTracker() { }\n"
        "  \n"
        "  \n"
        "  void DxvkBufferTracker::reset() {\n"
        "    std::sort(m_entries.begin(), m_entries.end(),\n"
        "      [] (const Entry& a, const Entry& b) {\n"
        "        return a.slice.handle < b.slice.handle;\n"
        "      });",
        "  DxvkBufferTracker:: DxvkBufferTracker() { m_entries.reserve(256); }\n"
        "  DxvkBufferTracker::~DxvkBufferTracker() { }\n"
        "  \n"
        "  \n"
        "  void DxvkBufferTracker::reset() {\n"
        "    if (m_entries.size() > 1)\n"
        "      std::sort(m_entries.begin(), m_entries.end(),\n"
        "        [] (const Entry& a, const Entry& b) {\n"
        "          return a.slice.handle < b.slice.handle;\n"
        "        });")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::bindIndexBuffer(\n"
        "    const DxvkBufferSlice&      buffer,\n"
        "          VkIndexType           indexType) {\n"
        "    if (!m_state.vi.indexBuffer.matchesBuffer(buffer))\n"
        "      m_vbTracked.clr(MaxNumVertexBindings);",
        "  void DxvkContext::bindIndexBuffer(\n"
        "    const DxvkBufferSlice&      buffer,\n"
        "          VkIndexType           indexType) {\n"
        "    if (m_state.vi.indexBuffer.matches(buffer) && m_state.vi.indexType == indexType)\n"
        "      return;\n"
        "    if (!m_state.vi.indexBuffer.matchesBuffer(buffer))\n"
        "      m_vbTracked.clr(MaxNumVertexBindings);")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::bindVertexBuffer(\n"
        "          uint32_t              binding,\n"
        "    const DxvkBufferSlice&      buffer,\n"
        "          uint32_t              stride) {\n"
        "    if (!m_state.vi.vertexBuffers[binding].matchesBuffer(buffer))\n"
        "      m_vbTracked.clr(binding);\n"
        "\n"
        "    m_state.vi.vertexBuffers[binding] = buffer;\n"
        "    m_flags.set(DxvkContextFlag::GpDirtyVertexBuffers);\n"
        "    \n"
        "    if (unlikely(m_state.vi.vertexStrides[binding] != stride)) {\n"
        "      m_state.vi.vertexStrides[binding] = stride;\n"
        "      m_flags.set(DxvkContextFlag::GpDirtyPipelineState);\n"
        "    }\n"
        "  }",
        "  void DxvkContext::bindVertexBuffer(\n"
        "          uint32_t              binding,\n"
        "    const DxvkBufferSlice&      buffer,\n"
        "          uint32_t              stride) {\n"
        "    if (m_state.vi.vertexBuffers[binding].matches(buffer)\n"
        "     && m_state.vi.vertexStrides[binding] == stride)\n"
        "      return;\n"
        "    if (!m_state.vi.vertexBuffers[binding].matchesBuffer(buffer))\n"
        "      m_vbTracked.clr(binding);\n"
        "\n"
        "    m_state.vi.vertexBuffers[binding] = buffer;\n"
        "    m_flags.set(DxvkContextFlag::GpDirtyVertexBuffers);\n"
        "    \n"
        "    if (unlikely(m_state.vi.vertexStrides[binding] != stride)) {\n"
        "      m_state.vi.vertexStrides[binding] = stride;\n"
        "      m_flags.set(DxvkContextFlag::GpDirtyPipelineState);\n"
        "    }\n"
        "  }")

# ---- Adreno TBDR & GPU optimization A/B switches + HP_GPU_PROF hardware timestamp profiler ----
# 1) Full implicit-flush control for ExecuteCommandList / UpdateSubresource* (HP_DXVK_FULL_NO_IFLUSH=1)
replace("src/d3d11/d3d11_context_imm.cpp",
        "    // As an optimization, flush everything if the\n"
        "    // number of pending draw calls is high enough.\n"
        "    FlushImplicit(FALSE);",
        "    static int fullNoIflush = -1;\n"
        "    if (fullNoIflush < 0) { const char* e = getenv(\"HP_DXVK_FULL_NO_IFLUSH\"); fullNoIflush = (e && atoi(e) != 0) ? 1 : 0; }\n"
        "    if (!fullNoIflush) FlushImplicit(FALSE);")
# 1.10.3 UpdateSubresource/UpdateSubresource1 no longer FlushImplicit
# (they delegate to UpdateResource), so the FULL_NO_IFLUSH patches for them
# are not carried over; ExecuteCommandList above still has the switch.

# 1b) Optional FlushImplicit interval override (HP_DXVK_FLUSH_US; default stays MinFlushIntervalUs=750
# because larger intervals lower KGSL gpu_busy below msm-adreno-tz ramp thresholds on Adreno 730 Turnip)
# + Render-Pass-Aware Implicit Flush (HP_DXVK_RP_SAFE_FLUSH, default 1 on Android with TBDR_OPT):
# never splits an active render pass (e.g. 527-draw 4-MRT G-buffer or 270-draw shadow map) on a
# 750 us timer heuristic; defers the submit until the natural end of the active render pass (next
# RT switch or compute dispatch), eliminating mid-G-buffer GMEM spills while keeping GPU 99% fed.
replace("src/d3d11/d3d11_context_imm.cpp",
        "      uint32_t delay = MinFlushIntervalUs\n"
        "                     + IncFlushIntervalUs * pending;\n",
        "      static int hpFlushUs = -1;\n"
        "      if (hpFlushUs < 0) {\n"
        "        const char* e = getenv(\"HP_DXVK_FLUSH_US\");\n"
        "        hpFlushUs = (e && *e) ? atoi(e) : int(MinFlushIntervalUs);\n"
        "      }\n"
        "      uint32_t baseUs = uint32_t(hpFlushUs > 0 ? hpFlushUs : int(MinFlushIntervalUs));\n"
        "      uint32_t incUs  = baseUs > MinFlushIntervalUs ? (baseUs / 3) : uint32_t(IncFlushIntervalUs);\n"
        "      uint32_t delay  = baseUs + incUs * pending;\n")
replace("src/d3d11/d3d11_context_imm.cpp",
        "      // Prevent flushing too often in short intervals.\n"
        "      if (now - m_lastFlush >= std::chrono::microseconds(delay))\n"
        "        Flush();\n",
        "      // Prevent flushing too often in short intervals.\n"
        "      if (now - m_lastFlush >= std::chrono::microseconds(delay)) {\n"
        "        static int rpSafe = -1;\n"
        "        if (rpSafe < 0) {\n"
        "          const char* e = getenv(\"HP_DXVK_RP_SAFE_FLUSH\");\n"
        "          const char* t = getenv(\"HP_DXVK_TBDR_OPT\");\n"
        "#ifdef __ANDROID__\n"
        "          int tbdr = (t && *t) ? atoi(t) : 1;\n"
        "          rpSafe = (e && *e) ? atoi(e) : tbdr;\n"
        "#else\n"
        "          rpSafe = (e && *e) ? atoi(e) : 0;\n"
        "#endif\n"
        "        }\n"
        "        if (rpSafe > 0)\n"
        "          HpFlushImplicit();\n"
        "        else\n"
        "          Flush();\n"
        "      }\n")

# 2) Disable robustBufferAccess / robustBufferAccess2 / robustImageAccess2 on Android by default
# (keeps nullDescriptor = VK_TRUE for D3D11 safety; HP_DXVK_NO_ROBUST=0 re-enables bounds checks).
replace("src/d3d11/d3d11_device.cpp",
        "    enabled.core.features.robustBufferAccess                      = VK_TRUE;\n",
        "    const std::string hpNoRobEnv = env::getEnvVar(\"HP_DXVK_NO_ROBUST\");\n"
        "#ifdef __ANDROID__\n"
        "    const bool hpNoRobust = hpNoRobEnv.empty() || hpNoRobEnv != \"0\";\n"
        "#else\n"
        "    const bool hpNoRobust = !hpNoRobEnv.empty() && hpNoRobEnv != \"0\";\n"
        "#endif\n"
        "    enabled.core.features.robustBufferAccess                      = hpNoRobust ? VK_FALSE : VK_TRUE;\n")
replace("src/d3d11/d3d11_device.cpp",
        "    enabled.extRobustness2.robustBufferAccess2                    = supported.extRobustness2.robustBufferAccess2;\n"
        "    enabled.extRobustness2.robustImageAccess2                     = supported.extRobustness2.robustImageAccess2;\n",
        "    enabled.extRobustness2.robustBufferAccess2                    = hpNoRobust ? VK_FALSE : supported.extRobustness2.robustBufferAccess2;\n"
        "    enabled.extRobustness2.robustImageAccess2                     = hpNoRobust ? VK_FALSE : supported.extRobustness2.robustImageAccess2;\n"
        "    if (hpNoRobust) Logger::info(\"hp: robustBuffer/ImageAccess disabled on Android (nullDescriptor kept)\");\n")

# 3) Env overrides for ignoreGraphicsBarriers, invariantPosition (default false on Android), useRawSsbo
replace("src/d3d11/d3d11_options.cpp",
        "#include <unordered_map>\n",
        "#include <cstdlib>\n#include <cstring>\n#include <unordered_map>\n")
replace("src/d3d11/d3d11_options.cpp",
        "    this->ignoreGraphicsBarriers = config.getOption<bool>(\"d3d11.ignoreGraphicsBarriers\", false);\n",
        "    this->ignoreGraphicsBarriers = config.getOption<bool>(\"d3d11.ignoreGraphicsBarriers\", false);\n"
        "    if (const char* e = getenv(\"HP_DXVK_IGB\")) if (!strcmp(e, \"1\")) this->ignoreGraphicsBarriers = true;\n")
replace("src/d3d11/d3d11_options.cpp",
        "    this->invariantPosition     = config.getOption<bool>(\"d3d11.invariantPosition\", true);\n",
        "#ifdef __ANDROID__\n"
        "    this->invariantPosition     = config.getOption<bool>(\"d3d11.invariantPosition\", false);\n"
        "#else\n"
        "    this->invariantPosition     = config.getOption<bool>(\"d3d11.invariantPosition\", true);\n"
        "#endif\n"
        "    if (const char* e = getenv(\"HP_DXVK_NO_INVPOS\")) this->invariantPosition = (!strcmp(e, \"0\"));\n")
replace("src/dxvk/dxvk_options.cpp",
        "#include \"dxvk_options.h\"\n",
        "#include \"dxvk_options.h\"\n#include <cstdlib>\n#include <cstring>\n")
replace("src/dxvk/dxvk_options.cpp",
        "    useRawSsbo            = config.getOption<Tristate>(\"dxvk.useRawSsbo\",             Tristate::Auto);\n",
        "    useRawSsbo            = config.getOption<Tristate>(\"dxvk.useRawSsbo\",             Tristate::Auto);\n"
        "    if (const char* r = getenv(\"HP_DXVK_RAW_SSBO\")) {\n"
        "      if (!strcmp(r, \"1\")) useRawSsbo = Tristate::True; else if (!strcmp(r, \"0\")) useRawSsbo = Tristate::False;\n"
        "    }\n")

# 4) Render-pass subpass-dependency & TBDR storeOp optimization
#    - HP_DXVK_RP_OPT (default 2 on Android): omits unconditional 0->0 self-subpass dependency
#      (RE2 emits 0 RT readback barriers) and narrows 0->EXTERNAL stages so VS of Pass N+1 overlaps FS of Pass N.
#    - VK_QCOM_render_pass_store_ops / VK_EXT_load_store_op_none (HP_DXVK_TBDR_OPT, default 1 on Android):
#      uses VK_ATTACHMENT_STORE_OP_NONE_QCOM (1000301000) for read-only depth/stencil attachments so Adreno/Mali
#      TBDR GPUs never flush unmodified depth/stencil tiles from GMEM back to LPDDR5X RAM.
replace("src/dxvk/dxvk_extensions.h",
        "    DxvkExt khrCreateRenderPass2              = { VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,                DxvkExtMode::Optional };\n",
        "    DxvkExt khrCreateRenderPass2              = { VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,                DxvkExtMode::Optional };\n"
        "    DxvkExt extLoadStoreOpNone                = { \"VK_EXT_load_store_op_none\",                              DxvkExtMode::Optional };\n"
        "    DxvkExt qcomRenderPassStoreOps            = { \"VK_QCOM_render_pass_store_ops\",             DxvkExtMode::Optional };\n")
replace("src/dxvk/dxvk_adapter.cpp",
        "    std::array<DxvkExt*, 32> devExtensionList = {{\n",
        "    std::array<DxvkExt*, 34> devExtensionList = {{\n")
replace("src/dxvk/dxvk_adapter.cpp",
        "      &devExtensions.khrCreateRenderPass2,\n",
        "      &devExtensions.khrCreateRenderPass2,\n"
        "      &devExtensions.extLoadStoreOpNone,\n"
        "      &devExtensions.qcomRenderPassStoreOps,\n")
replace("src/dxvk/dxvk_renderpass.h",
        "    DxvkRenderPass(\n"
        "      const Rc<vk::DeviceFn>&       vkd,\n"
        "      const DxvkRenderPassFormat&   fmt);\n",
        "    DxvkRenderPass(\n"
        "      const Rc<vk::DeviceFn>&       vkd,\n"
        "      const DxvkRenderPassFormat&   fmt,\n"
        "            bool                    hasStoreOpNone = false);\n")
replace("src/dxvk/dxvk_renderpass.h",
        "    Rc<vk::DeviceFn>        m_vkd;\n"
        "    DxvkRenderPassFormat    m_format;\n"
        "    VkRenderPass            m_default;\n",
        "    Rc<vk::DeviceFn>        m_vkd;\n"
        "    DxvkRenderPassFormat    m_format;\n"
        "    bool                    m_hasStoreOpNone;\n"
        "    VkRenderPass            m_default;\n")
replace("src/dxvk/dxvk_renderpass.h",
        "    const DxvkDevice*               m_device;\n",
        "    const DxvkDevice*               m_device;\n"
        "    bool                            m_hasStoreOpNone = false;\n")
replace("src/dxvk/dxvk_renderpass.cpp",
        "#include \"dxvk_renderpass.h\"\n",
        "#include \"dxvk_renderpass.h\"\n"
        "#include <cstdlib>\n"
        "#ifndef VK_ATTACHMENT_STORE_OP_NONE_QCOM\n"
        "#define VK_ATTACHMENT_STORE_OP_NONE_QCOM ((VkAttachmentStoreOp)1000301000)\n"
        "#endif\n")
replace("src/dxvk/dxvk_renderpass.cpp",
        "  DxvkRenderPass::DxvkRenderPass(\n"
        "    const Rc<vk::DeviceFn>&       vkd,\n"
        "    const DxvkRenderPassFormat&   fmt)\n"
        "  : m_vkd(vkd), m_format(fmt),\n"
        "    m_default(createRenderPass(DxvkRenderPassOps())) {",
        "  DxvkRenderPass::DxvkRenderPass(\n"
        "    const Rc<vk::DeviceFn>&       vkd,\n"
        "    const DxvkRenderPassFormat&   fmt,\n"
        "          bool                    hasStoreOpNone)\n"
        "  : m_vkd(vkd), m_format(fmt),\n"
        "    m_hasStoreOpNone(hasStoreOpNone),\n"
        "    m_default(createRenderPass(DxvkRenderPassOps())) {")
replace("src/dxvk/dxvk_renderpass.cpp",
        "      desc.loadOp         = ops.depthOps.loadOpD;\n"
        "      desc.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;\n"
        "      desc.stencilLoadOp  = ops.depthOps.loadOpS;\n"
        "      desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;\n",
        "      static int tbdrStore = -1;\n"
        "      if (tbdrStore < 0) { const char* e = getenv(\"HP_DXVK_TBDR_OPT\"); tbdrStore = (e && *e) ? atoi(e) : 1; }\n"
        "      bool roD = m_hasStoreOpNone && tbdrStore > 0\n"
        "              && (m_format.depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL\n"
        "               || m_format.depth.layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);\n"
        "      bool roS = m_hasStoreOpNone && tbdrStore > 0\n"
        "              && (m_format.depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL\n"
        "               || m_format.depth.layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);\n"
        "      desc.loadOp         = ops.depthOps.loadOpD;\n"
        "      desc.storeOp        = roD ? VK_ATTACHMENT_STORE_OP_NONE_QCOM : VK_ATTACHMENT_STORE_OP_STORE;\n"
        "      desc.stencilLoadOp  = ops.depthOps.loadOpS;\n"
        "      desc.stencilStoreOp = roS ? VK_ATTACHMENT_STORE_OP_NONE_QCOM : VK_ATTACHMENT_STORE_OP_STORE;\n")
replace("src/dxvk/dxvk_renderpass.cpp",
        "  DxvkRenderPassPool::DxvkRenderPassPool(const DxvkDevice* device)\n"
        "  : m_device(device) {\n"
        "    \n"
        "  }",
        "  DxvkRenderPassPool::DxvkRenderPassPool(const DxvkDevice* device)\n"
        "  : m_device(device) {\n"
        "    m_hasStoreOpNone = device->extensions().qcomRenderPassStoreOps\n"
        "                    || device->extensions().extLoadStoreOpNone;\n"
        "    if (m_hasStoreOpNone)\n"
        "      Logger::info(\"hp: TBDR read-only depth VK_ATTACHMENT_STORE_OP_NONE enabled\");\n"
        "  }")
replace("src/dxvk/dxvk_renderpass.cpp",
        "      std::tuple(m_device->vkd(), fmt));",
        "      std::tuple(m_device->vkd(), fmt, m_hasStoreOpNone));")
replace("src/dxvk/dxvk_renderpass.cpp",
        "    if (ops.barrier.srcStages & (\n"
        "          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |\n"
        "          VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT |\n"
        "          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) {\n"
        "      subpassDeps[subpassDepCount++] = { 0, 0,\n"
        "        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,\n"
        "        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,\n"
        "        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,\n"
        "        VK_ACCESS_SHADER_READ_BIT,\n"
        "        VK_DEPENDENCY_BY_REGION_BIT };\n"
        "    }\n\n"
        "    if (ops.barrier.srcStages && ops.barrier.dstStages) {\n"
        "      subpassDeps[subpassDepCount++] = {\n"
        "        0, VK_SUBPASS_EXTERNAL,\n"
        "        ops.barrier.srcStages,\n"
        "        ops.barrier.dstStages,\n"
        "        ops.barrier.srcAccess,\n"
        "        ops.barrier.dstAccess, 0 };\n"
        "    }",
        "    static int rpOpt = -1;\n"
        "    if (rpOpt < 0) {\n"
        "      const char* e = getenv(\"HP_DXVK_RP_OPT\");\n"
        "#ifdef __ANDROID__\n"
        "      rpOpt = (e && *e) ? atoi(e) : 2;\n"
        "#else\n"
        "      rpOpt = (e && *e) ? atoi(e) : 0;\n"
        "#endif\n"
        "    }\n"
        "    if (rpOpt < 1 && (ops.barrier.srcStages & (\n"
        "          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |\n"
        "          VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT |\n"
        "          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT))) {\n"
        "      subpassDeps[subpassDepCount++] = { 0, 0,\n"
        "        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,\n"
        "        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,\n"
        "        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,\n"
        "        VK_ACCESS_SHADER_READ_BIT,\n"
        "        VK_DEPENDENCY_BY_REGION_BIT };\n"
        "    }\n\n"
        "    if (ops.barrier.srcStages && ops.barrier.dstStages) {\n"
        "      VkPipelineStageFlags srcS = ops.barrier.srcStages;\n"
        "      VkPipelineStageFlags dstS = ops.barrier.dstStages;\n"
        "      if (rpOpt >= 2 && renderStages) {\n"
        "        if (srcS == VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) srcS = renderStages;\n"
        "        if (dstS == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)\n"
        "          dstS = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT\n"
        "               | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT\n"
        "               | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT\n"
        "               | VK_PIPELINE_STAGE_TRANSFER_BIT;\n"
        "      }\n"
        "      subpassDeps[subpassDepCount++] = {\n"
        "        0, VK_SUBPASS_EXTERNAL,\n"
        "        srcS, dstS,\n"
        "        ops.barrier.srcAccess,\n"
        "        ops.barrier.dstAccess, 0 };\n"
        "    }")

# 5) TBDR Full-Screen Opaque Overwrite LOAD_OP_DONT_CARE + Selective Deferred Clear Flushing
#    (HP_DXVK_TBDR_OPT, default 1 on Android):
#    (a) Fullscreen overwrite: checks fresh framebuffer BEFORE updateFramebuffer() runs (fixes
#        the earlier bug where GpRenderPassBound of pass N blocked pass N+1!), supports both
#        Draw(3/4/6) and DrawIndexed(3/4/6) with 0 vertex bindings, triangle list/strip, allows
#        depthTest=ALWAYS, and matches colorWriteMask against each VkFormat's actual channel mask
#        (R=0x1, RG=0x3, RGB/B10G11R11=0x7, RGBA=0xF).
#    (b) Selective m_deferredClears: compute dispatches (commitComputeState), unrelated SRV binds
#        (prepareImage), and depth prepasses (flushClears(true)) no longer flush unrelated pending
#        RT clears (like G-buffer MRTs) into standalone 0-draw RAM-write passes; those clears stay
#        deferred until their own render pass opens with hardware GMEM LOAD_OP_CLEAR.
#    (c) Silence per-frame D3D11 CopyImage texel-size FUSE logging storm (log once per format pair).
replace("src/d3d11/d3d11_context.cpp",
        "    if (dstFormatInfo->elementSize != srcFormatInfo->elementSize) {\n"
        "      Logger::err(\"D3D11: CopyImage: Incompatible texel size\");\n"
        "      return;\n"
        "    }\n",
        "    if (dstFormatInfo->elementSize != srcFormatInfo->elementSize) {\n"
        "      static std::atomic<uint32_t> s_copyLogCount{0};\n"
        "      if (s_copyLogCount.fetch_add(1, std::memory_order_relaxed) < 8)\n"
        "        Logger::warn(str::format(\"D3D11: CopyImage: Incompatible texel size (src fmt=\",\n"
        "          int(pSrcTexture->GetPackedFormat()), \" sz=\", srcFormatInfo->elementSize,\n"
        "          \" -> dst fmt=\", int(pDstTexture->GetPackedFormat()), \" sz=\", dstFormatInfo->elementSize, \")\"));\n"
        "      return;\n"
        "    }\n")
replace("src/dxvk/dxvk_shader.h",
        "    ExportsViewportIndexLayerFromVertexStage,\n  };",
        "    ExportsViewportIndexLayerFromVertexStage,\n    HasDiscard,\n  };")
replace("src/dxvk/dxvk_shader.cpp",
        "      if (ins.opCode() == spv::OpCapability) {\n",
        "      if (ins.opCode() == spv::OpKill || ins.opCode() == spv::OpDemoteToHelperInvocationEXT)\n"
        "        m_flags.set(DxvkShaderFlag::HasDiscard);\n\n"
        "      if (ins.opCode() == spv::OpCapability) {\n")
replace("src/dxvk/dxvk_context.h",
        "    void flushClears(\n"
        "            bool                      useRenderPass);\n",
        "    void flushClears(\n"
        "            bool                      useRenderPass);\n\n"
        "    void hpFlushDeferredClearsForImage(\n"
        "      const Rc<DxvkImage>&            image,\n"
        "      const VkImageSubresourceRange&  subresources);\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::draw(\n"
        "          uint32_t vertexCount,\n"
        "          uint32_t instanceCount,\n"
        "          uint32_t firstVertex,\n"
        "          uint32_t firstInstance) {\n"
        "    if (this->commitGraphicsState<false, false>()) {\n",
        "  static bool hpTbdrOptEnabled() {\n"
        "    static int on = -1;\n"
        "    if (on < 0) {\n"
        "      const char* e = getenv(\"HP_DXVK_TBDR_OPT\");\n"
        "#ifdef __ANDROID__\n"
        "      on = (e && *e) ? atoi(e) : 1;\n"
        "#else\n"
        "      on = (e && *e) ? atoi(e) : 0;\n"
        "#endif\n"
        "    }\n"
        "    return on > 0;\n"
        "  }\n\n"
        "  static uint32_t hpFormatChannelMask(VkFormat fmt) {\n"
        "    switch (fmt) {\n"
        "      case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB:\n"
        "      case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:\n"
        "      case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT:\n"
        "        return 0x1u;\n"
        "      case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:\n"
        "      case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT:\n"
        "      case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT:\n"
        "        return 0x3u;\n"
        "      case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:\n"
        "      case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:\n"
        "      case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R16G16B16_SFLOAT: case VK_FORMAT_R32G32B32_SFLOAT:\n"
        "        return 0x7u;\n"
        "      default:\n"
        "        return 0xFu;\n"
        "    }\n"
        "  }\n\n"
        "  void DxvkContext::draw(\n"
        "          uint32_t vertexCount,\n"
        "          uint32_t instanceCount,\n"
        "          uint32_t firstVertex,\n"
        "          uint32_t firstInstance) {\n"
        "    m_hpFsOpaqueHint = instanceCount == 1 && (vertexCount == 3 || vertexCount == 4 || vertexCount == 6);\n"
        "    bool hpOk = this->commitGraphicsState<false, false>();\n"
        "    m_hpFsOpaqueHint = false;\n"
        "    if (hpOk) {\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::drawIndexed(\n"
        "          uint32_t indexCount,\n"
        "          uint32_t instanceCount,\n"
        "          uint32_t firstIndex,\n"
        "          uint32_t vertexOffset,\n"
        "          uint32_t firstInstance) {\n"
        "    if (this->commitGraphicsState<true, false>()) {\n",
        "  void DxvkContext::drawIndexed(\n"
        "          uint32_t indexCount,\n"
        "          uint32_t instanceCount,\n"
        "          uint32_t firstIndex,\n"
        "          uint32_t vertexOffset,\n"
        "          uint32_t firstInstance) {\n"
        "    m_hpFsOpaqueHint = instanceCount == 1 && (indexCount == 3 || indexCount == 4 || indexCount == 6);\n"
        "    bool hpOk = this->commitGraphicsState<true, false>();\n"
        "    m_hpFsOpaqueHint = false;\n"
        "    if (hpOk) {\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::flushClears(\n"
        "          bool                      useRenderPass) {\n"
        "    for (const auto& clear : m_deferredClears) {\n"
        "      int32_t attachmentIndex = -1;\n\n"
        "      if (useRenderPass && m_state.om.framebufferInfo.isFullSize(clear.imageView))\n"
        "        attachmentIndex = m_state.om.framebufferInfo.findAttachment(clear.imageView);\n\n"
        "      this->performClear(clear.imageView, attachmentIndex,\n"
        "        clear.discardAspects, clear.clearAspects, clear.clearValue);\n"
        "    }\n\n"
        "    m_deferredClears.clear();\n"
        "  }\n",
        "  void DxvkContext::hpFlushDeferredClearsForImage(\n"
        "    const Rc<DxvkImage>&            image,\n"
        "    const VkImageSubresourceRange&  subresources) {\n"
        "    if (m_deferredClears.empty() || image == nullptr)\n"
        "      return;\n"
        "    bool is3D = image->info().type == VK_IMAGE_TYPE_3D;\n"
        "    std::vector<DxvkDeferredClear> todo;\n"
        "    for (auto it = m_deferredClears.begin(); it != m_deferredClears.end(); ) {\n"
        "      if (it->imageView->image() == image\n"
        "       && (is3D || vk::checkSubresourceRangeOverlap(it->imageView->subresources(), subresources))) {\n"
        "        todo.push_back(*it);\n"
        "        it = m_deferredClears.erase(it);\n"
        "      } else {\n"
        "        ++it;\n"
        "      }\n"
        "    }\n"
        "    if (todo.empty())\n"
        "      return;\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound))\n"
        "      this->spillRenderPass(true);\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassSuspended) && m_state.om.framebufferInfo.renderPass() != nullptr) {\n"
        "      if (image->info().usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) {\n"
        "        for (uint32_t i = 0; i < MaxNumRenderTargets; i++) {\n"
        "          const DxvkAttachment& att = m_state.om.framebufferInfo.getColorTarget(i);\n"
        "          if (att.view != nullptr && att.view->image() == image\n"
        "           && (is3D || vk::checkSubresourceRangeOverlap(att.view->subresources(), subresources))) {\n"
        "            this->transitionColorAttachment(m_execBarriers, att, m_rtLayouts.color[i]);\n"
        "            m_rtLayouts.color[i] = image->info().layout;\n"
        "          }\n"
        "        }\n"
        "      } else if (image->info().usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) {\n"
        "        const DxvkAttachment& att = m_state.om.framebufferInfo.getDepthTarget();\n"
        "        if (att.view != nullptr && att.view->image() == image\n"
        "         && (is3D || vk::checkSubresourceRangeOverlap(att.view->subresources(), subresources))) {\n"
        "          this->transitionDepthAttachment(m_execBarriers, att, m_rtLayouts.depth);\n"
        "          m_rtLayouts.depth = image->info().layout;\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "    for (const auto& c : todo) {\n"
        "      this->performClear(c.imageView, -1, c.discardAspects, c.clearAspects, c.clearValue);\n"
        "      if (m_profFrame) m_profClrSplit++;\n"
        "    }\n"
        "  }\n\n\n"
        "  void DxvkContext::flushClears(\n"
        "          bool                      useRenderPass) {\n"
        "    if (m_deferredClears.empty())\n"
        "      return;\n"
        "    if (useRenderPass && hpTbdrOptEnabled() && m_state.om.framebufferInfo.renderPass() != nullptr) {\n"
        "      if (m_state.gp.pipeline != nullptr) {\n"
        "        auto layout = m_state.gp.pipeline->layout();\n"
        "        for (uint32_t i = 0; i < layout->bindingCount() && !m_deferredClears.empty(); i++) {\n"
        "          const DxvkDescriptorSlot binding = layout->binding(i);\n"
        "          if (binding.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE\n"
        "           || binding.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE\n"
        "           || binding.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {\n"
        "            const auto& iv = m_rc[binding.slot].imageView;\n"
        "            if (iv != nullptr)\n"
        "              this->hpFlushDeferredClearsForImage(iv->image(), iv->imageSubresources());\n"
        "          }\n"
        "        }\n"
        "      }\n"
        "      std::vector<DxvkDeferredClear> keep;\n"
        "      keep.reserve(m_deferredClears.size());\n"
        "      for (const auto& clear : m_deferredClears) {\n"
        "        int32_t attachmentIndex = -1;\n"
        "        if (m_state.om.framebufferInfo.isFullSize(clear.imageView))\n"
        "          attachmentIndex = m_state.om.framebufferInfo.findAttachment(clear.imageView);\n"
        "        if (attachmentIndex >= 0) {\n"
        "          this->performClear(clear.imageView, attachmentIndex,\n"
        "            clear.discardAspects, clear.clearAspects, clear.clearValue);\n"
        "          if (m_profFrame) m_profClrMerged++;\n"
        "        } else {\n"
        "          bool overlapsFb = false;\n"
        "          for (uint32_t ai = 0; ai < m_state.om.framebufferInfo.numAttachments(); ai++) {\n"
        "            const auto& att = m_state.om.framebufferInfo.getAttachment(ai);\n"
        "            if (att.view != nullptr && att.view->checkSubresourceOverlap(clear.imageView)) {\n"
        "              overlapsFb = true; break;\n"
        "            }\n"
        "          }\n"
        "          if (overlapsFb) {\n"
        "            this->performClear(clear.imageView, -1,\n"
        "              clear.discardAspects, clear.clearAspects, clear.clearValue);\n"
        "            if (m_profFrame) m_profClrSplit++;\n"
        "          } else {\n"
        "            keep.push_back(clear);\n"
        "          }\n"
        "        }\n"
        "      }\n"
        "      m_deferredClears = std::move(keep);\n"
        "      return;\n"
        "    }\n"
        "    auto clears = std::move(m_deferredClears);\n"
        "    m_deferredClears.clear();\n"
        "    for (const auto& clear : clears) {\n"
        "      int32_t attachmentIndex = -1;\n\n"
        "      if (useRenderPass && m_state.om.framebufferInfo.isFullSize(clear.imageView))\n"
        "        attachmentIndex = m_state.om.framebufferInfo.findAttachment(clear.imageView);\n\n"
        "      this->performClear(clear.imageView, attachmentIndex,\n"
        "        clear.discardAspects, clear.clearAspects, clear.clearValue);\n"
        "      if (m_profFrame) { if (attachmentIndex >= 0) m_profClrMerged++; else m_profClrSplit++; }\n"
        "    }\n"
        "  }\n")
replace("src/dxvk/dxvk_context.cpp",
        "    // Flush clears if there are any since they may affect the image\n"
        "    if (!m_deferredClears.empty() && flushClears)\n"
        "      this->spillRenderPass(false);\n",
        "    // Flush only deferred clears that actually overlap this image\n"
        "    if (!m_deferredClears.empty() && flushClears) {\n"
        "      if (hpTbdrOptEnabled())\n"
        "        this->hpFlushDeferredClearsForImage(image, subresources);\n"
        "      else\n"
        "        this->spillRenderPass(false);\n"
        "    }\n")
replace("src/dxvk/dxvk_context.cpp",
        "  bool DxvkContext::commitComputeState() {\n"
        "    this->spillRenderPass(false);\n\n"
        "    if (m_flags.test(DxvkContextFlag::CpDirtyPipeline)) {\n"
        "      if (unlikely(!this->updateComputePipeline()))\n"
        "        return false;\n"
        "    }\n"
        "    \n"
        "    if (m_flags.any(\n"
        "          DxvkContextFlag::CpDirtyResources,\n"
        "          DxvkContextFlag::CpDirtyDescriptorBinding))\n"
        "      this->updateComputeShaderResources();\n",
        "  bool DxvkContext::commitComputeState() {\n"
        "    if (m_hpDeferredFlush)\n"
        "      this->flushCommandList();\n\n"
        "    if (hpTbdrOptEnabled()) {\n"
        "      if (m_flags.test(DxvkContextFlag::GpRenderPassBound))\n"
        "        this->spillRenderPass(true);\n"
        "      if (m_flags.test(DxvkContextFlag::GpRenderPassSuspended)) {\n"
        "        m_flags.clr(DxvkContextFlag::GpRenderPassSuspended);\n"
        "        this->transitionRenderTargetLayouts(m_gfxBarriers, false);\n"
        "        m_gfxBarriers.recordCommands(m_cmd);\n"
        "      }\n"
        "    } else {\n"
        "      this->spillRenderPass(false);\n"
        "    }\n\n"
        "    if (m_flags.test(DxvkContextFlag::CpDirtyPipeline)) {\n"
        "      if (unlikely(!this->updateComputePipeline()))\n"
        "        return false;\n"
        "    }\n"
        "    \n"
        "    if (m_flags.any(\n"
        "          DxvkContextFlag::CpDirtyResources,\n"
        "          DxvkContextFlag::CpDirtyDescriptorBinding))\n"
        "      this->updateComputeShaderResources();\n"
        "    if (hpTbdrOptEnabled() && !m_deferredClears.empty() && m_state.cp.pipeline != nullptr) {\n"
        "      auto layout = m_state.cp.pipeline->layout();\n"
        "      for (uint32_t i = 0; i < layout->bindingCount() && !m_deferredClears.empty(); i++) {\n"
        "        const DxvkDescriptorSlot binding = layout->binding(i);\n"
        "        if (binding.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE\n"
        "         || binding.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE\n"
        "         || binding.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {\n"
        "          const auto& iv = m_rc[binding.slot].imageView;\n"
        "          if (iv != nullptr)\n"
        "            this->hpFlushDeferredClearsForImage(iv->image(), iv->imageSubresources());\n"
        "        }\n"
        "      }\n"
        "    }\n")
replace("src/dxvk/dxvk_context.cpp",
        "  template<bool Indexed, bool Indirect>\n"
        "  bool DxvkContext::commitGraphicsState() {\n"
        "    if (m_flags.test(DxvkContextFlag::GpDirtyPipeline)) {\n",
        "  template<bool Indexed, bool Indirect>\n"
        "  bool DxvkContext::commitGraphicsState() {\n"
        "    if (m_hpDeferredFlush && m_flags.test(DxvkContextFlag::GpDirtyFramebuffer))\n"
        "      this->flushCommandList();\n\n"
        "    if (m_flags.test(DxvkContextFlag::GpDirtyPipeline)) {\n")
replace("src/dxvk/dxvk_context.cpp",
        "    if (m_flags.test(DxvkContextFlag::GpDirtyFramebuffer))\n"
        "      this->updateFramebuffer();\n\n"
        "    if (!m_flags.test(DxvkContextFlag::GpRenderPassBound))\n"
        "      this->startRenderPass();\n",
        "    const bool hpSameSuspendedFb = m_flags.test(DxvkContextFlag::GpRenderPassSuspended)\n"
        "                                && m_state.om.framebufferInfo.renderPass() != nullptr\n"
        "                                && m_state.om.framebufferInfo.hasTargets(m_state.om.renderTargets);\n"
        "    const bool hpFreshFb = !hpSameSuspendedFb\n"
        "                        && (m_flags.test(DxvkContextFlag::GpDirtyFramebuffer)\n"
        "                         || !m_flags.test(DxvkContextFlag::GpRenderPassBound));\n"
        "    if (m_flags.test(DxvkContextFlag::GpDirtyFramebuffer))\n"
        "      this->updateFramebuffer();\n\n"
        "    if (!m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n"
        "      if (m_hpFsOpaqueHint && hpFreshFb && m_state.om.framebufferInfo.renderPass() != nullptr && hpTbdrOptEnabled()) {\n"
        "        VkPrimitiveTopology topo = m_state.gp.state.ia.primitiveTopology();\n"
        "        bool triTopo = (topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);\n"
        "        bool depthNoClip = !m_state.gp.state.ds.enableDepthTest()\n"
        "                        || m_state.gp.state.ds.depthCompareOp() == VK_COMPARE_OP_ALWAYS;\n"
        "        if (triTopo\n"
        "         && m_state.gp.state.il.bindingCount() == 0\n"
        "         && m_state.gp.shaders.fs != nullptr\n"
        "         && !m_state.gp.shaders.fs->flags().test(DxvkShaderFlag::HasDiscard)\n"
        "         && depthNoClip\n"
        "         && !m_state.gp.state.ds.enableStencilTest()\n"
        "         && m_state.gp.state.rs.viewportCount() >= 1) {\n"
        "          const DxvkFramebufferSize fbSz = m_state.om.framebufferInfo.size();\n"
        "          const VkViewport& vp = m_state.vp.viewports[0];\n"
        "          const VkRect2D& sc = m_state.vp.scissorRects[0];\n"
        "          float vpH = vp.height < 0.0f ? -vp.height : vp.height;\n"
        "          float vpY = vp.height < 0.0f ? (vp.y + vp.height) : vp.y;\n"
        "          bool fullVp = vp.x <= 0.5f && vpY <= 0.5f\n"
        "                     && (vp.x + vp.width) >= float(fbSz.width) - 0.5f\n"
        "                     && (vpY + vpH) >= float(fbSz.height) - 0.5f\n"
        "                     && sc.offset.x <= 0 && sc.offset.y <= 0\n"
        "                     && (sc.offset.x + int32_t(sc.extent.width)) >= int32_t(fbSz.width)\n"
        "                     && (sc.offset.y + int32_t(sc.extent.height)) >= int32_t(fbSz.height);\n"
        "          if (fullVp) {\n"
        "            uint32_t outSlots = m_state.gp.shaders.fs->info().outputMask;\n"
        "            for (uint32_t ci = 0; ci < MaxNumRenderTargets; ci++) {\n"
        "              const DxvkAttachment& att = m_state.om.framebufferInfo.getColorTarget(ci);\n"
        "              if (att.view == nullptr) continue;\n"
        "              if (m_state.om.renderPassOps.colorOps[ci].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD) continue;\n"
        "              if (att.view->imageInfo().type == VK_IMAGE_TYPE_3D || att.view->info().numLayers != 1) continue;\n"
        "              if (m_state.gp.state.omBlend[ci].blendEnable()) continue;\n"
        "              if (!(outSlots & (1u << ci))) continue;\n"
        "              uint32_t needMask = hpFormatChannelMask(att.view->info().format);\n"
        "              if ((m_state.gp.state.omBlend[ci].colorWriteMask() & needMask) != needMask) continue;\n"
        "              m_state.om.renderPassOps.colorOps[ci].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;\n"
        "              m_rtLayouts.color[ci] = VK_IMAGE_LAYOUT_UNDEFINED;\n"
        "              if (m_profFrame) m_profOptLc++;\n"
        "            }\n"
        "          }\n"
        "        }\n"
        "      }\n"
        "      this->startRenderPass();\n"
        "    }\n")

# 6) HP_GPU_PROF=1 hardware Vulkan vkCmdWriteTimestamp + per-frame DXVK counter profiler
replace("src/dxvk/dxvk_context.h",
        "    /** tm: end the render pass, full memory barrier (render-pass split without a submission) */\n"
        "    void tmFullBarrier();\n",
        "    /** tm: end the render pass, full memory barrier (render-pass split without a submission) */\n"
        "    void tmFullBarrier();\n\n"
        "    void hpProfEndFrame(bool doProf = true);\n"
        "    void hpFlushCommandListSafe();\n")
replace("src/dxvk/dxvk_context.h",
        "    std::array<DxvkComputePipeline*,   256> m_cpLookupCache = { };\n",
        "    std::array<DxvkComputePipeline*,   256> m_cpLookupCache = { };\n\n"
        "    struct HpProfEntry {\n"
        "      char kind; uint32_t qStart, qEnd, w, h, aux, draws; uint8_t loadC, loadD;\n"
        "      std::string shader;\n"
        "    };\n"
        "    VkQueryPool m_profPool = VK_NULL_HANDLE;\n"
        "    uint64_t m_profFrame = 0;\n"
        "    bool m_profSnap = false;\n"
        "    bool m_profResetDone = false;\n"
        "    uint32_t m_profNextQ = 0;\n"
        "    uint32_t m_profSubmits = 0, m_profRps = 0, m_profLoadC = 0, m_profLoadD = 0, m_profOptLc = 0, m_profClrMerged = 0, m_profClrSplit = 0, m_profSpills = 0, m_profDraws = 0, m_profCs = 0, m_profReadback = 0;\n"
        "    bool m_hpFsOpaqueHint = false;\n"
        "    bool m_hpDeferredFlush = false;\n"
        "    int32_t m_profOpenRp = -1;\n"
        "    uint64_t m_profRpStartDraws = 0;\n"
        "    std::vector<HpProfEntry> m_profEntries;\n")
replace("src/d3d11/d3d11_context_imm.h",
        "    void TmBarrier();\n",
        "    void TmBarrier();\n"
        "    void HpProfEndFrame();\n"
        "    void HpFlushImplicit();\n")
replace("src/d3d11/d3d11_context_imm.cpp",
        "  void D3D11ImmediateContext::TmBarrier() {\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    EmitCs([] (DxvkContext* ctx) { ctx->tmFullBarrier(); });\n"
        "  }\n",
        "  void D3D11ImmediateContext::TmBarrier() {\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    EmitCs([] (DxvkContext* ctx) { ctx->tmFullBarrier(); });\n"
        "  }\n\n"
        "  void D3D11ImmediateContext::HpProfEndFrame() {\n"
        "    static int on = -1;\n"
        "    if (on < 0) { const char* e = getenv(\"HP_GPU_PROF\"); on = (e && atoi(e) != 0) ? 1 : 0; }\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    EmitCs([cProf = (on != 0)] (DxvkContext* ctx) { ctx->hpProfEndFrame(cProf); });\n"
        "  }\n\n"
        "  void D3D11ImmediateContext::HpFlushImplicit() {\n"
        "    m_parent->FlushInitContext();\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    if (m_csIsBusy || !m_csChunk->empty()) {\n"
        "      EmitCs([] (DxvkContext* ctx) {\n"
        "        ctx->hpFlushCommandListSafe();\n"
        "      });\n"
        "      FlushCsChunk();\n"
        "      m_lastFlush = dxvk::high_resolution_clock::now();\n"
        "      m_csIsBusy  = false;\n"
        "    }\n"
        "  }\n")
replace("src/d3d11/d3d11_swapchain.cpp",
        "    // Flush pending rendering commands before\n"
        "    auto immediateContext = static_cast<D3D11ImmediateContext*>(deviceContext.ptr());\n"
        "    immediateContext->Flush();\n",
        "    // Flush pending rendering commands before\n"
        "    auto immediateContext = static_cast<D3D11ImmediateContext*>(deviceContext.ptr());\n"
        "    immediateContext->HpProfEndFrame();\n"
        "    immediateContext->Flush();\n")
replace("src/dxvk/dxvk_context.cpp",
        "  DxvkContext::~DxvkContext() {\n    \n  }",
        "  DxvkContext::~DxvkContext() {\n"
        "    if (m_profPool) m_device->vkd()->vkDestroyQueryPool(m_device->vkd()->device(), m_profPool, nullptr);\n  }")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::flushCommandList() {\n"
        "    m_device->submitCommandList(",
        "  void DxvkContext::hpFlushCommandListSafe() {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n"
        "      m_hpDeferredFlush = true;\n"
        "      return;\n"
        "    }\n"
        "    m_hpDeferredFlush = false;\n"
        "    this->flushCommandList();\n"
        "  }\n\n"
        "  void DxvkContext::flushCommandList() {\n"
        "    m_hpDeferredFlush = false;\n"
        "    if (m_profFrame) m_profSubmits++;\n"
        "    m_device->submitCommandList(")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::tmFullBarrier() {",
        "  void DxvkContext::hpProfEndFrame(bool doProf) {\n"
        "    if (!m_deferredClears.empty()) this->spillRenderPass(false);\n"
        "    if (!doProf) return;\n"
        "    static constexpr uint32_t kProfMaxQ = 2048;\n"
        "    if (!m_profPool) {\n"
        "      VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };\n"
        "      qi.queryType = VK_QUERY_TYPE_TIMESTAMP;\n"
        "      qi.queryCount = kProfMaxQ;\n"
        "      m_device->vkd()->vkCreateQueryPool(m_device->vkd()->device(), &qi, nullptr, &m_profPool);\n"
        "    }\n"
        "    m_profFrame++;\n"
        "    if (m_profSnap && m_profPool) {\n"
        "      this->flushCommandList();\n"
        "      m_device->waitForIdle();\n"
        "      uint32_t nq = m_profNextQ;\n"
        "      std::vector<uint64_t> ts(nq, 0);\n"
        "      double periodMs = double(m_device->adapter()->deviceProperties().limits.timestampPeriod) * 1e-6;\n"
        "      if (nq > 0 && m_device->vkd()->vkGetQueryPoolResults(m_device->vkd()->device(), m_profPool, 0, nq,\n"
        "            nq * sizeof(uint64_t), ts.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {\n"
        "        struct Row { double ms; HpProfEntry e; };\n"
        "        std::vector<Row> rows;\n"
        "        double sumGfx = 0, sumCs = 0;\n"
        "        uint64_t minT = ~0ull, maxT = 0;\n"
        "        for (auto& e : m_profEntries) {\n"
        "          if (e.qEnd < nq && e.qStart < nq && ts[e.qEnd] >= ts[e.qStart]) {\n"
        "            if (ts[e.qStart] < minT) minT = ts[e.qStart];\n"
        "            if (ts[e.qEnd] > maxT) maxT = ts[e.qEnd];\n"
        "            double ms = double(ts[e.qEnd] - ts[e.qStart]) * periodMs;\n"
        "            if (e.kind == 'G') sumGfx += ms; else sumCs += ms;\n"
        "            rows.push_back({ ms, e });\n"
        "          }\n"
        "        }\n"
        "        double spanMs = (maxT >= minT && minT != ~0ull) ? double(maxT - minT) * periodMs : 0.0;\n"
        "        Logger::warn(str::format(\"[gpuprof] f=\", m_profFrame, \" submits=\", m_profSubmits, \" rps=\", m_profRps,\n"
        "          \" (loadC=\", m_profLoadC, \" optLc=\", m_profOptLc, \" clrM=\", m_profClrMerged, \" clrS=\", m_profClrSplit, \" loadD=\", m_profLoadD, \") spills=\", m_profSpills,\n"
        "          \" draws=\", m_profDraws, \" cs=\", m_profCs, \" rtb=\", m_profReadback,\n"
        "          \" | span=\", int(spanMs * 100) / 100.0, \"ms gfx=\", int(sumGfx * 100) / 100.0,\n"
        "          \"ms cs=\", int(sumCs * 100) / 100.0, \"ms entries=\", rows.size()));\n"
        "        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ms > b.ms; });\n"
        "        for (size_t i = 0; i < rows.size() && i < 25; i++) {\n"
        "          const auto& r = rows[i];\n"
        "          if (r.e.kind == 'G')\n"
        "            Logger::warn(str::format(\"[gpuprof] #\", i + 1, \" GFX \", int(r.ms * 1000) / 1000.0, \"ms \",\n"
        "              r.e.w, \"x\", r.e.h, \" rt=\", r.e.aux, \" drw=\", r.e.draws,\n"
        "              \" lc=\", int(r.e.loadC), \" ld=\", int(r.e.loadD), \" \", r.e.shader));\n"
        "          else\n"
        "            Logger::warn(str::format(\"[gpuprof] #\", i + 1, \" CS  \", int(r.ms * 1000) / 1000.0, \"ms \",\n"
        "              r.e.w, \"x\", r.e.h, \"x\", r.e.aux, \" spv=\", r.e.draws, \"B \", r.e.shader));\n"
        "        }\n"
        "      }\n"
        "      m_profSnap = false;\n"
        "    }\n"
        "    m_profSubmits = m_profRps = m_profLoadC = m_profLoadD = m_profOptLc = m_profClrMerged = m_profClrSplit = m_profSpills = m_profDraws = m_profCs = m_profReadback = 0;\n"
        "    m_profEntries.clear();\n"
        "    m_profNextQ = 0;\n"
        "    m_profOpenRp = -1;\n"
        "    if (m_profPool && (m_profFrame % 300 == 250)) {\n"
        "      m_profSnap = true;\n"
        "      m_profResetDone = false;\n"
        "    }\n"
        "  }\n\n"
        "  void DxvkContext::tmFullBarrier() {")
replace("src/dxvk/dxvk_context.cpp",
        "    m_cmd->cmdBeginRenderPass(&info,\n"
        "      VK_SUBPASS_CONTENTS_INLINE);\n",
        "    if (m_profFrame) {\n"
        "      m_profRps++;\n"
        "      uint8_t lc = 0, ld = 0;\n"
        "      uint32_t nc = 0;\n"
        "      for (uint32_t ci = 0; ci < MaxNumRenderTargets; ci++) {\n"
        "        if (framebufferInfo.getColorTarget(ci).view != nullptr) {\n"
        "          nc++;\n"
        "          if (ops.colorOps[ci].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) lc = 1;\n"
        "        }\n"
        "      }\n"
        "      if (framebufferInfo.getDepthTarget().view != nullptr && ops.depthOps.loadOpD == VK_ATTACHMENT_LOAD_OP_LOAD) ld = 1;\n"
        "      if (lc) m_profLoadC++;\n"
        "      if (ld) m_profLoadD++;\n"
        "      if (m_profSnap && m_profPool && m_profNextQ + 2 <= 2048) {\n"
        "        if (!m_profResetDone) { m_cmd->cmdResetQueryPool(m_profPool, 0, 2048); m_profResetDone = true; }\n"
        "        uint32_t qs = m_profNextQ++;\n"
        "        m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_profPool, qs);\n"
        "        m_profOpenRp = int32_t(m_profEntries.size());\n"
        "        m_profRpStartDraws = m_cmd->statCounters().getCtr(DxvkStatCounter::CmdDrawCalls);\n"
        "        m_profEntries.push_back({ 'G', qs, 2048, fbSize.width, fbSize.height, nc, 0, lc, ld, std::string() });\n"
        "      }\n"
        "    }\n"
        "    m_cmd->cmdBeginRenderPass(&info,\n"
        "      VK_SUBPASS_CONTENTS_INLINE);\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::renderPassUnbindFramebuffer() {\n"
        "    m_cmd->cmdEndRenderPass();\n"
        "  }",
        "  void DxvkContext::renderPassUnbindFramebuffer() {\n"
        "    m_cmd->cmdEndRenderPass();\n"
        "    if (m_profOpenRp >= 0) {\n"
        "      auto& e = m_profEntries[m_profOpenRp];\n"
        "      uint64_t dc = m_cmd->statCounters().getCtr(DxvkStatCounter::CmdDrawCalls);\n"
        "      e.draws = uint32_t(dc >= m_profRpStartDraws ? dc - m_profRpStartDraws : 0);\n"
        "      m_profDraws += e.draws;\n"
        "      if (m_state.gp.shaders.fs != nullptr) e.shader = m_state.gp.shaders.fs->debugName();\n"
        "      if (m_profNextQ < 2048) {\n"
        "        e.qEnd = m_profNextQ++;\n"
        "        m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_profPool, e.qEnd);\n"
        "      }\n"
        "      m_profOpenRp = -1;\n"
        "    }\n"
        "  }")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::spillRenderPass(bool suspend) {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n",
        "  void DxvkContext::spillRenderPass(bool suspend) {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n"
        "      if (m_profFrame && suspend) m_profSpills++;\n")
replace("src/dxvk/dxvk_context.cpp",
        "      m_cmd->cmdDispatch(x, y, z);\n",
        "      uint32_t hpQs = 2048;\n"
        "      if (m_profFrame) {\n"
        "        m_profCs++;\n"
        "        if (m_profSnap && m_profPool && m_profNextQ + 2 <= 2048) {\n"
        "          if (!m_profResetDone) { m_cmd->cmdResetQueryPool(m_profPool, 0, 2048); m_profResetDone = true; }\n"
        "          hpQs = m_profNextQ++;\n"
        "          m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_profPool, hpQs);\n"
        "        }\n"
        "      }\n"
        "      m_cmd->cmdDispatch(x, y, z);\n"
        "      if (hpQs < 2048) {\n"
        "        uint32_t hpQe = m_profNextQ++;\n"
        "        m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_profPool, hpQe);\n"
        "        const auto& cs = m_state.cp.shaders.cs;\n"
        "        m_profEntries.push_back({ 'C', hpQs, hpQe, x, y, z, cs != nullptr ? uint32_t(cs->spirvBytes()) : 0u, 0, 0, cs != nullptr ? cs->debugName() : std::string() });\n"
        "      }\n")
replace("src/dxvk/dxvk_context.cpp",
        "      m_cmd->cmdDispatchIndirect(\n"
        "        bufferSlice.handle,\n"
        "        bufferSlice.offset);\n",
        "      uint32_t hpQs = 2048;\n"
        "      if (m_profFrame) {\n"
        "        m_profCs++;\n"
        "        if (m_profSnap && m_profPool && m_profNextQ + 2 <= 2048) {\n"
        "          if (!m_profResetDone) { m_cmd->cmdResetQueryPool(m_profPool, 0, 2048); m_profResetDone = true; }\n"
        "          hpQs = m_profNextQ++;\n"
        "          m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_profPool, hpQs);\n"
        "        }\n"
        "      }\n"
        "      m_cmd->cmdDispatchIndirect(\n"
        "        bufferSlice.handle,\n"
        "        bufferSlice.offset);\n"
        "      if (hpQs < 2048) {\n"
        "        uint32_t hpQe = m_profNextQ++;\n"
        "        m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_profPool, hpQe);\n"
        "        const auto& cs = m_state.cp.shaders.cs;\n"
        "        m_profEntries.push_back({ 'C', hpQs, hpQe, 0, 0, 0, cs != nullptr ? uint32_t(cs->spirvBytes()) : 0u, 0, 0, cs != nullptr ? cs->debugName() : std::string() });\n"
        "      }\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::emitRenderTargetReadbackBarrier() {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n",
        "  void DxvkContext::emitRenderTargetReadbackBarrier() {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n"
        "      if (m_profFrame) m_profReadback++;\n")

# ---- panDXVK identity gate (fatal): the BC->ASTC transcode that is the
# whole point of this backend must be present in the prepared tree.
for _rel, _needle in (
        ("src/util/util_bc_to_astc.h", "astc"),
        ("src/util/util_astc_encode.h", "astc"),
        ("src/util/util_bc_decode.h", "bc"),
        ("src/dxvk/dxvk_adapter.cpp", "isPanVkTranscode"),
        ("src/util/util_env.h", "PANDXVK_FORCE_TRANSCODE")):
    _f = args.output / _rel
    if not _f.is_file() or _needle.lower() not in _f.read_text(errors="replace").lower():
        FAILURES.append(f"panDXVK identity: {_rel} missing or lacks {_needle!r}")

(args.output / "version.h").write_text('#define DXVK_VERSION "1.10.3-panVK.5-re2-android"\n')
(args.output / "PINNED_REVISION").write_text(PIN + "\n")
(args.output / "PINNED_NATIVE_REVISION").write_text(NATIVE_PIN + "\n")
if FAILURES:
    print(f"prepare_pan: {len(FAILURES)} anchor/graft failure(s):", file=sys.stderr)
    for _f in FAILURES:
        print("  FAIL " + _f, file=sys.stderr)
    print("prepare_pan: output tree written WITHOUT PREPARE_PAN_SHA256 "
          "(CMake will refuse it) so the drift above can be inspected.",
          file=sys.stderr)
    raise SystemExit(1)
(args.output / "PREPARE_PAN_SHA256").write_text(
    hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest() + "\n")
print("Prepared panDXVK", PIN, "+ native", NATIVE_PIN, "->", args.output)
