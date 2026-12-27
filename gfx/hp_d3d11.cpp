// hp_d3d11.cpp - Direct3D 11 + DXGI for the recompiled 64-bit guest, backed by DXVK native.
//
// No wrapper objects: the guest is identity-mapped and receives DXVK's own interface pointers
// (runtime/src/native_call.c forwards its vtable calls). This file creates the device and the
// factory, and knows the handful of methods the generic forwarding cannot call:
//   - float arguments / results (ClearDepthStencilView, Set/GetResourceMinLOD),
//   - DXGI descriptions with WCHAR names (DXVK native: 4-byte wchar_t, Windows: 2 bytes).
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <sys/stat.h>

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <atomic>
#include <cstdarg>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "hp_dxvk_api.h"
#include "../runtime/src/hp_spike_prof.h"
#include "../runtime/src/hp_wave10.h" /* wave10 item 7: gradual cold-entry expiry */
#include "../runtime/src/hp_drs_shadow.h" /* DRS shadow-only telemetry, HP_DRS_SHADOW=1 */
#include "../runtime/src/hp_present_count.h" /* real-frame counting rule (no TEST/failed) */
#include "../runtime/src/hp_superlog.h" /* [superlog] frame line + COM subclasses (opt-in) */
static_assert(HP_PRESENT_TEST_FLAG == DXGI_PRESENT_TEST, "DXGI_PRESENT_TEST value drift");
static_assert(HP_HR_S_OK == S_OK, "S_OK value drift");

#ifdef HP_DXVK_PLUGIN
static hp_host_api_t g_host;
extern "C" {
char w64_userdir[1024];
void dxvkAndroidSetInstanceProcAddr(void* entry);
void hp_dxvk_save_pipeline_cache(void) __attribute__((weak));
void* hp_wsi_set_window(void* window);
int hp_wsi_has_window(void);
void hp_wsi_set_screen(uint32_t w, uint32_t h);
void hp_wsi_set_hz(uint32_t hz);
void hp_wsi_pause(int paused, int wait_ms);
void* hp_wsi_host_open(uint32_t w, uint32_t h);
void* hp_wsi_window_handle(void);
void hp_wsi_present_begin(void);
void hp_wsi_present_end(void);

void w64_log(const char* fmt, ...) {
    if (!g_host.log_line) return;
    char buf[1536];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_host.log_line(buf);
}
void hp_dxvk_log(int level, const char* line) {
    if (g_host.dxvk_log) g_host.dxvk_log(level, line);
}
void* hp_dxvk_sem_create(uint32_t initial, uint32_t max) {
    return g_host.sem_create ? g_host.sem_create(initial, max) : nullptr;
}
void hp_dxvk_sem_release(void* h) {
    if (g_host.sem_release) g_host.sem_release(h);
}
void hp_dxvk_event_set(void* h) {
    if (g_host.sem_release) g_host.sem_release(h);
}
void hp_dxvk_handle_close(void* h) {
    if (g_host.handle_close) g_host.handle_close(h);
}
void w64_sem_release(uint64_t h) {
    if (g_host.sem_release) g_host.sem_release(reinterpret_cast<void*>(uintptr_t(h)));
}
int w64_user32_mode(int i, int* w, int* h) {
    return g_host.user32_mode ? g_host.user32_mode(i, w, h) : 0;
}
uint64_t w64_qpc(void) {
    return g_host.qpc ? g_host.qpc() : 0;
}
int hp_rp_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char* e = std::getenv("HP_RP_MODE");
        m = (e && *e) ? std::atoi(e) : 0;
        w64_log("[d3d11] render-target change: %s", m == 2 ? "flush" : m == 1 ? "barrier" : "DXVK default");
    }
    return m;
}
const char* hp_userdir(void) {
    return w64_userdir;
}
}
#else
extern "C" {
extern char w64_userdir[1024];
void w64_log(const char* fmt, ...);
void* hp_wsi_host_open(uint32_t w, uint32_t h);
void* hp_wsi_window_handle(void);
void hp_wsi_present_begin(void);
void hp_wsi_present_end(void);
void w64_sem_release(uint64_t h);
}
#endif

extern "C" HRESULT WINAPI D3D11CreateDevice(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID, void**);

namespace {
enum { NK_GENERIC = 1, NK_CLEAR_DSV, NK_SET_MINLOD, NK_GET_MINLOD, NK_PRESENT, NK_PRESENT1, NK_CREATE_SC, NK_CREATE_SC_HWND, NK_RESIZE_BUFFERS, NK_REG4, NK_REG8, NK_RESIZE_TARGET, NK_SET_FULLSCREEN, NK_DESC_FIRST = 16,
       /* 10104/10105 COM dedup kinds; mirror
        * runtime/src/native_call.c (see hp_boundary.h 3/4). */
       NK_DEDUP_1 = 22, NK_DEDUP_2 = 23, NK_DEDUP_3 = 24,
       NK_DEDUP_SHADER = 25, NK_DEDUP_BLEND = 26,
       NK_STATE_RESET = 27, NK_RELEASE = 28,
       NK_DEDUP_ARR = 29, NK_DEDUP_RT = 30, NK_DEDUP_VP = 31,
       NK_DEDUP_SCISSOR = 32, NK_DEDUP_VB = 33, NK_HAZARD = 34,
       NK_DEDUP_SRV = 35, NK_DEDUP_CB = 36, NK_CB1 = 37,
       NK_TR_MAP = 40, NK_TR_UPD, NK_TR_UPD1, NK_TR_DI, NK_TR_D, NK_TR_DII, NK_TR_DIN, NK_TEX2D, NK_TEX1D, NK_TEX3D, NK_BUF };
enum { D_ADAPTER, D_ADAPTER1, D_ADAPTER2, D_ADAPTER3, D_OUTPUT, D_OUTPUT1 };

// vtable index of a virtual method from its pointer-to-member (Itanium C++ ABI; AArch64 uses the
// ARM variant with the virtual flag in the adjustment).
template <class T, class M> int vidx(M T::*pm) {
    struct { uintptr_t ptr; intptr_t adj; } r;
    static_assert(sizeof(pm) == sizeof(r), "pointer to member layout");
    std::memcpy(&r, &pm, sizeof r);
#if defined(__aarch64__) || defined(__arm__)
    return (r.adj & 1) ? int(r.ptr / sizeof(void*)) : -1;
#else
    return (r.ptr & 1) ? int((r.ptr - 1) / sizeof(void*)) : -1;
#endif
}

struct Slot { int idx, kind; };

// Is `self` (exactly) an object of interface T, and fn its method at one of the slots?
// 10107 (audit H2): QueryInterface FIRST, then read the vtable.
// The old order scanned vt0[slots[i].idx] on any object with a
// native vtable to decide whether to ask -- for a small COM
// object probed with a large interface's table (e.g.
// ID3D11DeviceContext1 indices) that read past the end of its
// vtable into neighbouring .rodata, and could crash if the
// vtable ended at a page boundary. QI is slots 0-2, which every
// COM object has; once QI confirms interface T (and identity),
// the object's vtable is T's vtable and every slot index in the
// table is in bounds. Classify runs once per method address, so
// the extra QI/Release pair per probe is not a hot-path cost.
// slot_out/matches_out (audit H1) report the first matching
// vtable slot and how many table slots share this fn address.
template <class T> int probe_ex(void* self, uint64_t fn, const Slot* slots, int n,
                                int* slot_out, int* matches_out) {
    IUnknown* u = static_cast<IUnknown*>(self);
    void* p = nullptr;
    if (FAILED(u->QueryInterface(__uuidof(T), &p)) || !p) return 0;
    bool same = p == self;
    static_cast<IUnknown*>(p)->Release();
    if (!same) return 0;
    void** vt = *reinterpret_cast<void***>(self);
    int kind = 0, slot = -1, matches = 0;
    for (int i = 0; i < n; i++) {
        if (slots[i].idx >= 0 &&
            reinterpret_cast<uint64_t>(vt[slots[i].idx]) == fn) {
            if (!matches) { kind = slots[i].kind; slot = slots[i].idx; }
            matches++;
        }
    }
    if (slot_out) *slot_out = slot;
    if (matches_out) *matches_out = matches;
    return kind;
}
template <class T> int probe(void* self, uint64_t fn, const Slot* slots, int n) {
    return probe_ex<T>(self, fn, slots, n, nullptr, nullptr);
}

bool g_logged_slots = false;
}  // namespace

// ---- D3D11 trace (HP_D3DTRACE="first-last" frames): draw parameters and hashes of the data the
// GPU reads, to compare the host (x86-64, lavapipe) with a device draw by draw.
static unsigned long g_frame;
static unsigned g_draw_no;
static int g_tr_first = -1, g_tr_last = -1;
static bool trace_on() {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("HP_D3DTRACE");
        on = e && std::sscanf(e, "%d-%d", &g_tr_first, &g_tr_last) == 2;
        if (on) w64_log("[trace] D3D11 trace for frames %d-%d", g_tr_first, g_tr_last);
    }
    return on > 0;
}
static bool tr_now() { return trace_on() && (long)g_frame >= g_tr_first && (long)g_frame <= g_tr_last; }
struct Mem { const uint8_t* p = nullptr; size_t n = 0; std::vector<uint8_t> copy;
             uint64_t touch_frame = 0; }; /* wave10 item 7: last present that used it */
static std::mutex g_tr_mu;
static std::unordered_map<void*, Mem> g_mem;      // buffer -> CPU-side contents
/* Wave10 item 7 (HP_COLD_EXPIRE=0 disables): g_mem is our own diagnostic
 * trace cache (populated only once HP_D3DTRACE classification ran) and
 * entries were never erased, so buffer copies accumulated all session.
 * Cold entries now expire gradually: bounded scan/erase/byte budget per
 * sweep, only when the map is large and only with frame slack (never in
 * a dt peak), try-lock so the present thread never waits on trace work.
 * Erasing loses only a trace hash ("?" until the next Map/Update
 * repopulates); the game never reads this map. JIT/DXVK/guest/save
 * state is not in here and is never touched. */
static void hp_w10_cold_sweep(uint64_t now_frame, int slack) {
    static int on = -1;
    if (on < 0) on = hp_w10_env_on("HP_COLD_EXPIRE") ? 1 : 0;
    if (!on || slack != 1) return;
    std::unique_lock<std::mutex> l(g_tr_mu, std::try_to_lock);
    if (!l.owns_lock() || g_mem.empty()) return;
    /* First pass (bounded): total copy bytes of the scanned window and
     * cold candidates. If the map has < HP_W10_COLD_MIN_ENTRIES the
     * window covers it whole, so the byte total is exact. */
    hp_w10_cold_budget_t bd = {0, 0, 0};
    uint64_t scanned_bytes = 0;
    void* cand[HP_W10_COLD_ERASE_CAP * 4];
    uint64_t cand_bytes[HP_W10_COLD_ERASE_CAP * 4];
    size_t ncand = 0;
    for (auto& kv : g_mem) {
        if (!hp_w10_cold_budget_scan(&bd)) break;
        scanned_bytes += kv.second.copy.size();
        if (ncand < sizeof cand / sizeof cand[0] &&
            hp_w10_cold_entry_expired(now_frame, kv.second.touch_frame)) {
            cand[ncand] = kv.first;
            cand_bytes[ncand] = kv.second.copy.size();
            ncand++;
        }
    }
    if (!hp_w10_cold_sweep_allowed(slack, g_mem.size(), scanned_bytes))
        return;
    uint64_t erased_bytes = 0;
    size_t erased = 0;
    for (size_t i = 0; i < ncand; i++) {
        if (!hp_w10_cold_budget_erase(&bd, cand_bytes[i])) continue;
        auto it = g_mem.find(cand[i]);
        if (it == g_mem.end()) continue;
        /* Re-check under the lock: a Map/Update may have refreshed it
         * between candidate collection and here (same lock, so this is
         * belt-and-braces against future callers). */
        if (!hp_w10_cold_entry_expired(now_frame, it->second.touch_frame))
            continue;
        erased_bytes += it->second.copy.size();
        g_mem.erase(it);
        erased++;
    }
    if (!erased) return;
    static uint64_t tot_erased = 0, tot_bytes = 0, last_log_frame = 0;
    tot_erased += erased;
    tot_bytes += erased_bytes;
    /* Rate-limited telemetry: first sweep, then at most every
     * HP_W10_COLD_AGE_FRAMES presents. */
    if (last_log_frame == 0 ||
        now_frame - last_log_frame >= HP_W10_COLD_AGE_FRAMES) {
        last_log_frame = now_frame;
        w64_log("[wave10] cold-expire erased=%llu bytes=%llu KiB left=%zu "
                "(HP_COLD_EXPIRE=0 off)",
                (unsigned long long)tot_erased,
                (unsigned long long)(tot_bytes >> 10), g_mem.size());
    }
}
static uint64_t fnv(const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
static size_t buf_size(ID3D11Resource* r) {
    D3D11_RESOURCE_DIMENSION d; r->GetType(&d);
    if (d != D3D11_RESOURCE_DIMENSION_BUFFER) return 0;
    D3D11_BUFFER_DESC bd; static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
    return bd.ByteWidth;
}
static const uint8_t* mem_of(void* buf, size_t* n) {
    auto it = g_mem.find(buf);
    if (it == g_mem.end()) { *n = 0; return nullptr; }
    it->second.touch_frame = g_frame; /* wave10 item 7: still hot */
    *n = it->second.n;
    return it->second.copy.empty() ? it->second.p : it->second.copy.data();
}
static void tr_draw(ID3D11DeviceContext* c, const char* what, UINT count, UINT start, INT base, UINT inst) {
    std::lock_guard<std::mutex> l(g_tr_mu);
    ID3D11Buffer* ib = nullptr; DXGI_FORMAT fmt; UINT ioff = 0;
    c->IAGetIndexBuffer(&ib, &fmt, &ioff);
    ID3D11Buffer* vb[2] = {}; UINT st[2] = {}, vo[2] = {};
    c->IAGetVertexBuffers(0, 2, vb, st, vo);
    char line[1024]; int o = 0;
    o += std::snprintf(line + o, sizeof line - o, "[tr] f%lu d%u %s n=%u s=%u b=%d i=%u", g_frame, g_draw_no, what, count, start, base, inst);
    long lo = 0, hi = -1;
    if (ib && (what[0] == 'I')) {
        size_t n; const uint8_t* m = mem_of(ib, &n);
        UINT isz = fmt == DXGI_FORMAT_R16_UINT ? 2 : 4;
        size_t a = ioff + (size_t)start * isz, len = (size_t)count * isz;
        if (m && a + len <= n) {
            lo = 0x7fffffff; hi = -1;
            for (UINT k = 0; k < count; k++) {
                uint32_t v = isz == 2 ? *reinterpret_cast<const uint16_t*>(m + a + k * 2) : *reinterpret_cast<const uint32_t*>(m + a + k * 4);
                if ((long)v < lo) lo = v; if ((long)v > hi) hi = v;
            }
            o += std::snprintf(line + o, sizeof line - o, " ih=%016llx[%ld..%ld]", (unsigned long long)fnv(m + a, len), lo, hi);
        } else o += std::snprintf(line + o, sizeof line - o, " ih=?");
    } else if (what[0] != 'I') { lo = start; hi = (long)start + count - 1; }
    for (int s = 0; s < 2; s++) {
        if (!vb[s]) continue;
        size_t n; const uint8_t* m = mem_of(vb[s], &n);
        long f = lo + (what[0] == 'I' ? base : 0), t = hi + (what[0] == 'I' ? base : 0);
        size_t a = vo[s] + (size_t)(f < 0 ? 0 : f) * st[s], len = (t >= f) ? (size_t)(t - f + 1) * st[s] : 0;
        if (m && len && a + len <= n) o += std::snprintf(line + o, sizeof line - o, " v%d=%016llx/%u", s, (unsigned long long)fnv(m + a, len), st[s]);
        else o += std::snprintf(line + o, sizeof line - o, " v%d=?/%u", s, st[s]);
    }
    ID3D11DeviceContext1* c1 = nullptr;
    c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1));
    for (int stage = 0; stage < 2; stage++) {
        ID3D11Buffer* cb[4] = {}; UINT first[4] = {}, num[4] = {};
        if (c1) { if (stage) c1->PSGetConstantBuffers1(0, 4, cb, first, num); else c1->VSGetConstantBuffers1(0, 4, cb, first, num); }
        for (int k = 0; k < 4; k++) {
            if (!cb[k]) continue;
            size_t n; const uint8_t* m = mem_of(cb[k], &n);
            size_t a = (size_t)first[k] * 16, len = num[k] ? (size_t)num[k] * 16 : n;
            if (m && a < n) { if (a + len > n) len = n - a; o += std::snprintf(line + o, sizeof line - o, " %c%d=%016llx", stage ? 'p' : 'v', k, (unsigned long long)fnv(m + a, len)); }
            else o += std::snprintf(line + o, sizeof line - o, " %c%d=?", stage ? 'p' : 'v', k);
            cb[k]->Release();
        }
    }
    if (c1) c1->Release();
    if (ib) ib->Release();
    for (auto* b : vb) if (b) b->Release();
    w64_log("%s", line);
}

// ---- render target dump (HP_D3DDUMP="frame:first-last" draw numbers within that frame) -------
// After each selected draw the first bound render target is copied to a staging texture and
// written raw to <user dir>/dump/f<frame>_d<draw>.raw (header: w h dxgi-format row-pitch).
extern "C" const char* hp_userdir(void);
static long g_dump_frame = -1, g_dump_a = 0, g_dump_b = -1;
static void dump_rt(ID3D11DeviceContext* c) {
    static int init = 0;
    if (!init) { init = 1; const char* e = getenv("HP_D3DDUMP"); if (e) std::sscanf(e, "%ld:%ld-%ld", &g_dump_frame, &g_dump_a, &g_dump_b); }
    if ((long)g_frame != g_dump_frame || (long)g_draw_no < g_dump_a || (long)g_draw_no > g_dump_b) return;
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return;
    ID3D11Resource* res = nullptr; rtv->GetResource(&res);
    D3D11_RENDER_TARGET_VIEW_DESC vd; rtv->GetDesc(&vd);
    rtv->Release();
    ID3D11Texture2D* tex = nullptr;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex)))) { if (res) res->Release(); return; }
    res->Release();
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    UINT mip = vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? vd.Texture2D.MipSlice : 0;
    UINT slice = vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? vd.Texture2DArray.FirstArraySlice : 0;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Width = std::max(1u, d.Width >> mip); sd.Height = std::max(1u, d.Height >> mip);
    sd.MipLevels = 1; sd.ArraySize = 1; sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Device* dev = nullptr; c->GetDevice(&dev);
    ID3D11Texture2D* st = nullptr;
    if (dev && d.SampleDesc.Count == 1 && SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &st))) {
        c->CopySubresourceRegion(st, 0, 0, 0, 0, tex, D3D11CalcSubresource(mip, slice, d.MipLevels), nullptr);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(c->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            char path[1200];
            std::snprintf(path, sizeof path, "%s/dump", hp_userdir());
            mkdir(path, 0777);
            std::snprintf(path, sizeof path, "%s/dump/f%lu_d%03u.raw", hp_userdir(), g_frame, g_draw_no);
            if (FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "%u %u %u %u\n", sd.Width, sd.Height, unsigned(d.Format), m.RowPitch);
                std::fwrite(m.pData, 1, (size_t)m.RowPitch * sd.Height, f);
                std::fclose(f);
                w64_log("[trace] dumped draw %u: %ux%u fmt %u (view fmt %u) mip %u slice %u -> %s", g_draw_no, sd.Width, sd.Height,
                        unsigned(d.Format), unsigned(vd.Format), mip, slice, path);
            }
            c->Unmap(st, 0);
        }
        st->Release();
    }
    if (dev) dev->Release();
    tex->Release();
}

// ---- HP_RESLOG: live D3D11 resource memory by kind ---------------------------------------------
// Every created buffer/texture gets a private-data object whose last Release (when DXVK destroys
// the resource) takes its estimated size off again; hp_reslog_report() logs the totals.
enum { RK_TEX, RK_CUBE, RK_RT, RK_DEPTH, RK_UAVTEX, RK_TEX3D, RK_STAGING, RK_DYNAMIC, RK_VB, RK_IB, RK_CB, RK_SBUF, RK_BUF, RK_N };
static const char* const rk_name[RK_N] = { "tex", "cube", "rt", "depth", "uav-tex", "tex3d", "staging", "dynamic", "vb", "ib", "cb", "sbuf", "buf" };
static std::atomic<int64_t> g_rk_bytes[RK_N], g_rk_count[RK_N], g_rk_peak;
static const GUID HP_RES_GUID = { 0x5e7d0001, 0x48b2, 0x4c1e, { 0x9a, 0x51, 0x68, 0x70, 0x2d, 0x72, 0x65, 0x73 } };
struct ResTrack final : public IUnknown {
    std::atomic<ULONG> ref{ 1 }; int kind = 0; int64_t bytes = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** p) override { if (p) *p = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref;
        if (!r) { g_rk_bytes[kind] -= bytes; g_rk_count[kind]--; delete this; }
        return r;
    }
};
static uint32_t fmt_bits(DXGI_FORMAT f, bool* bc) {
    *bc = false;
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM: *bc = true; return 4;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB: *bc = true; return 8;
    default: break;
    }
    if (f >= DXGI_FORMAT_R32G32B32A32_TYPELESS && f <= DXGI_FORMAT_R32G32B32A32_SINT) return 128;
    if (f >= DXGI_FORMAT_R32G32B32_TYPELESS && f <= DXGI_FORMAT_R32G32B32_SINT) return 96;
    if (f >= DXGI_FORMAT_R16G16B16A16_TYPELESS && f <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) return 64;
    if (f >= DXGI_FORMAT_R10G10B10A2_TYPELESS && f <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) return 32;
    if (f >= DXGI_FORMAT_R8G8_TYPELESS && f <= DXGI_FORMAT_R16_SINT) return 16;
    if (f >= DXGI_FORMAT_R8_TYPELESS && f <= DXGI_FORMAT_A8_UNORM) return 8;
    if (f >= DXGI_FORMAT_B5G6R5_UNORM && f <= DXGI_FORMAT_B5G5R5A1_UNORM) return 16;
    return 32;
}
static int64_t tex_bytes(uint32_t w, uint32_t h, uint32_t d, uint32_t mips, uint32_t arr, DXGI_FORMAT f) {
    bool bc; uint32_t bits = fmt_bits(f, &bc);
    if (!mips) { uint32_t m = std::max(w, std::max(h, d)); mips = 1; while (m > 1) { m >>= 1; mips++; } }
    int64_t t = 0;
    for (uint32_t i = 0; i < mips; i++) {
        uint64_t mw = std::max(1u, w >> i), mh = std::max(1u, h >> i), md = std::max(1u, d >> i);
        t += bc ? (int64_t)((mw + 3) / 4 * ((mh + 3) / 4) * bits * 2 * md) : (int64_t)(mw * mh * md * bits / 8);
    }
    return t * arr;
}
extern "C" void hp_reslog_report(void) {
    char line[1024]; int o = 0; int64_t tot = 0;
    for (int k = 0; k < RK_N; k++) {
        int64_t b = g_rk_bytes[k];
        tot += b;
        if (g_rk_count[k]) o += std::snprintf(line + o, sizeof line - o, " %s %lld MB/%lld", rk_name[k], (long long)(b >> 20), (long long)g_rk_count[k].load());
    }
    if (tot > g_rk_peak) g_rk_peak = tot;
    w64_log("[res] live %lld MB (peak %lld):%s", (long long)(tot >> 20), (long long)(g_rk_peak >> 20), line);
}
/* Superlog window line: live/peak tracked resource bytes. The
 * counters only fill when classify routed creates here, i.e.
 * HP_TEXLOG/HP_RESLOG or the super log is on. */
extern "C" void hp_reslog_totals(int64_t *live_bytes, int64_t *peak_bytes) {
    int64_t tot = 0;
    for (int k = 0; k < RK_N; k++) tot += g_rk_bytes[k].load(std::memory_order_relaxed);
    if (tot > g_rk_peak.load(std::memory_order_relaxed))
        g_rk_peak.store(tot, std::memory_order_relaxed);
    if (live_bytes) *live_bytes = tot;
    if (peak_bytes) *peak_bytes = g_rk_peak.load(std::memory_order_relaxed);
}
static void res_track(uint64_t out, int kind, int64_t bytes) {
    auto* r = out ? *reinterpret_cast<ID3D11Resource**>(out) : nullptr;
    if (!r) return;
    g_rk_bytes[kind] += bytes; g_rk_count[kind]++;
    auto* t = new ResTrack; t->kind = kind; t->bytes = bytes;
    r->SetPrivateDataInterface(HP_RES_GUID, t);
    t->Release();
    static std::atomic<unsigned> n{ 0 };
    if (++n % 2000 == 0 || bytes >= (32 << 20)) {
        if (bytes >= (32 << 20)) w64_log("[res] big %s %lld MB", rk_name[kind], (long long)(bytes >> 20));
        hp_reslog_report();
    }
}
static int tex_kind(UINT usage, UINT bind, UINT misc, bool is3d) {
    if (usage == D3D11_USAGE_STAGING) return RK_STAGING;
    if (bind & D3D11_BIND_DEPTH_STENCIL) return RK_DEPTH;
    if (bind & D3D11_BIND_RENDER_TARGET) return RK_RT;
    if (bind & D3D11_BIND_UNORDERED_ACCESS) return RK_UAVTEX;
    if (is3d) return RK_TEX3D;
    if (misc & D3D11_RESOURCE_MISC_TEXTURECUBE) return RK_CUBE;
    if (usage == D3D11_USAGE_DYNAMIC) return RK_DYNAMIC;
    return RK_TEX;
}

using NFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" uint64_t hp_native_trace(int kind, uint64_t fn, const uint64_t* a) {
    auto call = [&]() { return reinterpret_cast<NFn>(fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13]); };
    auto* c = reinterpret_cast<ID3D11DeviceContext*>(a[0]);
    switch (kind) {
    case NK_TEX2D: {            // (this, desc*, initial data*, out**): HP_TEXLOG / HP_RESLOG
        auto* d = reinterpret_cast<const D3D11_TEXTURE2D_DESC*>(a[1]);
        static unsigned long n, bytes;
        if (d && d->Width * d->Height >= 512 * 512 && getenv("HP_TEXLOG")) {
            n++; bytes += (unsigned long)d->Width * d->Height * d->ArraySize / 1024;
            if (n <= 60 || n % 100 == 0)
                w64_log("[tex] #%lu %ux%u mips %u arr %u fmt %u bind %#x  (sum ~%lu MB of px)", n, d->Width, d->Height, d->MipLevels,
                        d->ArraySize, unsigned(d->Format), d->BindFlags, bytes / 1024);
        }
        uint64_t r = call();
        if (uint32_t(r) == 0 && d) {
            int k = tex_kind(d->Usage, d->BindFlags, d->MiscFlags, false);
            int64_t b = tex_bytes(d->Width, d->Height, 1, d->MipLevels, d->ArraySize, d->Format) * std::max(1u, d->SampleDesc.Count);
            static int verbose = -1;
            if (verbose < 0) { const char* e = getenv("HP_RESLOG"); verbose = e && atoi(e) >= 2; }
            if (verbose && b >= (2 << 20) && k != RK_TEX)
                w64_log("[res] %s %ux%u mips %u arr %u fmt %u ms %u bind %#x misc %#x: %lld KB", rk_name[k], d->Width, d->Height, d->MipLevels,
                        d->ArraySize, unsigned(d->Format), d->SampleDesc.Count, d->BindFlags, d->MiscFlags, (long long)(b >> 10));
            res_track(a[3], k, b);
        }
        return r;
    }
    case NK_TEX1D: {
        auto* d = reinterpret_cast<const D3D11_TEXTURE1D_DESC*>(a[1]);
        uint64_t r = call();
        if (uint32_t(r) == 0 && d) res_track(a[3], tex_kind(d->Usage, d->BindFlags, d->MiscFlags, false), tex_bytes(d->Width, 1, 1, d->MipLevels, d->ArraySize, d->Format));
        return r;
    }
    case NK_TEX3D: {
        auto* d = reinterpret_cast<const D3D11_TEXTURE3D_DESC*>(a[1]);
        uint64_t r = call();
        if (uint32_t(r) == 0 && d) res_track(a[3], tex_kind(d->Usage, d->BindFlags, d->MiscFlags, true), tex_bytes(d->Width, d->Height, d->Depth, d->MipLevels, 1, d->Format));
        return r;
    }
    case NK_BUF: {
        auto* d = reinterpret_cast<const D3D11_BUFFER_DESC*>(a[1]);
        uint64_t r = call();
        if (uint32_t(r) == 0 && d) {
            int k = d->Usage == D3D11_USAGE_STAGING ? RK_STAGING : (d->BindFlags & D3D11_BIND_VERTEX_BUFFER) ? RK_VB
                  : (d->BindFlags & D3D11_BIND_INDEX_BUFFER) ? RK_IB : (d->BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? RK_CB
                  : (d->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) || (d->BindFlags & D3D11_BIND_UNORDERED_ACCESS) ? RK_SBUF : RK_BUF;
            res_track(a[3], k, d->ByteWidth);
        }
        return r;
    }
    case NK_TR_MAP: {           // (this, res, sub, type, flags, D3D11_MAPPED_SUBRESOURCE*)
        uint64_t r = call();
        if (uint32_t(r) == 0 && a[5]) {
            auto* res = reinterpret_cast<ID3D11Resource*>(a[1]);
            size_t n = buf_size(res);
            if (n) { std::lock_guard<std::mutex> l(g_tr_mu); Mem& m = g_mem[res]; m.p = *reinterpret_cast<uint8_t**>(a[5]); m.n = n; m.copy.clear(); m.touch_frame = g_frame; }
        }
        return r;
    }
    case NK_TR_UPD: case NK_TR_UPD1: {  // (this, dst, sub, box, src, rowpitch, depthpitch[, flags])
        auto* res = reinterpret_cast<ID3D11Resource*>(a[1]);
        size_t n = buf_size(res);
        if (n && a[4]) {
            std::lock_guard<std::mutex> l(g_tr_mu);
            Mem& m = g_mem[res];
            if (m.copy.size() != n) { m.copy.assign(n, 0); }
            m.n = n; m.p = nullptr; m.touch_frame = g_frame;
            const D3D11_BOX* box = reinterpret_cast<const D3D11_BOX*>(a[3]);
            size_t lo = box ? box->left : 0, hi = box ? box->right : n;
            if (hi > n) hi = n;
            if (hi > lo) std::memcpy(m.copy.data() + lo, reinterpret_cast<const void*>(a[4]), hi - lo);
        }
        return call();
    }
    case NK_TR_DI: case NK_TR_D: case NK_TR_DII: case NK_TR_DIN: {
        static unsigned long last_frame;
        if (g_frame != last_frame) { last_frame = g_frame; g_draw_no = 0; }
        g_draw_no++;
        if (tr_now()) {
            if (kind == NK_TR_DI) tr_draw(c, "IDX", uint32_t(a[1]), uint32_t(a[2]), int32_t(a[3]), 1);
            else if (kind == NK_TR_D) tr_draw(c, "DRW", uint32_t(a[1]), uint32_t(a[2]), 0, 1);
            else if (kind == NK_TR_DII) tr_draw(c, "IDXI", uint32_t(a[1]), uint32_t(a[3]), int32_t(a[4]), uint32_t(a[2]));
            else tr_draw(c, "DRWI", uint32_t(a[1]), uint32_t(a[3]), 0, uint32_t(a[2]));
        }
        uint64_t r = call();
        dump_rt(c);
        return r;
    }
    }
    return call();
}

extern "C" int hp_native_classify(void* self, uint64_t fn) {
    static const Slot ctx[] = {
        { vidx(&ID3D11DeviceContext::ClearDepthStencilView), NK_CLEAR_DSV },
        { vidx(&ID3D11DeviceContext::SetResourceMinLOD), NK_SET_MINLOD },
        { vidx(&ID3D11DeviceContext::GetResourceMinLOD), NK_GET_MINLOD },
    };
    static const Slot adapter[] = {
        { vidx(&IDXGIAdapter::GetDesc), NK_DESC_FIRST + D_ADAPTER },
        { vidx(&IDXGIAdapter1::GetDesc1), NK_DESC_FIRST + D_ADAPTER1 },
        { vidx(&IDXGIAdapter2::GetDesc2), NK_DESC_FIRST + D_ADAPTER2 },
        { vidx(&IDXGIAdapter4::GetDesc3), NK_DESC_FIRST + D_ADAPTER3 },
    };
    static const Slot output[] = {
        { vidx(&IDXGIOutput::GetDesc), NK_DESC_FIRST + D_OUTPUT },
        { vidx(&IDXGIOutput6::GetDesc1), NK_DESC_FIRST + D_OUTPUT1 },
    };
    static const Slot swap[] = {
        { vidx(&IDXGISwapChain::Present), NK_PRESENT },
        { vidx(&IDXGISwapChain1::Present1), NK_PRESENT1 },
        { vidx(&IDXGISwapChain::ResizeBuffers), NK_RESIZE_BUFFERS },
        { vidx(&IDXGISwapChain::ResizeTarget), NK_RESIZE_TARGET },
        { vidx(&IDXGISwapChain::SetFullscreenState), NK_SET_FULLSCREEN },
    };
    static const Slot factory[] = {
        { vidx(&IDXGIFactory::CreateSwapChain), NK_CREATE_SC },
        { vidx(&IDXGIFactory2::CreateSwapChainForHwnd), NK_CREATE_SC_HWND },
    };
    if (!g_logged_slots) {
        g_logged_slots = true;
        w64_log("[d3d11] vtable slots: ClearDSV %d MinLOD %d/%d, adapter desc %d/%d/%d/%d, output desc %d/%d",
                ctx[0].idx, ctx[1].idx, ctx[2].idx, adapter[0].idx, adapter[1].idx, adapter[2].idx, adapter[3].idx,
                output[0].idx, output[1].idx);
    }
    int k;
    if ((k = probe<ID3D11DeviceContext>(self, fn, ctx, 3))) return k;
    if (getenv("HP_TEXLOG") || getenv("HP_RESLOG") || hp_sl_env_on()) {
        static const Slot dev[] = {
            { vidx(&ID3D11Device::CreateTexture2D), NK_TEX2D }, { vidx(&ID3D11Device::CreateTexture1D), NK_TEX1D },
            { vidx(&ID3D11Device::CreateTexture3D), NK_TEX3D }, { vidx(&ID3D11Device::CreateBuffer), NK_BUF },
        };
        if ((k = probe<ID3D11Device>(self, fn, dev, 4))) return k;
    }
    if (trace_on()) {
        static const Slot tr[] = {
            { vidx(&ID3D11DeviceContext::Map), NK_TR_MAP },
            { vidx(&ID3D11DeviceContext::UpdateSubresource), NK_TR_UPD },
            { vidx(&ID3D11DeviceContext1::UpdateSubresource1), NK_TR_UPD1 },
            { vidx(&ID3D11DeviceContext::DrawIndexed), NK_TR_DI },
            { vidx(&ID3D11DeviceContext::Draw), NK_TR_D },
            { vidx(&ID3D11DeviceContext::DrawIndexedInstanced), NK_TR_DII },
            { vidx(&ID3D11DeviceContext::DrawInstanced), NK_TR_DIN },
        };
        if ((k = probe<ID3D11DeviceContext1>(self, fn, tr, 7))) return k;
    }
    if ((k = probe<IDXGIAdapter4>(self, fn, adapter, 4))) return k;
    if ((k = probe<IDXGIAdapter1>(self, fn, adapter, 2))) return k;
    if ((k = probe<IDXGIOutput6>(self, fn, output, 2))) return k;
    if ((k = probe<IDXGIOutput>(self, fn, output, 1))) return k;
    if ((k = probe<IDXGISwapChain1>(self, fn, swap, 5))) return k;
    if ((k = probe<IDXGISwapChain>(self, fn, swap, 5))) return k;
    if ((k = probe<IDXGIFactory2>(self, fn, factory, 2))) return k;
    if ((k = probe<IDXGIFactory>(self, fn, factory, 1))) return k;
    if (hp_sl_env_on()) {
        /* Superlog COM subclasses: same base kinds as ctx_fast
         * below (identical call semantics), subclass in the kind
         * high byte for the [superlog] com counters. Classify runs
         * once per method address; the hot path only reads the
         * cached kind. HP_D3DTRACE kinds above keep precedence. */
        static const Slot sl[] = {
            { vidx(&ID3D11DeviceContext::DrawIndexed), HP_SL_KIND(NK_REG4, HP_SL_SUB_DRAW) },
            { vidx(&ID3D11DeviceContext::Draw), HP_SL_KIND(NK_REG4, HP_SL_SUB_DRAW) },
            { vidx(&ID3D11DeviceContext::DrawIndexedInstanced), HP_SL_KIND(NK_REG8, HP_SL_SUB_DRAW) },
            { vidx(&ID3D11DeviceContext::DrawInstanced), HP_SL_KIND(NK_REG8, HP_SL_SUB_DRAW) },
            { vidx(&ID3D11DeviceContext::DrawIndexedInstancedIndirect), HP_SL_KIND(NK_REG4, HP_SL_SUB_DRAW) },
            { vidx(&ID3D11DeviceContext::DrawInstancedIndirect), HP_SL_KIND(NK_REG4, HP_SL_SUB_DRAW) },
            { vidx(&ID3D11DeviceContext::Dispatch), HP_SL_KIND(NK_REG4, HP_SL_SUB_DISPATCH) },
            { vidx(&ID3D11DeviceContext::DispatchIndirect), HP_SL_KIND(NK_REG4, HP_SL_SUB_DISPATCH) },
            { vidx(&ID3D11DeviceContext::Map), HP_SL_KIND(NK_REG8, HP_SL_SUB_MAP) },
            { vidx(&ID3D11DeviceContext::Unmap), HP_SL_KIND(NK_REG4, HP_SL_SUB_UNMAP) },
            { vidx(&ID3D11DeviceContext::UpdateSubresource), HP_SL_KIND(NK_REG8, HP_SL_SUB_UPDATE) },
            { vidx(&ID3D11DeviceContext1::UpdateSubresource1), HP_SL_KIND(NK_REG8, HP_SL_SUB_UPDATE) },
            { vidx(&ID3D11DeviceContext::CopyResource), HP_SL_KIND(NK_REG4, HP_SL_SUB_COPY) },
            { vidx(&ID3D11DeviceContext::CopySubresourceRegion), HP_SL_KIND(NK_GENERIC, HP_SL_SUB_COPY) },
            { vidx(&ID3D11DeviceContext::Flush), HP_SL_KIND(NK_REG4, HP_SL_SUB_FLUSH) },
        };
        if ((k = probe<ID3D11DeviceContext1>(self, fn, sl, (int)(sizeof sl / sizeof sl[0])))) return k;
    }
    // 10104: redundant-setter dedup (native_call.c, HP_COM_DEDUP=0
    // forwards everything). Scalar/pointer state only; shader
    // setters skip only with zero class instances, blend factor
    // is compared by content. ClearState/Execute/Finish forward
    // and invalidate the context's dedup entries.
    static const Slot ctx_dedup[] = {
        { vidx(&ID3D11DeviceContext::IASetInputLayout), NK_DEDUP_1 },
        { vidx(&ID3D11DeviceContext::IASetPrimitiveTopology), NK_DEDUP_1 },
        { vidx(&ID3D11DeviceContext::RSSetState), NK_DEDUP_1 },
        { vidx(&ID3D11DeviceContext::OMSetDepthStencilState), NK_DEDUP_2 },
        { vidx(&ID3D11DeviceContext::SetPredication), NK_DEDUP_2 },
        { vidx(&ID3D11DeviceContext::IASetIndexBuffer), NK_DEDUP_3 },
        { vidx(&ID3D11DeviceContext::VSSetShader), NK_DEDUP_SHADER },
        { vidx(&ID3D11DeviceContext::PSSetShader), NK_DEDUP_SHADER },
        { vidx(&ID3D11DeviceContext::GSSetShader), NK_DEDUP_SHADER },
        { vidx(&ID3D11DeviceContext::HSSetShader), NK_DEDUP_SHADER },
        { vidx(&ID3D11DeviceContext::DSSetShader), NK_DEDUP_SHADER },
        { vidx(&ID3D11DeviceContext::CSSetShader), NK_DEDUP_SHADER },
        { vidx(&ID3D11DeviceContext::OMSetBlendState), NK_DEDUP_BLEND },
        // 10105 array setters: tuple = array contents (native_call.c
        // com_arr_tuple), directional hazard gens (SRV=gen_srv,
        // RT=gen_rt, CB/sampler/VB/VP/scissor gen 0); UAV sets bump
        // both gens, *SetConstantBuffers1 drops CB-class entries.
        // 10106: opt-in HP_COM_DEDUP_ARR=1; default forwards all.
        { vidx(&ID3D11DeviceContext::VSSetConstantBuffers), NK_DEDUP_CB },
        { vidx(&ID3D11DeviceContext::PSSetConstantBuffers), NK_DEDUP_CB },
        { vidx(&ID3D11DeviceContext::GSSetConstantBuffers), NK_DEDUP_CB },
        { vidx(&ID3D11DeviceContext::HSSetConstantBuffers), NK_DEDUP_CB },
        { vidx(&ID3D11DeviceContext::DSSetConstantBuffers), NK_DEDUP_CB },
        { vidx(&ID3D11DeviceContext::CSSetConstantBuffers), NK_DEDUP_CB },
        { vidx(&ID3D11DeviceContext1::VSSetConstantBuffers1), NK_CB1 },
        { vidx(&ID3D11DeviceContext1::PSSetConstantBuffers1), NK_CB1 },
        { vidx(&ID3D11DeviceContext1::GSSetConstantBuffers1), NK_CB1 },
        { vidx(&ID3D11DeviceContext1::HSSetConstantBuffers1), NK_CB1 },
        { vidx(&ID3D11DeviceContext1::DSSetConstantBuffers1), NK_CB1 },
        { vidx(&ID3D11DeviceContext1::CSSetConstantBuffers1), NK_CB1 },
        { vidx(&ID3D11DeviceContext::VSSetSamplers), NK_DEDUP_ARR },
        { vidx(&ID3D11DeviceContext::PSSetSamplers), NK_DEDUP_ARR },
        { vidx(&ID3D11DeviceContext::GSSetSamplers), NK_DEDUP_ARR },
        { vidx(&ID3D11DeviceContext::HSSetSamplers), NK_DEDUP_ARR },
        { vidx(&ID3D11DeviceContext::DSSetSamplers), NK_DEDUP_ARR },
        { vidx(&ID3D11DeviceContext::CSSetSamplers), NK_DEDUP_ARR },
        { vidx(&ID3D11DeviceContext::VSSetShaderResources), NK_DEDUP_SRV },
        { vidx(&ID3D11DeviceContext::PSSetShaderResources), NK_DEDUP_SRV },
        { vidx(&ID3D11DeviceContext::GSSetShaderResources), NK_DEDUP_SRV },
        { vidx(&ID3D11DeviceContext::HSSetShaderResources), NK_DEDUP_SRV },
        { vidx(&ID3D11DeviceContext::DSSetShaderResources), NK_DEDUP_SRV },
        { vidx(&ID3D11DeviceContext::CSSetShaderResources), NK_DEDUP_SRV },
        { vidx(&ID3D11DeviceContext::OMSetRenderTargets), NK_DEDUP_RT },
        { vidx(&ID3D11DeviceContext::RSSetViewports), NK_DEDUP_VP },
        { vidx(&ID3D11DeviceContext::RSSetScissorRects), NK_DEDUP_SCISSOR },
        { vidx(&ID3D11DeviceContext::IASetVertexBuffers), NK_DEDUP_VB },
        { vidx(&ID3D11DeviceContext::CSSetUnorderedAccessViews), NK_HAZARD },
        { vidx(&ID3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews), NK_HAZARD },
        { vidx(&ID3D11DeviceContext::ClearState), NK_STATE_RESET },
        { vidx(&ID3D11DeviceContext::ExecuteCommandList), NK_STATE_RESET },
        { vidx(&ID3D11DeviceContext::FinishCommandList), NK_STATE_RESET },
        // Whole-state swap and stream-output write hazard: forward
        // + drop every dedup entry of the context.
        { vidx(&ID3D11DeviceContext1::SwapDeviceContextState), NK_STATE_RESET },
        { vidx(&ID3D11DeviceContext::SOSetTargets), NK_STATE_RESET },
    };
    {
        int slot = -1, matches = 0;
        k = probe_ex<ID3D11DeviceContext1>(
            self, fn, ctx_dedup,
            (int)(sizeof ctx_dedup / sizeof ctx_dedup[0]),
            &slot, &matches);
        if (k) {
            // 10107 (audit H1): the dedup cache key includes the
            // vtable slot (kind high byte, native_call.c
            // com_dedup_key), so distinct methods never share an
            // entry. If this fn address sits in more than one
            // slot of the table the linker folded two methods
            // together and a call through either slot is
            // indistinguishable here: never skip such a method.
            // Same-base non-skip kinds (state reset / hazard /
            // CB1) keep their kind -- both folded methods need
            // the same invalidation. A cross-base fold forwards
            // with invalidation when every shape is reg4, else
            // generic 14-arg forwarding.
            const bool skip_kind =
                (k >= NK_DEDUP_1 && k <= NK_DEDUP_BLEND) ||
                k == NK_DEDUP_ARR || k == NK_DEDUP_RT ||
                k == NK_DEDUP_VP || k == NK_DEDUP_SCISSOR ||
                k == NK_DEDUP_VB || k == NK_DEDUP_SRV ||
                k == NK_DEDUP_CB;
            if (matches > 1) {
                w64_log("[d3d11] dedup method %#llx in %d vtable slots (folded?); forwarding always, never skipping",
                        (unsigned long long)fn, matches);
                // Which bases share this address? The object is a
                // confirmed ID3D11DeviceContext1 (probe matched),
                // so re-reading its vtable here is in bounds.
                void** vt = *reinterpret_cast<void***>(self);
                bool cross_base = false, any_reg8 = false;
                for (const Slot& sl : ctx_dedup) {
                    if (sl.idx < 0 ||
                        reinterpret_cast<uint64_t>(vt[sl.idx]) != fn)
                        continue;
                    if (sl.kind != k) cross_base = true;
                    if (sl.kind == NK_DEDUP_VB ||
                        sl.kind == NK_HAZARD || sl.kind == NK_CB1)
                        any_reg8 = true;
                }
                if (!cross_base) {
                    if (!skip_kind) return k;
                    return k == NK_DEDUP_VB ? NK_REG8 : NK_REG4;
                }
                // Cross-base fold: forward + invalidate when every
                // shape fits reg4; generic 14-arg forwarding when
                // a reg8 shape is involved (invalidation cannot
                // be represented there, but the call itself is
                // forwarded exactly).
                return any_reg8 ? NK_GENERIC : NK_STATE_RESET;
            }
            if (skip_kind) {
                if (slot < 0 || slot > 255)
                    return k == NK_DEDUP_VB ? NK_REG8 : NK_REG4;
                return k | (slot << 8);
            }
            return k;
        }
    }
    // Fast register-only dispatch for hot ID3D11DeviceContext1 methods (avoids 10 guest stack reads/call)
    static const Slot ctx_fast[] = {
        { vidx(&ID3D11DeviceContext::DrawIndexed), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Draw), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Unmap), NK_REG4 },
        { vidx(&ID3D11DeviceContext::ClearRenderTargetView), NK_REG4 },
        { vidx(&ID3D11DeviceContext::CopyResource), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Dispatch), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Flush), NK_REG4 },
        { vidx(&ID3D11DeviceContext::DrawIndexedInstancedIndirect), NK_REG4 },
        { vidx(&ID3D11DeviceContext::DrawInstancedIndirect), NK_REG4 },
        { vidx(&ID3D11DeviceContext::DispatchIndirect), NK_REG4 },
        { vidx(&ID3D11DeviceContext1::DiscardView), NK_REG4 },
        { vidx(&ID3D11DeviceContext1::DiscardResource), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Begin), NK_REG4 },
        { vidx(&ID3D11DeviceContext::End), NK_REG4 },
        { vidx(&ID3D11DeviceContext::ClearUnorderedAccessViewUint), NK_REG4 },
        { vidx(&ID3D11DeviceContext::ClearUnorderedAccessViewFloat), NK_REG4 },
        { vidx(&ID3D11DeviceContext::GenerateMips), NK_REG4 },
        { vidx(&ID3D11DeviceContext::CopyStructureCount), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Map), NK_REG8 },
        { vidx(&ID3D11DeviceContext::DrawIndexedInstanced), NK_REG8 },
        { vidx(&ID3D11DeviceContext::DrawInstanced), NK_REG8 },
        { vidx(&ID3D11DeviceContext::UpdateSubresource), NK_REG8 },
        { vidx(&ID3D11DeviceContext1::UpdateSubresource1), NK_REG8 },
        { vidx(&ID3D11DeviceContext::GetData), NK_REG8 },
        { vidx(&ID3D11DeviceContext::ResolveSubresource), NK_REG8 },
        { vidx(&ID3D11DeviceContext1::ClearView), NK_REG8 },
    };
    if ((k = probe<ID3D11DeviceContext1>(self, fn, ctx_fast, (int)(sizeof ctx_fast / sizeof ctx_fast[0])))) return k;
    /* IUnknown methods on any D3D11/DXGI COM object: <=3 args.
     * Release (vt[2]) gets its own kind so native_call.c can
     * invalidate COM dedup entries when the refcount reaches 0
     * (ABA guard); QueryInterface/AddRef stay NK_REG4. */
    void** vt = *reinterpret_cast<void***>(self);
    if (vt && reinterpret_cast<uint64_t>(vt[2]) == fn)
        return NK_RELEASE;
    if (vt && (reinterpret_cast<uint64_t>(vt[0]) == fn ||
               reinterpret_cast<uint64_t>(vt[1]) == fn))
        return NK_REG4;
    return NK_GENERIC;
}

// GetDesc*(this, out): call with a native-layout struct, convert the name to UTF-16.
extern "C" int32_t hp_native_desc_call(int kind, void* self, uint64_t fn, void* out) {
    alignas(16) uint8_t buf[2048];
    std::memset(buf, 0, sizeof buf);
    using F = HRESULT (*)(void*, void*);
    HRESULT hr = reinterpret_cast<F>(fn)(self, out ? buf : nullptr);
    if (FAILED(hr) || !out) return hr;
    size_t nchars = 0, nsize = 0;
    switch (kind - NK_DESC_FIRST) {
    case D_ADAPTER:  nchars = 128; nsize = sizeof(DXGI_ADAPTER_DESC); break;
    case D_ADAPTER1: nchars = 128; nsize = sizeof(DXGI_ADAPTER_DESC1); break;
    case D_ADAPTER2: nchars = 128; nsize = sizeof(DXGI_ADAPTER_DESC2); break;
    case D_ADAPTER3: nchars = 128; nsize = sizeof(DXGI_ADAPTER_DESC3); break;
    case D_OUTPUT:   nchars = 32;  nsize = sizeof(DXGI_OUTPUT_DESC); break;
    case D_OUTPUT1:  nchars = 32;  nsize = sizeof(DXGI_OUTPUT_DESC1); break;
    default: return hr;
    }
    const WCHAR* name = reinterpret_cast<const WCHAR*>(buf);
    uint16_t* g = static_cast<uint16_t*>(out);
    for (size_t i = 0; i < nchars; i++) g[i] = uint16_t(name[i]);
    std::memcpy(static_cast<uint8_t*>(out) + nchars * 2, buf + nchars * sizeof(WCHAR), nsize - nchars * sizeof(WCHAR));
    return hr;
}

extern "C" int32_t hp_d3d11_create_device(void* adapter, uint32_t driver, uint32_t flags, const void* levels,
                                          uint32_t nlevels, uint32_t sdk, void** device, void* level, void** context) {
#if defined(HP_DXVK_VER_PAN)
    // panDXVK "1.10 Mali" keeps its state + pipeline caches in their
    // own subdir (dxvkpan_cache) so they never mix with 1.10.3-async
    // (dxvk1103_cache), 1.5.5, 3.2.1, 2.6.9 or the 1.9.2 caches in
    // the user dir root. panDXVK reads DXVK_STATE_CACHE_PATH for its
    // state cache; prepare_pan.py's VkPipelineCache patch looks in
    // the same dir. There is no shader-cache env in panDXVK.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvkpan_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_155)
    // 1.5.5 keeps its state + pipeline caches in their own subdir
    // (dxvk155_cache) so they never mix with 1.7.2 (dxvk172_cache),
    // 1.7.3, 3.2.1, 3.1.1, 2.7.1, 2.6.9, 1.10.3 or the 1.9.2 caches
    // in the user dir root. Upstream 1.5.5 reads
    // DXVK_STATE_CACHE_PATH for its state cache
    // (dxvk_state_cache.cpp getCacheDir); prepare_155.py's
    // VkPipelineCache patch looks in the same dir. There is no
    // shader-cache env in 1.5.5.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk155_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_172)
    // 1.7.2 keeps its state + pipeline caches in their own subdir
    // (dxvk172_cache) so they never mix with 1.7.3 (dxvk173_cache),
    // 3.2.1, 3.1.1, 2.7.1, 2.6.9, 1.10.3 or the 1.9.2 caches in
    // the user dir root. Upstream 1.7.2 reads
    // DXVK_STATE_CACHE_PATH for its state cache
    // (dxvk_state_cache.cpp getCacheDir); prepare_172.py's
    // VkPipelineCache patch looks in the same dir. There is no
    // shader-cache env in 1.7.2.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk172_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_173)
    // 1.7.3 keeps its state + pipeline caches in their own subdir
    // (dxvk173_cache) so they never mix with 3.2.1 (dxvk321_cache),
    // 3.1.1 (dxvk311_cache), 2.7.1 (dxvk271_cache), 2.6.9, 1.10.3 or
    // the 1.9.2 caches in the user dir root. Upstream 1.7.3 reads
    // DXVK_STATE_CACHE_PATH for its state cache
    // (dxvk_state_cache.cpp getCacheDir); prepare_173.py's
    // VkPipelineCache patch looks in the same dir. There is no
    // shader-cache env in 1.7.3.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk173_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_311)
    // 3.1.1 keeps its pipeline + shader caches in their own subdir
    // (dxvk311_cache) so they never mix with 3.2.1 (dxvk321_cache),
    // 2.7.1 (dxvk271_cache), 2.6.9 or other caches. Upstream 3.1.1
    // reads DXVK_SHADER_CACHE_PATH for its shader cache
    // (dxvk_shader_cache.cpp); DXVK_STATE_CACHE_PATH is where
    // prepare_311.py's VkPipelineCache patch looks.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk311_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
        if (!getenv("DXVK_SHADER_CACHE_PATH")) setenv("DXVK_SHADER_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_271)
    // 2.7.1 keeps its pipeline cache in its own subdir so it never
    // mixes with the 2.6.9 (dxvk269_cache), 3.2.1 (dxvk321_cache)
    // or other caches. Upstream 2.7.1 has no shader-cache env;
    // DXVK_STATE_CACHE_PATH is where prepare_271.py's
    // VkPipelineCache patch looks.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk271_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_270)
    // 2.7.0 keeps its pipeline cache in its own subdir
    // (dxvk270_cache) so it never mixes with 2.7.1 (dxvk271_cache),
    // 2.6.9, 3.2.1 or other caches. Upstream 2.7.0 has no
    // shader-cache env; DXVK_STATE_CACHE_PATH is where
    // prepare_270.py's VkPipelineCache patch looks.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk270_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_262)
    // 2.6.2 keeps its pipeline cache in its own subdir
    // (dxvk262_cache) so it never mixes with 2.6.9
    // (dxvk269_cache), 2.7.0, 3.2.1 or other caches. Upstream
    // 2.6.2 has no shader-cache env; DXVK_STATE_CACHE_PATH is
    // where prepare_262.py's VkPipelineCache patch looks.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk262_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_310)
    // 3.1.0 keeps its pipeline + shader caches in their own subdir
    // (dxvk310_cache) so they never mix with 3.1.1 (dxvk311_cache),
    // 3.2.1, 2.7.1, 2.6.9 or other caches. Upstream 3.1.0 reads
    // DXVK_SHADER_CACHE_PATH for its shader cache
    // (dxvk_shader_cache.cpp); DXVK_STATE_CACHE_PATH is where
    // prepare_310.py's VkPipelineCache patch looks.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk310_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
        if (!getenv("DXVK_SHADER_CACHE_PATH")) setenv("DXVK_SHADER_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_320)
    // 3.2.0 keeps its pipeline + shader caches in their own subdir
    // (dxvk320_cache) so they never mix with 3.2.1 (dxvk321_cache),
    // 3.1.1, 2.7.1, 2.6.9 or other caches. Upstream 3.2.0 reads
    // DXVK_SHADER_CACHE_PATH for its shader cache
    // (dxvk_shader_cache.cpp); DXVK_STATE_CACHE_PATH is where
    // prepare_320.py's VkPipelineCache patch looks.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk320_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
        if (!getenv("DXVK_SHADER_CACHE_PATH")) setenv("DXVK_SHADER_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_321)
    // 3.2.1 keeps its pipeline + shader caches in their own subdir so
    // they never mix with the 2.6.9 (dxvk269_cache) or other caches.
    // Upstream 3.2.1 reads DXVK_SHADER_CACHE_PATH for its shader cache
    // (dxvk_shader_cache.cpp); DXVK_STATE_CACHE_PATH is where
    // prepare_321.py's VkPipelineCache patch looks.
    if (w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk321_cache", w64_userdir);
        mkdir(cachePath, 0777);
        if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
        if (!getenv("DXVK_SHADER_CACHE_PATH")) setenv("DXVK_SHADER_CACHE_PATH", cachePath, 0);
    }
#elif defined(HP_DXVK_VER_1103)
    // 1.10.3-async keeps its state/pipeline caches in their own subdir so
    // they never mix with the 1.9.2/2.6.9 caches in the user dir root.
    if (!getenv("DXVK_STATE_CACHE_PATH") && w64_userdir[0]) {
        static char cachePath[1100];
        std::snprintf(cachePath, sizeof cachePath, "%s/dxvk1103_cache", w64_userdir);
        mkdir(cachePath, 0777);
        setenv("DXVK_STATE_CACHE_PATH", cachePath, 0);
    }
#else
    if (!getenv("DXVK_STATE_CACHE_PATH") && w64_userdir[0]) setenv("DXVK_STATE_CACHE_PATH", w64_userdir, 0);
#endif
#ifndef __ANDROID__
    // host test: present into an X window (Xvfb), sized like the runtime's screen
    if (!hp_wsi_window_handle()) {
        uint32_t w = 1280, h = 720;
        if (const char* s = getenv("W64_SCREEN")) std::sscanf(s, "%ux%u", &w, &h);
        hp_wsi_host_open(w, h);
    }
#endif
    flags &= ~uint32_t(D3D11_CREATE_DEVICE_DEBUG);
    HRESULT hr = D3D11CreateDevice(static_cast<IDXGIAdapter*>(adapter), D3D_DRIVER_TYPE(driver), nullptr, flags,
                                   static_cast<const D3D_FEATURE_LEVEL*>(levels), nlevels, sdk,
                                   reinterpret_cast<ID3D11Device**>(device), static_cast<D3D_FEATURE_LEVEL*>(level),
                                   reinterpret_cast<ID3D11DeviceContext**>(context));
    unsigned fl = 0;
    if (device && *device) fl = static_cast<ID3D11Device*>(*device)->GetFeatureLevel();
    w64_log("[d3d11] D3D11CreateDevice(adapter %p, driver %u, flags %#x, %u levels) -> %#x, feature level %#x",
            adapter, driver, flags, nlevels, unsigned(hr), fl);
    return hr;
}

static std::mutex g_dxgi_factory_mu;
static IDXGIFactory1* g_dxgi_factory = nullptr;

extern "C" int32_t hp_dxgi_create_factory(uint32_t flags, const void* riid, void** out) {
    if (!riid || !out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lk(g_dxgi_factory_mu);
    if (!g_dxgi_factory) {
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&g_dxgi_factory));
        w64_log("[dxgi] CreateDXGIFactory(flags %#x) -> %#x %p", flags, unsigned(hr), g_dxgi_factory);
        if (FAILED(hr)) { *out = nullptr; return hr; }
    }
    return g_dxgi_factory->QueryInterface(*static_cast<const IID*>(riid), out);
}

// IDXGISwapChain::Present / IDXGISwapChain1::Present1. Waits while the app has no surface
// (paused), and keeps the frame latency waitable object counting when DXVK skips a present
// (DXGI_STATUS_OCCLUDED, no swap chain): on Windows it is signalled for every Present, and Unity
// waits on it before each frame.
/* Real presented frames only (hp_present_count.h): TEST probes and
 * failed/occluded presents never advance this counter. */
extern "C" unsigned long hp_present_count(void) { return __atomic_load_n(&g_frame, __ATOMIC_RELAXED); }
/* Present timestamps (us) ring for the HUD median frame time.
 * Measurement only: one relaxed store per real present, read at
 * HUD poll rate. Typical (median) frame time is what smoothness
 * perception tracks; the mean FPS beside it still counts spikes. */
static uint64_t mono_us(); /* defined below with mono_ns */
static uint64_t g_pres_ts[180];
static std::atomic<unsigned long> g_pres_ts_n{0};
extern "C" int hp_frame_median_ms10(void) {
    unsigned long total = g_pres_ts_n.load(std::memory_order_relaxed);
    if (total < 8) return 0;
    uint64_t now = mono_us();
    uint64_t newest = g_pres_ts[(total - 1) % 180];
    if (now < newest || now - newest > 1000000ull) return 0; /* paused/stale */
    float dts[120];
    int cnt = 0;
    unsigned long avail = total < 180 ? total : 180;
    for (unsigned long i = 1; i < avail && cnt < 120; i++) {
        uint64_t cur = g_pres_ts[(total - i) % 180];
        uint64_t prev = g_pres_ts[(total - i - 1) % 180];
        if (cur <= prev || now - cur > 2000000ull) break;
        dts[cnt++] = (float)(cur - prev) / 1000.0f;
    }
    if (cnt < 7) return 0;
    for (int i = 1; i < cnt; i++) { /* insertion sort, HUD rate */
        float v = dts[i]; int j = i - 1;
        while (j >= 0 && dts[j] > v) { dts[j + 1] = dts[j]; j--; }
        dts[j + 1] = v;
    }
    return (int)(dts[cnt / 2] * 10.0f + 0.5f);
}
/* alignas(64): pipeline-compile/suspend threads add to these while the
 * Present thread exchanges them every frame; one counter per cache line
 * keeps those writers from false-sharing with each other / the reader. */
alignas(64) static std::atomic<uint32_t> g_st_gp_n{0};
alignas(64) static std::atomic<uint32_t> g_st_cp_n{0};
alignas(64) static std::atomic<uint32_t> g_st_sp_n{0};
alignas(64) static std::atomic<uint64_t> g_st_gp_us{0};
alignas(64) static std::atomic<uint64_t> g_st_cp_us{0};
alignas(64) static std::atomic<uint64_t> g_st_sp_us{0};
static int stutter_on() {
    static int on = -1;
    /* Default ON (0.4.13): the house-entry collapse (300 presents in 71 s,
     * audio unaffected, no errors) needs frame-time evidence in every log.
     * Summary every 150f; spike lines only for dt>=250ms, capped. HP_STUTTER=0 off. */
    if (on < 0) { const char* e = getenv("HP_STUTTER"); on = (!e || atoi(e) != 0) ? 1 : 0; }
    return on;
}
extern "C" void hp_stutter_add_pipe(int is_compute, uint64_t us) {
    if (!stutter_on()) return;
    if (is_compute) { g_st_cp_n.fetch_add(1, std::memory_order_relaxed); g_st_cp_us.fetch_add(us, std::memory_order_relaxed); }
    else            { g_st_gp_n.fetch_add(1, std::memory_order_relaxed); g_st_gp_us.fetch_add(us, std::memory_order_relaxed); }
}
extern "C" void hp_stutter_add_susp(uint64_t us) {
    if (!stutter_on()) return;
    g_st_sp_n.fetch_add(1, std::memory_order_relaxed);
    g_st_sp_us.fetch_add(us, std::memory_order_relaxed);
}
static uint64_t mono_ns() {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static uint64_t mono_us() { return mono_ns() / 1000ull; }

/* ---- frame-spike profiler aggregator (HP_SPIKE_PROF=0 kills) ----------
 * Producers (IO/RemoteStorage/MF, in the main library) add measured
 * durations here through the backend vtable; thermal/memory/prefetch
 * state arrives the same way. The Present thread exchanges the
 * counters every frame and attributes dt: gate (paused/no-surface
 * wait in hp_wsi_present_begin) + pres (inside DXVK Present: GPU /
 * presentation wait) + pace (our own fps-cap sleep, intentional) +
 * cpu (residual: guest main thread + everything not measured above).
 * io/remote/mf/pipe/susp are sub-measurements that may overlap cpu
 * (same thread) or run beside it (worker threads), so their shares
 * are reported next to, not inside, the cpu/pres/pace split.
 * Log-only: no behaviour, resolution or swapchain change. */
alignas(64) static std::atomic<uint64_t> g_spk_us[HP_SPIKE_NCAT];
alignas(64) static std::atomic<uint64_t> g_spk_bytes[HP_SPIKE_NCAT];
alignas(64) static std::atomic<uint32_t> g_spk_n[HP_SPIKE_NCAT];
static std::atomic<int> g_spk_th_status{-1}, g_spk_th_headroom{-1}, g_spk_th_cap{-1};
static std::atomic<int> g_spk_mem_trim{-1}, g_spk_mem_low{0}, g_spk_pf_active{0};
static std::atomic<uint64_t> g_spk_th_at_us{0}, g_spk_mem_at_us{0};
static int spike_on() { return hp_spike_prof_on(); }
/* DRS shadow telemetry (2026-12-17): default OFF. When on, the 150f
 * aggregator also feeds hp_drs_shadow.h and logs what a DRS controller
 * WOULD have done. It never touches resolution/swapchain/SurfaceView;
 * real DRS is forbidden without Eai's explicit order for that part. */
static int drs_shadow_on() {
    static int on = -1;
    if (on < 0) { const char* e = getenv("HP_DRS_SHADOW"); on = (e && atoi(e) != 0) ? 1 : 0; }
    return on;
}
static float spike_threshold_ms() {
    static float thr = -1.0f;
    if (thr < 0) {
        const char* e = getenv("HP_SPIKE_MS");
        thr = (e && *e) ? (float)atof(e) : 100.0f;
        if (thr < 50.0f) thr = 50.0f;
        if (thr > 1000.0f) thr = 1000.0f;
    }
    return thr;
}
extern "C" void hp_spike_add(int cat, uint64_t us, uint64_t bytes) {
    if (!spike_on() || cat < 0 || cat >= HP_SPIKE_NCAT) return;
    g_spk_n[cat].fetch_add(1, std::memory_order_relaxed);
    g_spk_us[cat].fetch_add(us, std::memory_order_relaxed);
    if (bytes) g_spk_bytes[cat].fetch_add(bytes, std::memory_order_relaxed);
}
extern "C" void hp_spike_set_thermal(int status, int headroom_milli, int effective_cap) {
    if (!spike_on()) return;
    g_spk_th_status.store(status, std::memory_order_relaxed);
    g_spk_th_headroom.store(headroom_milli, std::memory_order_relaxed);
    g_spk_th_cap.store(effective_cap, std::memory_order_relaxed);
    g_spk_th_at_us.store(mono_us(), std::memory_order_relaxed);
}
extern "C" void hp_spike_set_memory(int trim_level, int low_memory) {
    if (!spike_on()) return;
    g_spk_mem_trim.store(trim_level, std::memory_order_relaxed);
    g_spk_mem_low.store(low_memory, std::memory_order_relaxed);
    g_spk_mem_at_us.store(mono_us(), std::memory_order_relaxed);
}
extern "C" void hp_spike_set_prefetch(int active) {
    if (!spike_on()) return;
    g_spk_pf_active.store(active ? 1 : 0, std::memory_order_relaxed);
}
/* Precision monotonic frame pacer driven by W64_FPS_CAP (or HP_FPS_LIMIT override; 0 = uncapped).
 * Prevents 120 Hz MAILBOX displays from spinning menus/loading at 150-300 fps and heating the SoC,
 * and locks 30 FPS mode to exact 33.33 ms intervals (4x divider on 120 Hz, 2x on 60 Hz).
 *
 * Sleep, don't spin (0.4.4): the old pacer busy-waited up to 400 us at the end of
 * every frame (~12 ms/s of a big core at 30 fps, pure heat). Now it sleeps with
 * clock_nanosleep(TIMER_ABSTIME) until the deadline minus a small residual spin
 * (default 50 us, only to absorb wakeup jitter). Kill-switch / A/B knob:
 * HP_PACER_SPIN_US=<us> (400 = pre-0.4.4 behaviour, 0 = pure sleep, clamped to
 * 0..1000). The effective value is logged once at pacer init. */
static std::atomic<int> g_fps_cap_override{-1};
extern "C" void hp_set_fps_cap(int cap) {
    if (cap < 0) cap = 0;
    if (cap > 240) cap = 240;
    g_fps_cap_override.store(cap, std::memory_order_relaxed);
    w64_log("[dxgi] frame pacer cap set live: %d fps", cap);
}
static int effective_fps_cap() {
    int ovr = g_fps_cap_override.load(std::memory_order_relaxed);
    if (ovr >= 0) return ovr;
    const char* e = getenv("HP_FPS_LIMIT");
    if (!e || !*e) e = getenv("W64_FPS_CAP");
    return (e && *e) ? atoi(e) : 0;
}
static void pace_frame_if_capped() {
    static int cap = -2;
    static int spin_us = 50;
    if (cap == -2) {
        const char* ovr = getenv("HP_FPS_LIMIT");
        if (ovr && *ovr) {
            cap = atoi(ovr);
        } else {
            const char* e = getenv("W64_FPS_CAP");
            cap = (e && *e) ? atoi(e) : 0;
        }
        const char* sp = getenv("HP_PACER_SPIN_US");
        if (sp && *sp) spin_us = atoi(sp);
        if (spin_us < 0) spin_us = 0;
        if (spin_us > 1000) spin_us = 1000;
        if (cap > 0) w64_log("[dxgi] frame pacer active: %d fps (%.2f ms), spin %d us (HP_PACER_SPIN_US)",
                             cap, 1000.0 / cap, spin_us);
    }
    int live = effective_fps_cap();
    if (live != cap) { cap = live; }
    if (cap <= 0) return;
    static uint64_t next_ns = 0;
    const uint64_t period_ns = 1000000000ull / (uint64_t)cap;
    const uint64_t spin_ns = (uint64_t)spin_us * 1000ull;
    uint64_t now = mono_ns();
    if (next_ns == 0 || now > next_ns + period_ns) {
        next_ns = now + period_ns;
        return;
    }
    while ((now = mono_ns()) < next_ns) {
        uint64_t remain_ns = next_ns - now;
        if (remain_ns > spin_ns) {
            uint64_t wake = next_ns - spin_ns;
            struct timespec ts;
            ts.tv_sec = (time_t)(wake / 1000000000ull);
            ts.tv_nsec = (long)(wake % 1000000000ull);
            int rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
            if (rc != 0 && rc != EINTR) break; /* never busy-wait on a sleep error */
            /* EINTR / early wake: loop re-checks and sleeps again if needed. */
        } else {
#if defined(__aarch64__)
            __asm__ __volatile__("yield" ::: "memory");
#endif
        }
    }
    next_ns += period_ns;
}
extern "C" int32_t hp_native_present(int kind, void* self, uint64_t fn, uint32_t sync, uint32_t flags, const void* params) {
    static int sync_ovr = -2;
    if (sync_ovr == -2) {
        const char* e = getenv("HP_SYNC_INTERVAL");
#ifdef __ANDROID__
        /* Default to sync=0 on Android: our monotonic pace_frame_if_capped() paces 30/48/60 fps
         * cleanly without FIFO VSync queuing 2-4 frames of controller latency. */
        sync_ovr = (e && *e) ? atoi(e) : 0;
#else
        sync_ovr = (e && *e) ? atoi(e) : -1;
#endif
    }
    if (sync_ovr >= 0) sync = (uint32_t)sync_ovr;
    int st = stutter_on() || spike_on() || drs_shadow_on();
    uint64_t pt0 = st ? mono_us() : 0;
    hp_wsi_present_begin();
    uint64_t pt_gate = st ? mono_us() : 0;
    HRESULT hr;
    if (kind == NK_PRESENT1)
        hr = reinterpret_cast<HRESULT (*)(void*, UINT, UINT, const void*)>(fn)(self, sync, flags, params);
    else
        hr = reinterpret_cast<HRESULT (*)(void*, UINT, UINT)>(fn)(self, sync, flags);
    hp_wsi_present_end();
    uint64_t pt_pres = st ? mono_us() : 0;
    if (hr == E_FAIL && !hp_wsi_has_window()) {
        /* Surface died while backgrounding: report occluded instead of a fatal
         * E_FAIL so the game survives pause/resume on every backend. The
         * frame-latency waitable is still released below (hr != S_OK). */
#ifndef DXGI_STATUS_OCCLUDED
#define DXGI_STATUS_OCCLUDED ((HRESULT)HP_HR_DXGI_STATUS_OCCLUDED)
#endif
static_assert((uint32_t)DXGI_STATUS_OCCLUDED == HP_HR_DXGI_STATUS_OCCLUDED,
              "DXGI_STATUS_OCCLUDED value drift");
        hr = DXGI_STATUS_OCCLUDED;
        static unsigned long occluded_n;
        if (occluded_n++ < 20)
            w64_log("[dxgi] Present E_FAIL with no window -> DXGI_STATUS_OCCLUDED (backgrounding)");
    }
    if (!(flags & DXGI_PRESENT_TEST)) {
#ifdef HP_DXVK_PLUGIN
        if (g_host.adpf_report_frame) {
            static uint64_t s_prev_adpf_ns = 0;
            uint64_t now_ns = mono_ns();
            if (s_prev_adpf_ns) {
                int64_t act_ns = (int64_t)(now_ns - s_prev_adpf_ns);
                if (act_ns > 1000000LL && act_ns < 250000000LL) {
                    /* Same source as the pacer, read live so a Quick Menu
                     * cap change (30/40/60) retargets ADPF immediately. */
                    int c = effective_fps_cap();
                    int64_t s_tgt_ns = (c >= 10 && c <= 240) ? (1000000000LL / c) : 16666667LL;
                    g_host.adpf_report_frame(act_ns, s_tgt_ns);
                }
            }
            s_prev_adpf_ns = now_ns;
        }
#endif
        pace_frame_if_capped();
    }
    uint64_t pt1 = st ? mono_us() : 0;
    /* Frame counter (g_frame / hp_present_count): only a real,
     * successful present advances it. DXGI_PRESENT_TEST probes and
     * failed/occluded presents presented no frame; counting them
     * inflated the HUD FPS (and every rate/gate fed by this
     * counter: aux-gate spike, dynprio/precompile phase, boot
     * stage). Ignored calls are tallied and printed on the
     * periodic [dxgi] line below, so a log proves whether they
     * ever distorted the number. Rule: hp_present_count.h. */
    static hp_present_counter_t s_pc;
    static unsigned long bad;
    hp_present_kind_t pk = hp_present_counter_note(&s_pc, flags, (int32_t)hr);
    unsigned long n = s_pc.real;
    if (pk == HP_PRESENT_REAL)
        __atomic_store_n(&g_frame, n, __ATOMIC_RELAXED);
    else if (pk == HP_PRESENT_IGNORED_TEST && s_pc.test == 1)
        w64_log("[dxgi] first DXGI_PRESENT_TEST probe ignored by frame counter (no frame presented); ignored totals on the periodic fps line");
    if (pk == HP_PRESENT_REAL) {
        /* Median frame-time ring: same real-frame rule, or a burst
         * of occluded presents would shrink the shown frame time. */
        unsigned long ti = g_pres_ts_n.load(std::memory_order_relaxed);
        g_pres_ts[ti % 180] = pt_pres ? pt_pres : mono_us();
        g_pres_ts_n.store(ti + 1, std::memory_order_relaxed);
    }
    if (st && !(flags & DXGI_PRESENT_TEST)) {
        static uint64_t prev_t = 0;
        static float dts[150];
        static int dti = 0;
        static uint32_t bkt[6], w_gp_n, w_cp_n, w_sp_n;
        static uint64_t w_gp_us, w_cp_us, w_sp_us;
        /* spike-profiler window (same 150f cadence as [stutter]) */
        static uint64_t w_dt_us, w_cpu_us, w_cpu_other_us, w_pres_us, w_gate_us, w_pace_us;
        static uint64_t w_cat_us[HP_SPIKE_NCAT], w_cat_bytes[HP_SPIKE_NCAT];
        static uint32_t w_cat_n[HP_SPIKE_NCAT];
        static uint32_t w_frames, w_hot, w_pf, w_lowmem, w_spikes, w_spike_hot, w_suppressed;
        /* [superlog] frame extras: exact slow-frame counts and
         * worst-frame attribution ([stutter] buckets/p50/p95/p99/
         * max and [spike-prof] shares already exist; not repeated).
         * Only accumulated when the super log is on. */
        static uint32_t w_gt33, w_gt50, w_gt100, w_gt200, w_worst_dom;
        static float w_min_dt, w_worst_dt;
        static unsigned long w_worst_f;
        static uint64_t w_pres_max_us, w_cpu_max_us, w_gate_max_us;
        static uint32_t w_dom[8]; /* cpu,pres,gate,io,remote,mf,pipe,susp (dt>=45ms frames) */
        static const char* const dom_names[8] = { "cpu", "pres", "gate", "io", "remote", "mf", "pipe", "susp" };
        uint32_t gp_n = g_st_gp_n.exchange(0, std::memory_order_relaxed);
        uint64_t gp_us = g_st_gp_us.exchange(0, std::memory_order_relaxed);
        uint32_t cp_n = g_st_cp_n.exchange(0, std::memory_order_relaxed);
        uint64_t cp_us = g_st_cp_us.exchange(0, std::memory_order_relaxed);
        uint32_t sp_n = g_st_sp_n.exchange(0, std::memory_order_relaxed);
        uint64_t sp_us = g_st_sp_us.exchange(0, std::memory_order_relaxed);
        w_gp_n += gp_n; w_gp_us += gp_us; w_cp_n += cp_n; w_cp_us += cp_us; w_sp_n += sp_n; w_sp_us += sp_us;
        uint32_t cat_n[HP_SPIKE_NCAT]; uint64_t cat_us[HP_SPIKE_NCAT], cat_bytes[HP_SPIKE_NCAT];
        for (int i = 0; i < HP_SPIKE_NCAT; i++) {
            cat_n[i] = g_spk_n[i].exchange(0, std::memory_order_relaxed);
            cat_us[i] = g_spk_us[i].exchange(0, std::memory_order_relaxed);
            cat_bytes[i] = g_spk_bytes[i].exchange(0, std::memory_order_relaxed);
            w_cat_n[i] += cat_n[i]; w_cat_us[i] += cat_us[i]; w_cat_bytes[i] += cat_bytes[i];
        }
        if (prev_t) {
            uint64_t dt_us = pt1 - prev_t;
            float dt = (float)dt_us / 1000.0f;
            float pr = (float)(pt1 - pt0) / 1000.0f; /* legacy pres= (incl. pace) */
            uint64_t gate_us = pt_gate - pt0;
            uint64_t pres_us = pt_pres - pt_gate;
            uint64_t pace_us = pt1 - pt_pres;
            uint64_t cpu_us = dt_us > gate_us + pres_us + pace_us
                                  ? dt_us - gate_us - pres_us - pace_us : 0;
            uint64_t sub_us = cat_us[HP_SPIKE_IO] + cat_us[HP_SPIKE_REMOTE] + cat_us[HP_SPIKE_MF];
            uint64_t cpu_other_us = cpu_us > sub_us ? cpu_us - sub_us : 0;
            uint64_t pipe_us = gp_us + cp_us;
            int bi = dt < 20 ? 0 : dt < 30 ? 1 : dt < 45 ? 2 : dt < 80 ? 3 : dt < 150 ? 4 : 5;
            bkt[bi]++;
            int th_status = g_spk_th_status.load(std::memory_order_relaxed);
            int hot = th_status >= 2; /* moderate+ */
            int pf = g_spk_pf_active.load(std::memory_order_relaxed);
            int lowmem = g_spk_mem_low.load(std::memory_order_relaxed);
            w_frames++; w_dt_us += dt_us; w_cpu_us += cpu_us; w_cpu_other_us += cpu_other_us;
            w_pres_us += pres_us; w_gate_us += gate_us; w_pace_us += pace_us;
            if (hot) w_hot++;
            if (pf) w_pf++;
            if (lowmem) w_lowmem++;
            /* dominant bucket for slow frames; pace excluded (cap sleep) */
            uint64_t dom_v[8] = { cpu_other_us, pres_us, gate_us, cat_us[HP_SPIKE_IO],
                                  cat_us[HP_SPIKE_REMOTE], cat_us[HP_SPIKE_MF], pipe_us, sp_us };
            int dom = 0;
            for (int i = 1; i < 8; i++) if (dom_v[i] > dom_v[dom]) dom = i;
            if (dt >= 45.0f) w_dom[dom]++;
            if (hp_sl_env_on()) {
                if (dt > 33.0f) w_gt33++;
                if (dt > 50.0f) w_gt50++;
                if (dt > 100.0f) w_gt100++;
                if (dt > 200.0f) w_gt200++;
                if (w_min_dt == 0 || dt < w_min_dt) w_min_dt = dt;
                if (dt > w_worst_dt) {
                    w_worst_dt = dt; w_worst_f = n;
                    w_worst_dom = (uint32_t)dom;
                }
                if (pres_us > w_pres_max_us) w_pres_max_us = pres_us;
                if (cpu_us > w_cpu_max_us) w_cpu_max_us = cpu_us;
                if (gate_us > w_gate_max_us) w_gate_max_us = gate_us;
            }
            if (spike_on()) {
                if (dt >= spike_threshold_ms()) {
                    w_spikes++;
                    if (hot) w_spike_hot++;
                    /* rate-limit: at most 1 line / 2 s, 200 per session;
                     * suppressed spikes are counted in [spike-prof] */
                    static uint64_t last_spike_log_us = 0;
                    static int spike_logged = 0;
                    if (spike_logged < 200 && pt1 - last_spike_log_us >= 2000000ull) {
                        spike_logged++;
                        last_spike_log_us = pt1;
                        int th_hr = g_spk_th_headroom.load(std::memory_order_relaxed);
                        uint64_t th_at = g_spk_th_at_us.load(std::memory_order_relaxed);
                        w64_log("[spike] f%lu dt=%.1fms pres=%.1fms sync=%u | cpu=%.1f gate=%.1f pace=%.1f io=%u(%.1fms,%.2fMiB) remote=%u(%.1fms) mf=%u(%.1fms) gp=%u(%.1fms) cp=%u(%.1fms) susp=%u(%.1fms) dom=%s th=%d/hr=%.2f/cap=%d(age=%.0fs) mem=trim%d/low%d pf=%d",
                                n, dt, pres_us / 1000.0, sync, cpu_us / 1000.0, gate_us / 1000.0,
                                pace_us / 1000.0, cat_n[HP_SPIKE_IO], cat_us[HP_SPIKE_IO] / 1000.0,
                                cat_bytes[HP_SPIKE_IO] / 1048576.0, cat_n[HP_SPIKE_REMOTE],
                                cat_us[HP_SPIKE_REMOTE] / 1000.0, cat_n[HP_SPIKE_MF],
                                cat_us[HP_SPIKE_MF] / 1000.0, gp_n, gp_us / 1000.0, cp_n,
                                cp_us / 1000.0, sp_n, sp_us / 1000.0, dom_names[dom], th_status,
                                th_hr >= 0 ? th_hr / 1000.0 : -1.0,
                                g_spk_th_cap.load(std::memory_order_relaxed),
                                th_at ? (pt1 - th_at) / 1000000.0 : -1.0,
                                g_spk_mem_trim.load(std::memory_order_relaxed), lowmem, pf);
                    } else {
                        w_suppressed++;
                    }
                }
            } else if (dt >= 250.0f) {
                static int spk = 0;
                if (spk++ < 50)
                    w64_log("[spike] f%lu dt=%.1fms pres=%.1fms sync=%u | gp=%u(%.1fms) cp=%u(%.1fms) susp=%u(%.1fms)",
                            n, dt, pr, sync, gp_n, gp_us / 1000.0, cp_n, cp_us / 1000.0, sp_n, sp_us / 1000.0);
            }
            dts[dti++] = dt;
            if (dti == 150) {
                std::sort(dts, dts + 150);
                if (stutter_on())
                    w64_log("[stutter] 150f sync=%u p50=%.1f p95=%.1f p99=%.1f max=%.1f ms | <20:%u 20-30:%u 30-45:%u 45-80:%u 80-150:%u >150:%u | gp=%u(%.0fms) cp=%u(%.0fms) susp=%u(%.0fms)",
                            sync, dts[75], dts[142], dts[148], dts[149], bkt[0], bkt[1], bkt[2], bkt[3], bkt[4], bkt[5],
                            w_gp_n, w_gp_us / 1000.0, w_cp_n, w_cp_us / 1000.0, w_sp_n, w_sp_us / 1000.0);
                if (spike_on() && w_dt_us) {
                    /* shares of window dt; io/remote/mf/pipe/susp may
                     * overlap cpu, so shares need not sum to 100 */
                    double inv = 100.0 / (double)w_dt_us;
                    double finv = w_frames ? 100.0 / (double)w_frames : 0.0;
                    w64_log("[spike-prof] 150f dt=%.0fms share%% cpu=%.1f(cpu_other=%.1f io=%.1f remote=%.1f mf=%.1f) pres=%.1f gate=%.1f pace=%.1f pipe=%.1f susp=%.1f | io=%u(%.1fMiB) remote=%u mf=%u | dom45 cpu:%u pres:%u gate:%u io:%u remote:%u mf:%u pipe:%u susp:%u | spikes=%u(hot=%u suppressed=%u) th_hot=%.0f%% pf=%.0f%% lowmem=%.0f%% th=%d",
                            w_dt_us / 1000.0, w_cpu_us * inv, w_cpu_other_us * inv,
                            w_cat_us[HP_SPIKE_IO] * inv, w_cat_us[HP_SPIKE_REMOTE] * inv,
                            w_cat_us[HP_SPIKE_MF] * inv, w_pres_us * inv, w_gate_us * inv,
                            w_pace_us * inv, (w_gp_us + w_cp_us) * inv, w_sp_us * inv,
                            w_cat_n[HP_SPIKE_IO], w_cat_bytes[HP_SPIKE_IO] / 1048576.0,
                            w_cat_n[HP_SPIKE_REMOTE], w_cat_n[HP_SPIKE_MF],
                            w_dom[0], w_dom[1], w_dom[2], w_dom[3], w_dom[4], w_dom[5],
                            w_dom[6], w_dom[7], w_spikes, w_spike_hot, w_suppressed,
                            w_hot * finv, w_pf * finv, w_lowmem * finv,
                            g_spk_th_status.load(std::memory_order_relaxed));
                }
                if (hp_sl_env_on() && w_dt_us && w_frames) {
                    w64_log("[superlog] frame win_frames=%u fps=%.1f min_ms=%.1f gt33=%u gt50=%u gt100=%u gt200=%u worst_f=%lu worst_ms=%.1f worst_dom=%s pres_max_ms=%.1f cpu_max_ms=%.1f gate_max_ms=%.1f",
                            w_frames, w_frames * 1000000.0 / (double)w_dt_us,
                            w_min_dt, w_gt33, w_gt50, w_gt100, w_gt200,
                            w_worst_f, w_worst_dt, dom_names[w_worst_dom],
                            w_pres_max_us / 1000.0, w_cpu_max_us / 1000.0,
                            w_gate_max_us / 1000.0);
                }
                if (drs_shadow_on() && w_dt_us && w_frames) {
                    static hp_drs_shadow_t drs;
                    static int drs_init = 0;
                    if (!drs_init) { hp_drs_shadow_init(&drs); drs_init = 1; }
                    int cap = effective_fps_cap();
                    uint64_t avg_dt_us = w_dt_us / w_frames;
                    int pres_pm = (int)(w_pres_us * 1000ull / w_dt_us);
                    int cpu_pm = (int)(w_cpu_us * 1000ull / w_dt_us);
                    int pace_pm = (int)(w_pace_us * 1000ull / w_dt_us);
                    int gate_pm = (int)(w_gate_us * 1000ull / w_dt_us);
                    int reason = hp_drs_shadow_feed(&drs, cap, avg_dt_us,
                                                    pres_pm, cpu_pm,
                                                    pace_pm, gate_pm);
                    w64_log("[drs-shadow] would_scale=%d%% step=%d/%d reason=%s changes=%u cap=%d avg_dt=%.1fms target=%.1fms share%% pres=%.1f cpu=%.1f pace=%.1f gate=%.1f (SHADOW ONLY: no resolution/swapchain change, HP_DRS_SHADOW=0 off)",
                            hp_drs_step_pct(drs.step), drs.step,
                            HP_DRS_STEP_COUNT - 1, hp_drs_reason_str(reason),
                            drs.changes, cap, avg_dt_us / 1000.0,
                            cap > 0 ? 1000.0 / cap : 0.0,
                            pres_pm / 10.0, cpu_pm / 10.0,
                            pace_pm / 10.0, gate_pm / 10.0);
                }
                dti = 0; std::memset(bkt, 0, sizeof bkt);
                w_gp_n = w_cp_n = w_sp_n = 0; w_gp_us = w_cp_us = w_sp_us = 0;
                w_dt_us = w_cpu_us = w_cpu_other_us = w_pres_us = w_gate_us = w_pace_us = 0;
                std::memset(w_cat_us, 0, sizeof w_cat_us);
                std::memset(w_cat_bytes, 0, sizeof w_cat_bytes);
                std::memset(w_cat_n, 0, sizeof w_cat_n);
                std::memset(w_dom, 0, sizeof w_dom);
                w_frames = w_hot = w_pf = w_lowmem = w_spikes = w_spike_hot = w_suppressed = 0;
                w_gt33 = w_gt50 = w_gt100 = w_gt200 = w_worst_dom = 0;
                w_min_dt = w_worst_dt = 0; w_worst_f = 0;
                w_pres_max_us = w_cpu_max_us = w_gate_max_us = 0;
            }
        }
        /* Wave10 item 7: gradual cold expiry of the trace cache, only
         * on a slow cadence and only with frame slack (dt EMA at or
         * below 90% of the target period). With HP_STUTTER=0 there is
         * no dt signal here and expiry simply never runs (fail-open;
         * both are diagnostics). Present/swapchain behaviour itself
         * is unchanged. */
        static uint32_t dt_ema_us = 0;
        if (prev_t) {
            uint32_t dt_us = (uint32_t)(pt1 - prev_t);
            dt_ema_us = dt_ema_us ? (dt_ema_us * 15u + dt_us) / 16u : dt_us;
        }
        /* pk gate: n no longer advances on failed presents, so
         * without it a run of failures at a sweep boundary would
         * re-sweep every call instead of once per interval. */
        if (prev_t && pk == HP_PRESENT_REAL && n % HP_W10_COLD_SWEEP_FRAMES == 0) {
            int cap = effective_fps_cap();
            uint32_t target_us = (cap >= 10 && cap <= 240)
                                     ? (uint32_t)(1000000 / cap) : 16667u;
            int slack = dt_ema_us * 10u <= target_us * 9u ? 1 : 0;
            hp_w10_cold_sweep(n, slack);
        }
        prev_t = pt1;
    }
    if (hr != S_OK && !(flags & DXGI_PRESENT_TEST)) {
        if (bad++ < 20) w64_log("[dxgi] Present #%lu (sync %u flags %#x) -> %#x", n, sync, flags, unsigned(hr));
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(self)->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&sc2))) && sc2) {
            HANDLE h = sc2->GetFrameLatencyWaitableObject();
            if (h) w64_sem_release(reinterpret_cast<uint64_t>(h));
            sc2->Release();
        }
    }
    /* pk gate on both: n stands still on ignored calls, so an
     * ungated milestone/period check would re-fire (and reset the
     * fps window) on every probe/failure at the boundary. The two
     * line formats are parsed by LogSummary.java: keep them exact.
     * The ignored-totals line avoids " presents" and a trailing
     * " fps" so it cannot be mistaken for either parsed line. */
    if (pk == HP_PRESENT_REAL && (n == 1 || n == 100 || n == 1000))
        w64_log("[dxgi] %lu presents", n);
    static struct timespec t0;
    if (pk == HP_PRESENT_REAL && n % 300 == 1) {
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        if (n > 1) {
            w64_log("[dxgi] %.1f fps", 300.0 / ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9));
            if (s_pc.test || s_pc.occluded || s_pc.failed)
                w64_log("[dxgi] ignored present calls (not counted): test=%lu occluded=%lu failed=%lu",
                        s_pc.test, s_pc.occluded, s_pc.failed);
        }
        t0 = t;
    }
    return hr;
}

#ifdef HP_DXVK_PLUGIN
static void hp_plugin_bind_host(const hp_host_api_t* host) {
    if (!host) return;
    g_host = *host;
    if (host->userdir) {
        std::snprintf(w64_userdir, sizeof w64_userdir, "%s", host->userdir);
    }
    if (host->vk_gipa) {
        dxvkAndroidSetInstanceProcAddr(host->vk_gipa);
    }
}
static void hp_plugin_save_pipeline_cache(void) {
    if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
}
static const hp_dxvk_backend_t g_hp_backend = {
#if defined(HP_DXVK_VER_PAN)
    "1.10 Mali",
#elif defined(HP_DXVK_VER_155)
    "1.5.5",
#elif defined(HP_DXVK_VER_172)
    "1.7.2",
#elif defined(HP_DXVK_VER_173)
    "1.7.3",
#elif defined(HP_DXVK_VER_311)
    "3.1.1",
#elif defined(HP_DXVK_VER_270)
    "2.7.0",
#elif defined(HP_DXVK_VER_262)
    "2.6.2",
#elif defined(HP_DXVK_VER_271)
    "2.7.1",
#elif defined(HP_DXVK_VER_310)
    "3.1.0",
#elif defined(HP_DXVK_VER_320)
    "3.2.0",
#elif defined(HP_DXVK_VER_321)
    "3.2.1",
#elif defined(HP_DXVK_VER_1103)
    "1.10.3-async",
#elif defined(HP_DXVK_VER_269)
    "2.6.9-gplall",
#else
    "1.9.2",
#endif
    hp_plugin_bind_host,
    hp_wsi_set_window,
    hp_wsi_has_window,
    hp_wsi_set_screen,
    hp_wsi_set_hz,
    hp_wsi_pause,
    hp_plugin_save_pipeline_cache,
    hp_present_count,
    hp_native_classify,
    hp_native_desc_call,
    hp_native_trace,
    hp_native_present,
    hp_d3d11_create_device,
    hp_dxgi_create_factory,
    reinterpret_cast<void*>(&hp_native_present),
    hp_spike_add,
    hp_spike_set_thermal,
    hp_spike_set_memory,
    hp_spike_set_prefetch,
    hp_stutter_add_susp,
    hp_frame_median_ms10,
    hp_reslog_totals,
};
extern "C" __attribute__((visibility("default"))) const hp_dxvk_backend_t* hp_dxvk_get_backend(void) {
    return &g_hp_backend;
}
#endif
