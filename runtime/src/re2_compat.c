/*
 * re2_compat.c - RE Engine (2019) (RE Engine, Win64) compatibility exports:
 *   - CONCRT140.dll _Concurrent_queue_base_v4 (ABI-exact vtable callbacks)
 *   - amd_ags_x64.dll (clean non-AMD fallback to standard D3D11)
 *   - SETUPAPI.dll / HID.DLL / D3DKMT* / IMM32 / WINHTTP / CRYPT32 / MFPlat / MFReadWrite
 *   - Missing UCRT (__stdio_common_vsscanf, towupper) & KERNEL32/USER32 helpers
 */
#define _GNU_SOURCE
#include "w64.h"
#include "hp_spike_prof.h"
#include "hp_wave3.h"
#include "hp_wave8.h" /* wave8 item 7: MF buffer release decision */
#include "hp_mf_capture.h" /* ASF/WMV cutscene capture helpers (pure) */
#include <malloc.h>
/* bionic (Scudo) neither declares nor exports malloc_trim: declaring
 * it fixed the compile (run 49867476260) but the link then failed
 * with "undefined symbol: malloc_trim" (run 49869762897). Weak
 * reference: resolves where the libc provides it (glibc host),
 * NULL on Android, where the trim is skipped -- freeing the frame
 * above is the release that matters. */
__attribute__((weak)) extern int malloc_trim(size_t pad);
#include <time.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wctype.h>
#ifdef __ANDROID__
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#endif

extern void w64_shutdown(int code);

/* ---- CONCRT140.dll: Concurrency::details::_Concurrent_queue_base_v4 ---- */
typedef struct cq_node {
    struct cq_node *next;
    uint64_t _pad;
    uint8_t page[16]; /* 16-byte _Page header followed by item_size bytes */
} cq_node_t;

typedef struct {
    pthread_mutex_t mu;
    cq_node_t *head;
    cq_node_t *tail;
    size_t item_size;
} cq_rep_t;

static cq_rep_t *cq_get_rep(uint64_t self)
{
    return (cq_rep_t *)(uintptr_t)rd64(self + 0x08);
}

static void concrt_cq_ctor_(CPU *c)
{
    uint64_t self = A(0);
    size_t item_size = (size_t)A(1);
    cq_rep_t *rep = (cq_rep_t *)calloc(1, sizeof(*rep));
    pthread_mutex_init(&rep->mu, NULL);
    rep->item_size = item_size ? item_size : 16;
    wr64(self + 0x08, (uint64_t)(uintptr_t)rep);
    wr64(self + 0x10, (uint64_t)rep->item_size);
    wr64(self + 0x18, 1); /* _M_items_per_page = 1 */
    RET(self);
}

static void concrt_cq_clear_impl(CPU *c, uint64_t self)
{
    cq_rep_t *rep = cq_get_rep(self);
    if (!rep) return;
    for (;;) {
        pthread_mutex_lock(&rep->mu);
        cq_node_t *n = rep->head;
        if (n) {
            rep->head = n->next;
            if (!rep->head) rep->tail = NULL;
        }
        pthread_mutex_unlock(&rep->mu);
        if (!n) break;
        uint64_t vt = rd64(self);
        uint64_t assign_destroy = vt ? rd64(vt + 16) : 0;
        if (assign_destroy)
            w64_call(c, assign_destroy, 4, self, 0, (uint64_t)(uintptr_t)n->page, 0);
        free(n);
    }
}

static void concrt_cq_finish_clear_(CPU *c)
{
    concrt_cq_clear_impl(c, A(0));
    RETV();
}

static void concrt_cq_dtor_(CPU *c)
{
    uint64_t self = A(0);
    cq_rep_t *rep = cq_get_rep(self);
    if (rep) {
        concrt_cq_clear_impl(c, self);
        pthread_mutex_destroy(&rep->mu);
        free(rep);
        wr64(self + 0x08, 0);
    }
    RETV();
}

static void concrt_cq_push_(CPU *c)
{
    uint64_t self = A(0), src = A(1);
    cq_rep_t *rep = cq_get_rep(self);
    if (!rep) RETV();
    cq_node_t *n = (cq_node_t *)calloc(1, sizeof(cq_node_t) + rep->item_size + 16);
    uint64_t vt = rd64(self);
    uint64_t copy_fn = vt ? rd64(vt + 8) : 0; /* vtable[1] = _Copy_item */
    if (copy_fn)
        w64_call(c, copy_fn, 4, self, (uint64_t)(uintptr_t)n->page, 0, src);
    else if (src)
        memcpy(n->page + 16, (const void *)(uintptr_t)src, rep->item_size);
    pthread_mutex_lock(&rep->mu);
    if (rep->tail) rep->tail->next = n;
    else rep->head = n;
    rep->tail = n;
    pthread_mutex_unlock(&rep->mu);
    RETV();
}

static void concrt_cq_pop_(CPU *c)
{
    uint64_t self = A(0), dst = A(1);
    cq_rep_t *rep = cq_get_rep(self);
    if (!rep) RET(0);
    pthread_mutex_lock(&rep->mu);
    cq_node_t *n = rep->head;
    if (n) {
        rep->head = n->next;
        if (!rep->head) rep->tail = NULL;
    }
    pthread_mutex_unlock(&rep->mu);
    if (!n) RET(0);
    uint64_t vt = rd64(self);
    uint64_t assign_destroy = vt ? rd64(vt + 16) : 0; /* vtable[2] = _Assign_and_destroy_item */
    if (assign_destroy)
        w64_call(c, assign_destroy, 4, self, dst, (uint64_t)(uintptr_t)n->page, 0);
    else if (dst)
        memcpy((void *)(uintptr_t)dst, n->page + 16, rep->item_size);
    free(n);
    RET(1);
}

static void concrt_cq_empty_(CPU *c)
{
    uint64_t self = A(0);
    cq_rep_t *rep = cq_get_rep(self);
    if (!rep) RET(1);
    pthread_mutex_lock(&rep->mu);
    int empty = (rep->head == NULL);
    pthread_mutex_unlock(&rep->mu);
    RET(empty ? 1 : 0);
}

static void concrt_cq_throw_(CPU *c)
{
    w64_log("[concrt140] _Internal_throw_exception called");
    RETV();
}

/* ---- UCRT: __stdio_common_vsscanf / __stdio_common_vswscanf / towupper ---- */
static void crt_vsscanf_(CPU *c)
{
    /* int __stdio_common_vsscanf(uint64_t opts, const char *buf, size_t buflen,
     *                            const char *fmt, _locale_t loc, va_list ap) */
    const char *buf = AS(1);
    size_t buflen = (size_t)A(2);
    const char *fmt = AS(3);
    const uint64_t *ap = (const uint64_t *)AP(5);
    if (!buf || !fmt) RET(-1);
    char stack_tmp[1024];
    char *sbuf = stack_tmp;
    if (buflen != (size_t)-1 && buflen < sizeof(stack_tmp) - 1) {
        size_t n = strnlen(buf, buflen);
        memcpy(stack_tmp, buf, n);
        stack_tmp[n] = 0;
    } else if (buflen == (size_t)-1) {
        sbuf = (char *)buf;
    } else {
        size_t n = strnlen(buf, buflen);
        sbuf = (char *)malloc(n + 1);
        memcpy(sbuf, buf, n);
        sbuf[n] = 0;
    }
    /* Pass up to 16 pointer arguments from Win64 va_list (each slot is 8-byte pointer). */
    void *p[16] = {0};
    if (ap) {
        int nspec = 0;
        for (const char *q = fmt; *q && nspec < 16; q++) {
            if (*q == '%') {
                q++;
                if (*q == '%' || *q == 0) continue;
                if (*q == '*') continue;
                p[nspec] = (void *)(uintptr_t)ap[nspec];
                nspec++;
            }
        }
    }
    int r = sscanf(sbuf, fmt,
                   p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                   p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
    if (sbuf != stack_tmp && sbuf != buf) free(sbuf);
    RET((uint32_t)r);
}

static void crt_vswscanf_(CPU *c)
{
    const uint16_t *wbuf = AW(1);
    const uint16_t *wfmt = AW(3);
    const uint64_t *ap = (const uint64_t *)AP(5);
    if (!wbuf || !wfmt) RET(-1);
    char *buf = w16_to_utf8(wbuf, -1);
    char *fmt = w16_to_utf8(wfmt, -1);
    void *p[16] = {0};
    if (ap && fmt) {
        int nspec = 0;
        for (const char *q = fmt; *q && nspec < 16; q++) {
            if (*q == '%') {
                q++;
                if (*q == '%' || *q == 0) continue;
                if (*q == '*') continue;
                p[nspec] = (void *)(uintptr_t)ap[nspec];
                nspec++;
            }
        }
    }
    int r = (buf && fmt) ? sscanf(buf, fmt,
                   p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                   p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]) : -1;
    free(buf);
    free(fmt);
    RET((uint32_t)r);
}

static void crt_towupper_(CPU *c)
{
    uint16_t ch = (uint16_t)A(0);
    if (ch >= 'a' && ch <= 'z') RET(ch - 32);
    RET((uint16_t)towupper(ch));
}

static void crt_wcslwr_(CPU *c)
{
    uint16_t *s = (uint16_t *)AP(0);
    if (s) {
        for (uint16_t *p = s; *p; p++) {
            if (*p >= 'A' && *p <= 'Z') *p += 32;
            else if (*p >= 128) *p = (uint16_t)towlower(*p);
        }
    }
    RET(A(0));
}

static void crt_wcsupr_(CPU *c)
{
    uint16_t *s = (uint16_t *)AP(0);
    if (s) {
        for (uint16_t *p = s; *p; p++) {
            if (*p >= 'a' && *p <= 'z') *p -= 32;
            else if (*p >= 128) *p = (uint16_t)towupper(*p);
        }
    }
    RET(A(0));
}

static void crt_wcsncat_s_(CPU *c)
{
    /* errno_t wcsncat_s(wchar_t *dst, size_t dstsz, const wchar_t *src, size_t count) */
    uint16_t *dst = (uint16_t *)AP(0);
    size_t dstsz = (size_t)A(1);
    const uint16_t *src = AW(2);
    size_t count = (size_t)A(3);
    if (!dst || !dstsz) RET(22); /* EINVAL */
    size_t dlen = 0;
    while (dlen < dstsz && dst[dlen]) dlen++;
    if (dlen >= dstsz) { dst[0] = 0; RET(22); }
    if (src) {
        size_t i = 0;
        while (src[i] && i < count && dlen + i + 1 < dstsz) {
            dst[dlen + i] = src[i];
            i++;
        }
        dst[dlen + i] = 0;
    }
    RET(0);
}

static void crt_ldiv_(CPU *c)
{
    int32_t num = AI(0), den = AI(1);
    int32_t q = den ? (num / den) : 0;
    int32_t r = den ? (num % den) : 0;
    RET((uint64_t)(uint32_t)q | ((uint64_t)(uint32_t)r << 32));
}

static void m_exp2f_(CPU *c) { RETF(exp2f(AF(0))); }
static void m_log2f_(CPU *c) { RETF(log2f(AF(0))); }
static void m_log2l_(CPU *c) { RETD(log2(AD(0))); }
static void m_cbrtf_(CPU *c) { RETF(cbrtf(AF(0))); }
static void m_copysignf_(CPU *c) { RETF(copysignf(AF(0), AF(1))); }
static void m_hypotf_(CPU *c) { RETF(hypotf(AF(0), AF(1))); }
static void m_ceilf_(CPU *c) { RETF(ceilf(AF(0))); }
static void m_sinhf_(CPU *c) { RETF(sinhf(AF(0))); }
static void m_coshf_(CPU *c) { RETF(coshf(AF(0))); }
static void m_tanhf_(CPU *c) { RETF(tanhf(AF(0))); }
static void m_sinh_(CPU *c) { RETD(sinh(AD(0))); }
static void m_cosh_(CPU *c) { RETD(cosh(AD(0))); }
static void m_tanh_(CPU *c) { RETD(tanh(AD(0))); }
static void m_dsign_(CPU *c) { RET(signbit(AD(0)) ? 1 : 0); }
static void m_dtest_(CPU *c)
{
    double v = A(0) ? *(const double *)AP(0) : 0.0;
    int cls = fpclassify(v);
    RET(cls == FP_NAN ? 2 : cls == FP_INFINITE ? 1 : cls == FP_ZERO ? 0 : cls == FP_SUBNORMAL ? -2 : -1);
}
static void m_fpclass_(CPU *c)
{
    double v = AD(0);
    if (isnan(v)) RET(0x0002);
    if (isinf(v)) RET(signbit(v) ? 0x0004 : 0x0200);
    if (v == 0.0) RET(signbit(v) ? 0x0020 : 0x0040);
    RET(signbit(v) ? 0x0008 : 0x0100);
}

static void crt_wcsncat_(CPU *c)
{
    uint16_t *dst = (uint16_t *)AP(0);
    const uint16_t *src = AW(1);
    size_t count = (size_t)A(2);
    if (dst && src) {
        size_t dl = 0; while (dst[dl]) dl++;
        size_t i = 0;
        while (i < count && src[i]) { dst[dl + i] = src[i]; i++; }
        dst[dl + i] = 0;
    }
    RET(A(0));
}
static void crt_itow_s_(CPU *c)
{
    int32_t val = AI(0);
    uint16_t *buf = (uint16_t *)AP(1);
    size_t cap = (size_t)A(2);
    int32_t radix = AI(3);
    if (!buf || cap == 0 || radix < 2 || radix > 36) RET(22); /* EINVAL */
    char tmp[40];
    if (radix == 10) snprintf(tmp, sizeof tmp, "%d", val);
    else if (radix == 16) snprintf(tmp, sizeof tmp, "%x", (uint32_t)val);
    else {
        uint32_t u = (uint32_t)val;
        int n = 0;
        do {
            uint32_t d = u % (uint32_t)radix;
            tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + (d - 10));
            u /= (uint32_t)radix;
        } while (u && n < 38);
        for (int i = 0; i < n / 2; i++) { char t = tmp[i]; tmp[i] = tmp[n - 1 - i]; tmp[n - 1 - i] = t; }
        tmp[n] = 0;
    }
    size_t len = strlen(tmp);
    if (len + 1 > cap) { buf[0] = 0; RET(34); /* ERANGE */ }
    for (size_t i = 0; i <= len; i++) buf[i] = (uint16_t)(unsigned char)tmp[i];
    RET(0);
}

/* ---- KERNEL32 additions ---- */
static void k32_SetProcessAffinityMask_(CPU *c) { RET(1); }
static void k32_FileTimeToLocalFileTime_(CPU *c)
{
    if (A(0) && A(1)) wr64(A(1), rd64(A(0)));
    RET(1);
}
static void k32_GetUserDefaultLangID_(CPU *c) { RET(0x0409); /* en-US */ }
static void xinput_GetKeystroke_(CPU *c) { RET(0x000010D2u); /* ERROR_EMPTY */ }
static void iphlp_NotifyAddrChange_(CPU *c) { RET(997); /* ERROR_IO_PENDING */ }
static void k32_GetLargePageMinimum_(CPU *c) { RET(0); }
static void k32_ProcessIdToSessionId_(CPU *c) { if (A(1)) wr32(A(1), 1); RET(1); }
static void k32_CreateToolhelp32Snapshot_(CPU *c) { RET(0xFFFFFFFFFFFFFFFFull); }
static void k32_Module32FirstW_(CPU *c) { RET(0); }
static void k32_Module32NextW_(CPU *c) { RET(0); }
static void k32_K32EnumProcessModules_(CPU *c) { if (A(3)) wr32(A(3), 0); RET(1); }
static void k32_K32GetModuleFileNameExA_(CPU *c)
{
    static const char *p = "C:\\Game\\re7.exe";
    uint32_t sz = AU(3);
    if (A(2) && sz > 0) {
        size_t n = strlen(p);
        if (n >= sz) n = sz - 1;
        memcpy(AP(2), p, n); ((char *)AP(2))[n] = 0;
        RET((uint32_t)n);
    }
    RET(0);
}
static void k32_ReadDirectoryChangesW_(CPU *c) { w64_set_last_error(50 /* ERROR_NOT_SUPPORTED */); RET(0); }
static void k32_QueueUserAPC_(CPU *c) { RET(1); }
static void k32_GlobalMemoryStatus_(CPU *c)
{
    uint64_t p = A(0);
    if (p) {
        long pages = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
        uint64_t total = (pages > 0 && ps > 0) ? (uint64_t)pages * (uint64_t)ps : (8ull << 30);
        uint64_t avail = (total * 3ull) / 4ull;
        wr32(p + 0x00, 56u);           /* dwLength (Win64 MEMORYSTATUS) */
        wr32(p + 0x04, 25u);           /* dwMemoryLoad */
        wr64(p + 0x08, total);         /* dwTotalPhys */
        wr64(p + 0x10, avail);         /* dwAvailPhys */
        wr64(p + 0x18, total * 2ull);  /* dwTotalPageFile */
        wr64(p + 0x20, avail * 2ull);  /* dwAvailPageFile */
        wr64(p + 0x28, 128ull << 30);  /* dwTotalVirtual */
        wr64(p + 0x30, 120ull << 30);  /* dwAvailVirtual */
    }
    RETV();
}
static void crt_strtoi64_l_(CPU *c)
{
    const char *s = (const char *)AP(0);
    char *end = NULL;
    int64_t r = s ? (int64_t)strtoll(s, &end, AI(2)) : 0;
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)(end ? end : s));
    RET((uint64_t)r);
}
static void crt_strtoui64_l_(CPU *c)
{
    const char *s = (const char *)AP(0);
    char *end = NULL;
    uint64_t r = s ? (uint64_t)strtoull(s, &end, AI(2)) : 0;
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)(end ? end : s));
    RET(r);
}
static void crt_strtod_l_(CPU *c)
{
    const char *s = (const char *)AP(0);
    char *end = NULL;
    double r = s ? strtod(s, &end) : 0.0;
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)(end ? end : s));
    RETD(r);
}
static void crt_clock_(CPU *c)
{
    static uint64_t t0;
    uint64_t n = w64_now_ns();
    if (!t0) t0 = n;
    RET((uint32_t)((n - t0) / 1000000ull)); /* Win32 CLOCKS_PER_SEC = 1000 */
}
static void crt_create_locale_(CPU *c)
{
    static uint64_t dummy_loc[8];
    RET((uint64_t)(uintptr_t)dummy_loc);
}
static void k32_WriteProcessMemory_(CPU *c)
{
    uint64_t dst = A(1), src = A(2), sz = A(3), out = A(4);
    if (dst && src && sz) memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, (size_t)sz);
    if (out) wr64(out, sz);
    RET(1);
}
static void k32_FatalAppExitW_(CPU *c)
{
    char *msg = A(1) ? w16_to_utf8(AW(1), -1) : NULL;
    w64_log("[re2] FatalAppExitW: %s", msg ? msg : "");
    free(msg);
    w64_shutdown(1);
}

/* ---- SETUPAPI.dll / HID.DLL (clean empty device list) ---- */
static void ret_zero_(CPU *c) { RET(0); }
static void ret_one_(CPU *c) { RET(1); }
static void ret_enotimpl_(CPU *c) { RET(0x80004001u); } /* E_NOTIMPL */
static void ret_nt_notimpl_(CPU *c) { RET(0xC0000002u); } /* STATUS_NOT_IMPLEMENTED */
static void hid_GetHidGuid_(CPU *c)
{
    /* {4D1E55B2-F16F-11CF-88CB-001111000030} */
    static const uint8_t guid[16] = {
        0xb2,0x55,0x1e,0x4d, 0x6f,0xf1, 0xcf,0x11, 0x88,0xcb, 0x00,0x11,0x11,0x00,0x00,0x30
    };
    if (A(0)) memcpy(AP(0), guid, 16);
    RETV();
}

/* ---- amd_ags_x64.dll (report no AMD driver so RE Engine uses standard D3D11) ---- */
static void ags_Initialize_(CPU *c) { RET(4); /* AGS_NO_AMD_DRIVER_INSTALLED */ }
static void ags_DeInitialize_(CPU *c) { RET(0); }
static void ags_Fail_(CPU *c) { RET(1); }

/* ---- USER32 display config / raw input helpers ---- */
static void u32_GetDisplayConfigBufferSizes_(CPU *c) { RET(50); /* ERROR_NOT_SUPPORTED */ }
static void u32_QueryDisplayConfig_(CPU *c) { RET(50); }
static void u32_DisplayConfigGetDeviceInfo_(CPU *c) { RET(50); }
static void u32_GetRegisteredRawInputDevices_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(0); }
static void u32_SetRect_(CPU *c)
{
    if (A(0)) {
        wr32(A(0) + 0, AU(1)); wr32(A(0) + 4, AU(2));
        wr32(A(0) + 8, AU(3)); wr32(A(0) + 12, AU(4));
    }
    RET(1);
}
static void u32_AdjustWindowRect_(CPU *c) { RET(1); }
static void u32_IsWindowEnabled_(CPU *c) { RET(1); }
static void u32_SetActiveWindow_(CPU *c) { RET(A(0)); }
static void u32_GetWindow_(CPU *c) { RET(0); }
static void u32_CallWindowProcW_(CPU *c) { RET(0); }
static void u32_SendInput_(CPU *c) { RET(AU(0)); }

/* ---- MFPlat / MFReadWrite clean-room COM shim (IMFAttributes, IMFMediaType, IMFByteStream, IMFSourceReader, IMFDXGIDeviceManager) ---- */
typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } mf_guid_t;
static const mf_guid_t MF_MT_MAJOR_TYPE_         = { 0x48eba18e, 0xf8c9, 0x4687, { 0xbf,0x11,0x0a,0x74,0xc9,0xf9,0x6a,0x8f } };
static const mf_guid_t MF_MT_SUBTYPE_            = { 0xf7e34c9a, 0x42e8, 0x4714, { 0xb7,0x4b,0xcb,0x29,0xd7,0x2c,0x35,0xe5 } };
static const mf_guid_t MF_MT_FRAME_SIZE_         = { 0x1652c33d, 0xd6b2, 0x4012, { 0xb8,0x34,0x72,0x03,0x08,0x49,0xa3,0x7d } };
static const mf_guid_t MF_MT_FRAME_RATE_         = { 0xc459a2e8, 0x3d2c, 0x4e44, { 0xb1,0x32,0xfe,0xe5,0x15,0x6c,0x7b,0xb0 } };
static const mf_guid_t MF_MT_PIXEL_ASPECT_RATIO_ = { 0xc6376a1e, 0x8d0a, 0x4027, { 0xbe,0x45,0x6d,0x9a,0x0a,0xd3,0x9b,0xb6 } };
static const mf_guid_t MF_MT_DEFAULT_STRIDE_     = { 0x644b4e48, 0x1e02, 0x4516, { 0xb0,0xeb,0xc0,0x1c,0xa9,0xd4,0x9a,0xc6 } };
static const mf_guid_t MF_MT_AUDIO_CHANNELS_     = { 0x37e48bf5, 0x645e, 0x4c5b, { 0x89,0xde,0xad,0xa9,0xe2,0x9b,0x69,0x6a } };
static const mf_guid_t MF_MT_AUDIO_RATE_         = { 0x5faeeae7, 0x0290, 0x4c31, { 0x9e,0x8a,0xc5,0x34,0xf6,0x8d,0x9d,0xba } };
static const mf_guid_t MF_MT_AUDIO_BITS_         = { 0xf2deb57f, 0x40fa, 0x4764, { 0xaa,0x33,0xed,0x4f,0x2d,0x1f,0xf6,0x69 } };
static const mf_guid_t MFMediaType_Video_        = { 0x73646976, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };
static const mf_guid_t MFMediaType_Audio_        = { 0x73647561, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };
static const mf_guid_t MFVideoFormat_NV12_       = { 0x3231564e, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };
static const mf_guid_t MFAudioFormat_PCM_        = { 0x00000001, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };

typedef struct {
    mf_guid_t key;
    int kind; /* 1=u32, 2=u64, 3=guid, 4=ptr, 5=dbl */
    uint64_t val;
    mf_guid_t gval;
} mf_attr_kv_t;

typedef struct {
    int32_t refs;
    uint32_t len;
    uint32_t cap;             /* wave3: allocated data capacity (pool) */
    uint8_t data[];
} mf_frame_buf_t;

typedef struct {
#ifdef __ANDROID__
    int fd;
    AMediaExtractor *ex;
    AMediaCodec *codec;
    int32_t stride;
    int32_t slice_h;
    int32_t color_fmt;
    int32_t crop_l, crop_t, crop_r, crop_b;
    int input_eos;
    int output_eos;
#endif
    uint32_t w, h;
    uint32_t fps_num, fps_den;
    uint64_t duration_100ns;
    uint32_t frames_decoded;
    pthread_mutex_t mu;
} mf_vid_t;

typedef struct {
    uint64_t vtbl;
    int32_t refs;
    int kind; /* 0=attr/mediatype, 1=bytestream, 2=sourcereader, 3=dxgimgr, 4=sample, 5=mediabuffer */
    int nkv;
    mf_attr_kv_t kv[32];
    uint8_t wfx[24]; /* WAVEFORMATEX for IMFAudioMediaType::GetAudioFormat */
    uint32_t frame_idx;
    uint32_t total_delivered;
    int is_audio;
    int audio_disabled;
    int first_logged;
    int eos_logged;
    uint64_t guest_istream;
    mf_vid_t *vid;
    mf_frame_buf_t *fbuf;
    int black_ref; /* wave8: counted in g_mf_black_users (may Lock the shared black frame) */
    uint64_t sample_time_100ns;
    uint64_t sample_dur_100ns;
} mf_obj_t;

static const mf_guid_t IID_IMF2DBuffer_   = { 0x7dc9d5f9, 0x9ed9, 0x44ec, { 0x9b,0xbf,0x06,0x00,0xbb,0x58,0x9f,0xbb } };
static const mf_guid_t IID_IMFDXGIBuffer_ = { 0xe7174cfa, 0x1c9e, 0x48b1, { 0x88,0x66,0x62,0x62,0x26,0xbf,0xc2,0x58 } };

/* ---- wave3 items 6/7: MF activity signal + frame-buffer pool ----
 * Activity: timestamp of the last reader open / decoded frame.
 * hp_mf_video_active() is the real cutscene signal item 6 uses;
 * it expires 3 s after the last frame, so a destroyed reader can
 * never leave containment stuck on.
 * Pool: repack used to malloc(sizeof+nv12_len) per decoded frame
 * (up to ~3 MiB at 1080p, 30x/s) and free it on release. Released
 * buffers are now retained under the hp_wave3.h caps and reused
 * when capacity fits; pool empty/oversized = malloc/free, the old
 * path. Kill-switch HP_MF_FBUF_POOL=0. Item 7 sheds the pool whole
 * under memory pressure (hp_mf_pool_shed). Thread-safe: one mutex,
 * held only for list surgery, never during decode/copy. */
static volatile uint64_t g_mf_last_active_ms;
static uint64_t mf_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}
static void mf_note_active(void)
{
    __atomic_store_n(&g_mf_last_active_ms, mf_now_ms(), __ATOMIC_RELAXED);
}
int hp_mf_video_active(void)
{
    uint64_t last = __atomic_load_n(&g_mf_last_active_ms, __ATOMIC_RELAXED);
    return last != 0 && mf_now_ms() - last < 3000ull;
}

static pthread_mutex_t g_mf_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static mf_frame_buf_t *g_mf_pool[HP_MF_POOL_MAX_BUFS];
static uint32_t g_mf_pool_n, g_mf_pool_bytes;
static unsigned long g_mf_pool_hits, g_mf_pool_miss, g_mf_pool_recycled, g_mf_pool_dropped;
static int mf_pool_enabled(void)
{
    static int en = -1;
    if (en < 0) { const char *e = getenv("HP_MF_FBUF_POOL"); en = !(e && atoi(e) == 0); }
    return en;
}
static mf_frame_buf_t *mf_fbuf_alloc(uint32_t len)
{
    if (mf_pool_enabled()) {
        pthread_mutex_lock(&g_mf_pool_mu);
        for (uint32_t i = 0; i < g_mf_pool_n; i++) {
            if (g_mf_pool[i]->cap >= len) {
                mf_frame_buf_t *fb = g_mf_pool[i];
                g_mf_pool[i] = g_mf_pool[--g_mf_pool_n];
                g_mf_pool_bytes -= fb->cap;
                g_mf_pool_hits++;
                pthread_mutex_unlock(&g_mf_pool_mu);
                fb->refs = 1;
                fb->len = len;
                return fb;
            }
        }
        g_mf_pool_miss++;
        pthread_mutex_unlock(&g_mf_pool_mu);
    }
    mf_frame_buf_t *fb = (mf_frame_buf_t *)malloc(sizeof(*fb) + len);
    if (fb) { fb->refs = 1; fb->len = len; fb->cap = len; }
    return fb;
}
static void mf_fbuf_release(mf_frame_buf_t *fb)
{
    if (!fb || __atomic_sub_fetch(&fb->refs, 1, __ATOMIC_ACQ_REL) > 0)
        return;
    if (mf_pool_enabled()) {
        pthread_mutex_lock(&g_mf_pool_mu);
        if (hp_mf_pool_decide(g_mf_pool_n, g_mf_pool_bytes, fb->cap) == HP_POOL_RETAIN) {
            g_mf_pool[g_mf_pool_n++] = fb;
            g_mf_pool_bytes += fb->cap;
            g_mf_pool_recycled++;
            fb = NULL;
        } else {
            g_mf_pool_dropped++;
        }
        pthread_mutex_unlock(&g_mf_pool_mu);
    }
    free(fb);   /* NULL when retained */
}
/* Wave3 item 7 step 2: free every retained frame buffer. */
unsigned long hp_mf_pool_shed(void)
{
    unsigned long freed = 0;
    pthread_mutex_lock(&g_mf_pool_mu);
    for (uint32_t i = 0; i < g_mf_pool_n; i++) {
        freed += g_mf_pool[i]->cap;
        free(g_mf_pool[i]);
        g_mf_pool[i] = NULL;
    }
    g_mf_pool_n = 0;
    g_mf_pool_bytes = 0;
    pthread_mutex_unlock(&g_mf_pool_mu);
    if (freed)
        w64_log("[wave3] mf fbuf pool shed: %lu bytes (hits %lu miss %lu recycled %lu dropped %lu)",
                freed, g_mf_pool_hits, g_mf_pool_miss, g_mf_pool_recycled, g_mf_pool_dropped);
    return freed;
}

static void mf_vid_destroy(mf_vid_t *v)
{
    if (!v) return;
#ifdef __ANDROID__
    if (v->codec) {
        AMediaCodec_stop(v->codec);
        AMediaCodec_delete(v->codec);
        v->codec = NULL;
    }
    if (v->ex) {
        AMediaExtractor_delete(v->ex);
        v->ex = NULL;
    }
    if (v->fd >= 0) {
        close(v->fd);
        v->fd = -1;
    }
#endif
    pthread_mutex_destroy(&v->mu);
    free(v);
}

#ifdef __ANDROID__
static void mf_vid_update_format(mf_vid_t *v, AMediaFormat *ofmt)
{
    if (!v || !ofmt) return;
    int32_t ow = (int32_t)v->w, oh = (int32_t)v->h;
    AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_WIDTH, &ow);
    AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_HEIGHT, &oh);
    if (!AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_STRIDE, &v->stride) || v->stride <= 0)
        v->stride = ow;
    if (!AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &v->slice_h) || v->slice_h <= 0)
        v->slice_h = oh;
    AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &v->color_fmt);
    int32_t cl = 0, ct = 0, cr = ow - 1, cb = oh - 1;
    if (!AMediaFormat_getRect(ofmt, "crop", &cl, &ct, &cr, &cb)) {
        AMediaFormat_getInt32(ofmt, "crop-left", &cl);
        AMediaFormat_getInt32(ofmt, "crop-top", &ct);
        AMediaFormat_getInt32(ofmt, "crop-right", &cr);
        AMediaFormat_getInt32(ofmt, "crop-bottom", &cb);
    }
    if (cl < 0) cl = 0;
    if (ct < 0) ct = 0;
    if (cr < cl || cr >= v->stride) cr = ow - 1;
    if (cb < ct || cb >= v->slice_h) cb = oh - 1;
    v->crop_l = cl; v->crop_t = ct; v->crop_r = cr; v->crop_b = cb;
    w64_log("[mf-codec] output format: %dx%d stride=%d slice=%d color=%#x crop=(%d,%d,%d,%d)",
            ow, oh, v->stride, v->slice_h, v->color_fmt, cl, ct, cr, cb);
}

static mf_vid_t *mf_vid_open_fd(int fd, uint64_t total_bytes, void *reader_ptr)
{
    AMediaExtractor *ex = AMediaExtractor_new();
    if (!ex) return NULL;
    media_status_t st = AMediaExtractor_setDataSourceFd(ex, fd, 0, (off64_t)total_bytes);
    if (st != AMEDIA_OK) {
        w64_log("[mf-codec] reader %p setDataSourceFd failed (%d, %llu bytes)",
                reader_ptr, (int)st, (unsigned long long)total_bytes);
        AMediaExtractor_delete(ex);
        return NULL;
    }
    size_t ntracks = AMediaExtractor_getTrackCount(ex);
    int vtrack = -1;
    AMediaFormat *vfmt = NULL;
    const char *vmime = NULL;
    for (size_t i = 0; i < ntracks; i++) {
        AMediaFormat *fmt = AMediaExtractor_getTrackFormat(ex, i);
        if (!fmt) continue;
        const char *mime = NULL;
        if (AMediaFormat_getString(fmt, AMEDIAFORMAT_KEY_MIME, &mime) && mime && strncmp(mime, "video/", 6) == 0) {
            vtrack = (int)i;
            vfmt = fmt;
            vmime = mime;
            break;
        }
        AMediaFormat_delete(fmt);
    }
    if (vtrack < 0 || !vfmt) {
        w64_log("[mf-codec] reader %p no video track found (%zu tracks)", reader_ptr, ntracks);
        AMediaExtractor_delete(ex);
        return NULL;
    }
    int32_t w = 0, h = 0;
    AMediaFormat_getInt32(vfmt, AMEDIAFORMAT_KEY_WIDTH, &w);
    AMediaFormat_getInt32(vfmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        w64_log("[mf-codec] reader %p invalid dimensions %dx%d", reader_ptr, w, h);
        AMediaFormat_delete(vfmt);
        AMediaExtractor_delete(ex);
        return NULL;
    }
    int64_t dur_us = 0;
    AMediaFormat_getInt64(vfmt, AMEDIAFORMAT_KEY_DURATION, &dur_us);
    uint32_t fps_num = 30000u, fps_den = 1001u;
    int32_t fps_i = 0;
    float fps_f = 0.0f;
    if (AMediaFormat_getInt32(vfmt, AMEDIAFORMAT_KEY_FRAME_RATE, &fps_i) && fps_i > 0 && fps_i <= 240) {
        fps_num = (uint32_t)fps_i; fps_den = 1u;
    } else if (AMediaFormat_getFloat(vfmt, AMEDIAFORMAT_KEY_FRAME_RATE, &fps_f) && fps_f >= 1.0f && fps_f <= 240.0f) {
        fps_num = (uint32_t)(fps_f * 1000.0f + 0.5f); fps_den = 1000u;
    }

    AMediaExtractor_selectTrack(ex, (size_t)vtrack);

    /* Prefer hardware decoder configured for NV12 (COLOR_FormatYUV420SemiPlanar = 21);
     * fall back to default output format or Google C2 software AVC decoder if needed. */
    AMediaCodec *codec = AMediaCodec_createDecoderByType(vmime);
    if (codec) {
        AMediaFormat_setInt32(vfmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
        if (AMediaCodec_configure(codec, vfmt, NULL, NULL, 0) != AMEDIA_OK) {
            AMediaCodec_delete(codec);
            codec = AMediaCodec_createDecoderByType(vmime);
            AMediaFormat *vfmt2 = AMediaExtractor_getTrackFormat(ex, (size_t)vtrack);
            if (codec && (!vfmt2 || AMediaCodec_configure(codec, vfmt2, NULL, NULL, 0) != AMEDIA_OK)) {
                AMediaCodec_delete(codec);
                codec = NULL;
            }
            if (vfmt2) AMediaFormat_delete(vfmt2);
        }
    }
    if (!codec && strcmp(vmime, "video/avc") == 0) {
        codec = AMediaCodec_createCodecByName("c2.android.avc.decoder");
        AMediaFormat *vfmt2 = AMediaExtractor_getTrackFormat(ex, (size_t)vtrack);
        if (codec && (!vfmt2 || AMediaCodec_configure(codec, vfmt2, NULL, NULL, 0) != AMEDIA_OK)) {
            AMediaCodec_delete(codec);
            codec = NULL;
        }
        if (vfmt2) AMediaFormat_delete(vfmt2);
    }
    if (!codec || AMediaCodec_start(codec) != AMEDIA_OK) {
        w64_log("[mf-codec] reader %p failed to start decoder for %s %dx%d", reader_ptr, vmime, w, h);
        if (codec) AMediaCodec_delete(codec);
        AMediaFormat_delete(vfmt);
        AMediaExtractor_delete(ex);
        return NULL;
    }

    mf_vid_t *v = (mf_vid_t *)calloc(1, sizeof(*v));
    v->fd = fd;
    v->ex = ex;
    v->codec = codec;
    v->w = (uint32_t)w;
    v->h = (uint32_t)h;
    v->stride = w;
    v->slice_h = h;
    v->color_fmt = 21;
    v->crop_r = w - 1;
    v->crop_b = h - 1;
    v->fps_num = fps_num;
    v->fps_den = fps_den;
    v->duration_100ns = dur_us > 0 ? (uint64_t)dur_us * 10ull : 0ull;
    pthread_mutex_init(&v->mu, NULL);
    AMediaFormat *ofmt = AMediaCodec_getOutputFormat(codec);
    if (ofmt) { mf_vid_update_format(v, ofmt); AMediaFormat_delete(ofmt); }
    mf_note_active();
    w64_log("[mf-codec] reader %p opened %s %ux%u @ %u/%u fps dur=%.2fs (%.2f MiB)",
            reader_ptr, vmime, v->w, v->h, v->fps_num, v->fps_den,
            (double)dur_us / 1e6, (double)total_bytes / (1024.0 * 1024.0));
    AMediaFormat_delete(vfmt);
    return v;
}

static mf_frame_buf_t *mf_vid_repack_nv12(const mf_vid_t *v, const uint8_t *src, size_t src_len)
{
    uint32_t w = v->w, h = v->h;
    uint32_t nv12_len = w * h * 3u / 2u;
    mf_frame_buf_t *fb = mf_fbuf_alloc(nv12_len);
    if (!fb) return NULL;
    uint8_t *dst_y = fb->data;
    uint8_t *dst_uv = fb->data + (size_t)w * h;

    int32_t stride = v->stride > 0 ? v->stride : (int32_t)w;
    int32_t slice_h = v->slice_h > 0 ? v->slice_h : (int32_t)h;
    int32_t cl = v->crop_l & ~1;
    int32_t ct = v->crop_t & ~1;
    uint32_t cw = (uint32_t)(v->crop_r - cl + 1);
    uint32_t ch = (uint32_t)(v->crop_b - ct + 1);
    if (cw == 0 || cw > w) cw = w;
    if (ch == 0 || ch > h) ch = h;

    /* Initialize to black in case cropped region < target */
    if (cw < w || ch < h) {
        memset(dst_y, 0x10, (size_t)w * h);
        memset(dst_uv, 0x80, (size_t)w * h / 2u);
    }

    /* Copy Y plane */
    for (uint32_t y = 0; y < ch; y++) {
        size_t soff = (size_t)(ct + (int32_t)y) * (size_t)stride + (size_t)cl;
        if (soff + cw <= src_len)
            memcpy(dst_y + (size_t)y * w, src + soff, cw);
    }

    /* Copy/convert UV plane */
    uint32_t uv_h = ch / 2u;
    if (v->color_fmt == 19 /* COLOR_FormatYUV420Planar: I420 Y, U, V */) {
        size_t u_stride = (size_t)stride / 2u;
        size_t u_base = (size_t)slice_h * (size_t)stride;
        size_t v_base = u_base + ((size_t)slice_h / 2u) * u_stride;
        uint32_t uv_w = cw / 2u;
        for (uint32_t y = 0; y < uv_h; y++) {
            size_t uoff = u_base + (size_t)(ct / 2 + (int32_t)y) * u_stride + (size_t)(cl / 2);
            size_t voff = v_base + (size_t)(ct / 2 + (int32_t)y) * u_stride + (size_t)(cl / 2);
            uint8_t *d = dst_uv + (size_t)y * w;
            if (uoff + uv_w <= src_len && voff + uv_w <= src_len) {
                const uint8_t *su = src + uoff;
                const uint8_t *sv = src + voff;
                for (uint32_t x = 0; x < uv_w; x++) {
                    d[x * 2u] = su[x];
                    d[x * 2u + 1u] = sv[x];
                }
            }
        }
    } else {
        /* Semi-planar NV12 (21 / 39 / QOMX 0x7FA30C04 / 0x7F420888) */
        size_t uv_base = (size_t)slice_h * (size_t)stride;
        for (uint32_t y = 0; y < uv_h; y++) {
            size_t soff = uv_base + (size_t)(ct / 2 + (int32_t)y) * (size_t)stride + (size_t)cl;
            if (soff + cw <= src_len)
                memcpy(dst_uv + (size_t)y * w, src + soff, cw);
        }
    }
    return fb;
}

/* Returns: 1 = decoded frame, 0 = EOS, -1 = error */
static int mf_vid_decode_next(mf_vid_t *v, mf_frame_buf_t **out_fb, uint64_t *out_ts_100ns)
{
    if (!v || !v->codec || !v->ex) return -1;
    pthread_mutex_lock(&v->mu);
    if (v->output_eos) { pthread_mutex_unlock(&v->mu); return 0; }

    for (int iter = 0; iter < 400; iter++) {
        if (!v->input_eos) {
            ssize_t in_idx = AMediaCodec_dequeueInputBuffer(v->codec, 2000);
            if (in_idx >= 0) {
                size_t in_cap = 0;
                uint8_t *in_buf = AMediaCodec_getInputBuffer(v->codec, (size_t)in_idx, &in_cap);
                if (in_buf && in_cap > 0) {
                    ssize_t n = AMediaExtractor_readSampleData(v->ex, in_buf, in_cap);
                    if (n < 0) {
                        AMediaCodec_queueInputBuffer(v->codec, (size_t)in_idx, 0, 0, 0,
                                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                        v->input_eos = 1;
                    } else {
                        int64_t pts = AMediaExtractor_getSampleTime(v->ex);
                        uint32_t flags = AMediaExtractor_getSampleFlags(v->ex);
                        AMediaCodec_queueInputBuffer(v->codec, (size_t)in_idx, 0, (size_t)n,
                                                     pts > 0 ? (uint64_t)pts : 0ull, flags);
                        AMediaExtractor_advance(v->ex);
                    }
                }
            }
        }

        AMediaCodecBufferInfo info;
        memset(&info, 0, sizeof info);
        ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(v->codec, &info, v->input_eos ? 10000 : 2000);
        if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *ofmt = AMediaCodec_getOutputFormat(v->codec);
            if (ofmt) { mf_vid_update_format(v, ofmt); AMediaFormat_delete(ofmt); }
            continue;
        }
        if (out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED || out_idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
            continue;
        if (out_idx < 0) {
            pthread_mutex_unlock(&v->mu);
            return -1;
        }

        size_t out_cap = 0;
        uint8_t *out_buf = AMediaCodec_getOutputBuffer(v->codec, (size_t)out_idx, &out_cap);
        int is_eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
        if (info.size > 0 && out_buf && (size_t)info.offset < out_cap) {
            size_t avail = out_cap - (size_t)info.offset;
            size_t copy_len = (size_t)info.size < avail ? (size_t)info.size : avail;
            mf_frame_buf_t *fb = mf_vid_repack_nv12(v, out_buf + info.offset, copy_len);
            AMediaCodec_releaseOutputBuffer(v->codec, (size_t)out_idx, false);
            if (is_eos) v->output_eos = 1;
            v->frames_decoded++;
            mf_note_active();
            if (out_fb) *out_fb = fb;
            if (out_ts_100ns) *out_ts_100ns = info.presentationTimeUs > 0 ? (uint64_t)info.presentationTimeUs * 10ull : 0ull;
            pthread_mutex_unlock(&v->mu);
            return fb ? 1 : -1;
        }
        AMediaCodec_releaseOutputBuffer(v->codec, (size_t)out_idx, false);
        if (is_eos) {
            v->output_eos = 1;
            pthread_mutex_unlock(&v->mu);
            return 0;
        }
    }
    pthread_mutex_unlock(&v->mu);
    return 0;
}
#endif

static uint64_t g_mf_vt_attr[40];
static uint64_t g_mf_vt_bs[20];
static uint64_t g_mf_vt_sr[16];
static uint64_t g_mf_vt_dxgi[12];
static uint64_t g_mf_vt_sample[48];
static uint64_t g_mf_vt_buf[12];
static pthread_once_t g_mf_once = PTHREAD_ONCE_INIT;
/* Shared 640x360 black NV12 video frame (Y=0x10, UV=0x80) and 1/30s 48kHz stereo PCM silence */
#define MF_NV12_W 640u
#define MF_NV12_H 360u
#define MF_NV12_BYTES (MF_NV12_W * MF_NV12_H * 3u / 2u)
#define MF_PCM_BYTES (1600u * 4u)
static uint8_t *g_mf_nv12_frame;
static uint8_t g_mf_pcm_silence[MF_PCM_BYTES];

/* Wave8 item 7: release the shared black NV12 frame (345600 B) once the
 * non-interactive MF state ends instead of retaining it all session.
 * Safety: a live sample/buffer that could Lock() the frame is counted
 * in g_mf_black_users from creation (or first Lock) until its Release,
 * and a live source reader is counted in g_mf_active_readers; the frame
 * is freed only when both reach zero (hp_w8_mf_release_ok), in one
 * bounded step (free + one malloc_trim). The next Lock() re-creates it
 * on demand, so no guest pointer can dangle. With HP_W8_MF_RELEASE=0
 * the old behaviour is kept exactly (allocated at vtable init, never
 * freed). The flag is read once, at first MF use. */
static pthread_mutex_t g_mf_black_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_mf_active_readers;
static int g_mf_black_users;
static int g_mf_release_enabled = -1;

static int mf_release_enabled(void)
{
    int v = __atomic_load_n(&g_mf_release_enabled, __ATOMIC_RELAXED);
    if (v < 0) {
        v = hp_w8_flag_on(getenv("HP_W8_MF_RELEASE"), 1);
        __atomic_store_n(&g_mf_release_enabled, v, __ATOMIC_RELAXED);
    }
    return v;
}

/* Allocate (once) and return the black frame; NULL only on OOM (Lock
 * surfaces that as E_OUTOFMEMORY, never as an S_OK NULL frame). */
static uint8_t *mf_ensure_black_frame(void)
{
    pthread_mutex_lock(&g_mf_black_mu);
    if (!g_mf_nv12_frame) {
        g_mf_nv12_frame = (uint8_t *)malloc(MF_NV12_BYTES);
        if (g_mf_nv12_frame) {
            memset(g_mf_nv12_frame, 0x10, MF_NV12_W * MF_NV12_H); /* Y: black */
            memset(g_mf_nv12_frame + MF_NV12_W * MF_NV12_H, 0x80,
                   MF_NV12_W * MF_NV12_H / 2u); /* UV: neutral */
        }
    }
    uint8_t *ptr = g_mf_nv12_frame;
    pthread_mutex_unlock(&g_mf_black_mu);
    return ptr;
}

static void mf_black_user_add(mf_obj_t *o)
{
    if (o && !__atomic_exchange_n(&o->black_ref, 1, __ATOMIC_RELAXED))
        __atomic_add_fetch(&g_mf_black_users, 1, __ATOMIC_RELAXED);
}

/* One bounded release step, called on MF ativo->inativo transitions
 * (reader destroyed, last black-frame user released). Telemetry is
 * rate-limited to one line per 10 s. */
static void mf_maybe_release_black(const char *why)
{
    pthread_mutex_lock(&g_mf_black_mu);
    int ok = hp_w8_mf_release_ok(mf_release_enabled(), g_mf_nv12_frame != NULL,
                                 __atomic_load_n(&g_mf_active_readers, __ATOMIC_RELAXED),
                                 __atomic_load_n(&g_mf_black_users, __ATOMIC_RELAXED));
    if (ok) {
        free(g_mf_nv12_frame);
        g_mf_nv12_frame = NULL;
    }
    pthread_mutex_unlock(&g_mf_black_mu);
    if (!ok) return;
    int trimmed = malloc_trim ? malloc_trim(0) : 0;
    static uint64_t last_log_ms;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ms = (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
    uint64_t prev = __atomic_load_n(&last_log_ms, __ATOMIC_RELAXED);
    if (now_ms - prev >= 10000 &&
        __atomic_compare_exchange_n(&last_log_ms, &prev, now_ms, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        w64_log("[mf] wave8 released black NV12 frame %u B (%s, malloc_trim=%d); "
                "recreated on next Lock", MF_NV12_BYTES, why, trimmed);
}

static mf_attr_kv_t *mf_find_kv(mf_obj_t *o, const mf_guid_t *k, int create)
{
    if (!o || !k) return NULL;
    for (int i = 0; i < o->nkv; i++)
        if (memcmp(&o->kv[i].key, k, 16) == 0) return &o->kv[i];
    if (!create || o->nkv >= 32) return NULL;
    mf_attr_kv_t *e = &o->kv[o->nkv++];
    memset(e, 0, sizeof *e);
    memcpy(&e->key, k, 16);
    return e;
}

static void mf_set_u32_raw(mf_obj_t *o, const mf_guid_t *k, uint32_t v)
{
    mf_attr_kv_t *e = mf_find_kv(o, k, 1);
    if (e) { e->kind = 1; e->val = v; }
}
static void mf_set_u64_raw(mf_obj_t *o, const mf_guid_t *k, uint64_t v)
{
    mf_attr_kv_t *e = mf_find_kv(o, k, 1);
    if (e) { e->kind = 2; e->val = v; }
}
static void mf_set_guid_raw(mf_obj_t *o, const mf_guid_t *k, const mf_guid_t *v)
{
    mf_attr_kv_t *e = mf_find_kv(o, k, 1);
    if (e && v) { e->kind = 3; memcpy(&e->gval, v, 16); }
}

static mf_obj_t *mf_new_obj(int kind, uint64_t *vt)
{
    mf_obj_t *o = (mf_obj_t *)calloc(1, sizeof(*o));
    o->vtbl = (uint64_t)(uintptr_t)vt;
    o->refs = 1;
    o->kind = kind;
    /* Standard 48 kHz 16-bit stereo PCM WAVEFORMATEX */
    uint16_t fmt = 1, ch = 2, align = 4, bits = 16, cb = 0;
    uint32_t rate = 48000, avg = 48000 * 4;
    memcpy(o->wfx + 0, &fmt, 2); memcpy(o->wfx + 2, &ch, 2);
    memcpy(o->wfx + 4, &rate, 4); memcpy(o->wfx + 8, &avg, 4);
    memcpy(o->wfx + 12, &align, 2); memcpy(o->wfx + 14, &bits, 2);
    memcpy(o->wfx + 16, &cb, 2);
    return o;
}

static mf_obj_t *mf_new_video_type_for(const mf_vid_t *v)
{
    uint32_t w = (v && v->w) ? v->w : MF_NV12_W;
    uint32_t h = (v && v->h) ? v->h : MF_NV12_H;
    uint32_t fn = (v && v->fps_num) ? v->fps_num : 30u;
    uint32_t fd = (v && v->fps_den) ? v->fps_den : 1u;
    mf_obj_t *o = mf_new_obj(0, g_mf_vt_attr);
    mf_set_guid_raw(o, &MF_MT_MAJOR_TYPE_, &MFMediaType_Video_);
    mf_set_guid_raw(o, &MF_MT_SUBTYPE_, &MFVideoFormat_NV12_);
    mf_set_u64_raw(o, &MF_MT_FRAME_SIZE_, ((uint64_t)w << 32) | (uint64_t)h);
    mf_set_u64_raw(o, &MF_MT_FRAME_RATE_, ((uint64_t)fn << 32) | (uint64_t)fd);
    mf_set_u64_raw(o, &MF_MT_PIXEL_ASPECT_RATIO_, (1ull << 32) | 1ull);
    mf_set_u32_raw(o, &MF_MT_DEFAULT_STRIDE_, w);
    return o;
}

static mf_obj_t *mf_new_audio_type(void)
{
    mf_obj_t *o = mf_new_obj(0, g_mf_vt_attr);
    mf_set_guid_raw(o, &MF_MT_MAJOR_TYPE_, &MFMediaType_Audio_);
    mf_set_guid_raw(o, &MF_MT_SUBTYPE_, &MFAudioFormat_PCM_);
    mf_set_u32_raw(o, &MF_MT_AUDIO_CHANNELS_, 2u);
    mf_set_u32_raw(o, &MF_MT_AUDIO_RATE_, 48000u);
    mf_set_u32_raw(o, &MF_MT_AUDIO_BITS_, 16u);
    return o;
}

static void mf_QI_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    const mf_guid_t *iid = (const mf_guid_t *)AP(1);
    if (!o || !A(2)) RET(0x80004003u);
    /* Reject IMF2DBuffer / IMFDXGIBuffer on media buffers so RE Engine uses 1D IMFMediaBuffer::Lock cleanly */
    if (o->kind == 5 && iid &&
        (memcmp(iid, &IID_IMF2DBuffer_, 16) == 0 || memcmp(iid, &IID_IMFDXGIBuffer_, 16) == 0)) {
        wr64(A(2), 0);
        RET(0x80004002u); /* E_NOINTERFACE */
    }
    __atomic_add_fetch(&o->refs, 1, __ATOMIC_RELAXED);
    wr64(A(2), (uint64_t)(uintptr_t)o);
    RET(0);
}
static void mf_AddRef_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    RET(o ? (uint32_t)__atomic_add_fetch(&o->refs, 1, __ATOMIC_RELAXED) : 0);
}
static void mf_Release_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    if (!o) RET(0);
    int32_t r = __atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
    if (r <= 0) {
        int was_reader = (o->kind == 2);
        int was_black_user = o->black_ref;
        if (o->kind == 2) {
            w64_log("[mf] IMFSourceReader::Release %p destroyed (delivered %u samples, decoded=%u)",
                    (void *)o, o->total_delivered, o->vid ? o->vid->frames_decoded : 0u);
            mf_vid_destroy(o->vid);
            o->vid = NULL;
        }
        if (o->kind == 1 && o->guest_istream) {
            uint64_t vt = rd64(o->guest_istream);
            if (vt) w64_call(c, rd64(vt + 16), 1, o->guest_istream); /* IUnknown::Release */
            o->guest_istream = 0;
        }
        if (o->fbuf) {
            mf_fbuf_release(o->fbuf);
            o->fbuf = NULL;
        }
        free(o);
        /* Wave8 item 7: MF ativo->inativo transition. */
        if (was_black_user)
            __atomic_sub_fetch(&g_mf_black_users, 1, __ATOMIC_RELAXED);
        if (was_reader)
            __atomic_sub_fetch(&g_mf_active_readers, 1, __ATOMIC_RELAXED);
        if (was_black_user || was_reader)
            mf_maybe_release_black(was_reader ? "reader released"
                                              : "last black-frame user released");
        RET(0);
    }
    RET((uint32_t)r);
}
static void mf_ok_(CPU *c) { RET(0); }
static void mf_attr_GetUINT32_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    const mf_guid_t *k = (const mf_guid_t *)AP(1);
    mf_attr_kv_t *e = mf_find_kv(o, k, 0);
    if (e && A(2)) { wr32(A(2), (uint32_t)e->val); RET(0); }
    if (A(2)) wr32(A(2), 0);
    RET(0xC00D36E6u); /* MF_E_ATTRIBUTENOTFOUND */
}
static void mf_attr_GetUINT64_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    const mf_guid_t *k = (const mf_guid_t *)AP(1);
    mf_attr_kv_t *e = mf_find_kv(o, k, 0);
    if (e && A(2)) { wr64(A(2), e->val); RET(0); }
    if (k && A(2)) {
        if (memcmp(k, &MF_MT_FRAME_SIZE_, 16) == 0) { wr64(A(2), (640ull << 32) | 360ull); RET(0); }
        if (memcmp(k, &MF_MT_FRAME_RATE_, 16) == 0) { wr64(A(2), (30ull << 32) | 1ull); RET(0); }
        if (memcmp(k, &MF_MT_PIXEL_ASPECT_RATIO_, 16) == 0) { wr64(A(2), (1ull << 32) | 1ull); RET(0); }
        wr64(A(2), 0);
    }
    RET(0xC00D36E6u);
}
static void mf_attr_GetGUID_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    const mf_guid_t *k = (const mf_guid_t *)AP(1);
    mf_attr_kv_t *e = mf_find_kv(o, k, 0);
    if (e && A(2)) { memcpy(AP(2), &e->gval, 16); RET(0); }
    if (A(2)) memset(AP(2), 0, 16);
    RET(0xC00D36E6u);
}
static void mf_attr_SetUINT32_(CPU *c) { mf_set_u32_raw((mf_obj_t *)AP(0), (const mf_guid_t *)AP(1), AU(2)); RET(0); }
static void mf_attr_SetUINT64_(CPU *c) { mf_set_u64_raw((mf_obj_t *)AP(0), (const mf_guid_t *)AP(1), A(2)); RET(0); }
static void mf_attr_SetGUID_(CPU *c) { mf_set_guid_raw((mf_obj_t *)AP(0), (const mf_guid_t *)AP(1), (const mf_guid_t *)AP(2)); RET(0); }
static void mf_attr_SetUnknown_(CPU *c)
{
    mf_attr_kv_t *e = mf_find_kv((mf_obj_t *)AP(0), (const mf_guid_t *)AP(1), 1);
    if (e) { e->kind = 4; e->val = A(2); }
    RET(0);
}
static void mf_attr_GetCount_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    if (A(1)) wr32(A(1), o ? (uint32_t)o->nkv : 0);
    RET(0);
}
static void mf_mt_GetMajorType_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    mf_attr_kv_t *e = mf_find_kv(o, &MF_MT_MAJOR_TYPE_, 0);
    if (A(1)) memcpy(AP(1), e ? &e->gval : &MFMediaType_Video_, 16);
    RET(0);
}
static void mf_mt_GetAudioFormat_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    RET(o ? (uint64_t)(uintptr_t)o->wfx : 0);
}
static void mf_sr_GetStreamSelection_(CPU *c) { if (A(2)) wr32(A(2), 1); RET(0); }
static void mf_sr_SetStreamSelection_(CPU *c)
{
    mf_obj_t *sr = (mf_obj_t *)AP(0);
    uint32_t stream = AU(1);
    if (sr && (stream == 1u || stream == 0xFFFFFFFDu))
        sr->audio_disabled = (AI(2) == 0);
    RET(0);
}
static void mf_sr_GetNativeMediaType_(CPU *c)
{
    mf_obj_t *sr = (mf_obj_t *)AP(0);
    uint32_t stream = AU(1), idx = AU(2);
    if (!A(3)) RET(0x80004003u);
    if (idx > 0) { wr64(A(3), 0); RET(0xC00D36B9u); /* MF_E_NO_MORE_TYPES */ }
    if (stream == 0 || stream == 0xFFFFFFFCu) {
        wr64(A(3), (uint64_t)(uintptr_t)mf_new_video_type_for(sr ? sr->vid : NULL));
        RET(0);
    }
    if (stream == 1 || stream == 0xFFFFFFFDu) {
        wr64(A(3), (uint64_t)(uintptr_t)mf_new_audio_type());
        RET(0);
    }
    wr64(A(3), 0);
    RET(0xC00D36B9u); /* terminates RE Engine stream scan cleanly */
}
static void mf_sr_GetCurrentMediaType_(CPU *c)
{
    mf_obj_t *sr = (mf_obj_t *)AP(0);
    uint32_t stream = AU(1);
    if (!A(2)) RET(0x80004003u);
    if (stream == 1 || stream == 0xFFFFFFFDu) {
        wr64(A(2), (uint64_t)(uintptr_t)mf_new_audio_type());
        RET(0);
    }
    wr64(A(2), (uint64_t)(uintptr_t)mf_new_video_type_for(sr ? sr->vid : NULL));
    RET(0);
}
static void mf_buf_Lock_(CPU *c)
{
    /* Lock(this, BYTE **ppbBuffer, DWORD *pcbMaxLength, DWORD *pcbCurrentLength) */
    mf_obj_t *o = (mf_obj_t *)AP(0);
    if (!o) {
        /* No object to count in g_mf_black_users: never hand out the
         * shared black frame uncounted (the wave8 release could free
         * it under the guest). E_POINTER, as elsewhere in this shim
         * for a NULL pointer argument; outs zeroed. */
        if (A(1)) wr64(A(1), 0);
        if (A(2)) wr32(A(2), 0);
        if (A(3)) wr32(A(3), 0);
        RET(0x80004003u); /* E_POINTER */
    }
    uint8_t *ptr;
    uint32_t len;
    if (o->fbuf) {
        ptr = o->fbuf->data;
        len = o->fbuf->len;
    } else {
        int is_aud = o->is_audio;
        if (!is_aud) {
            /* Count this object before handing out the pointer so the
             * wave8 release can never free it under the guest. */
            mf_black_user_add(o);
            ptr = mf_ensure_black_frame();
            if (!ptr) { /* OOM: do not claim S_OK with a NULL frame */
                if (A(1)) wr64(A(1), 0);
                if (A(2)) wr32(A(2), 0);
                if (A(3)) wr32(A(3), 0);
                RET(0x8007000Eu); /* E_OUTOFMEMORY */
            }
        } else {
            ptr = g_mf_pcm_silence;
        }
        len = is_aud ? MF_PCM_BYTES : MF_NV12_BYTES;
    }
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)ptr);
    if (A(2)) wr32(A(2), len);
    if (A(3)) wr32(A(3), len);
    RET(0);
}
static void mf_buf_GetLen_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    uint32_t len = (o && o->fbuf) ? o->fbuf->len : ((o && o->is_audio) ? MF_PCM_BYTES : MF_NV12_BYTES);
    if (A(1)) wr32(A(1), len);
    RET(0);
}
static void mf_sample_GetTime_(CPU *c)
{
    mf_obj_t *s = (mf_obj_t *)AP(0);
    if (A(1)) wr64(A(1), s ? s->sample_time_100ns : 0ull);
    RET(0);
}
static void mf_sample_GetDur_(CPU *c)
{
    mf_obj_t *s = (mf_obj_t *)AP(0);
    if (A(1)) wr64(A(1), (s && s->sample_dur_100ns) ? s->sample_dur_100ns : 333333ull);
    RET(0);
}
static void mf_sample_ConvertToContiguousBuffer_(CPU *c)
{
    mf_obj_t *s = (mf_obj_t *)AP(0);
    if (!A(1)) RET(0x80004003u);
    mf_obj_t *b = mf_new_obj(5, g_mf_vt_buf);
    b->is_audio = s ? s->is_audio : 0;
    if (s && s->fbuf) {
        __atomic_add_fetch(&s->fbuf->refs, 1, __ATOMIC_RELAXED);
        b->fbuf = s->fbuf;
    } else if (!b->is_audio) {
        mf_black_user_add(b); /* wave8: may Lock the black frame */
    }
    wr64(A(1), (uint64_t)(uintptr_t)b);
    RET(0);
}
static void mf_sample_GetBufferByIndex_(CPU *c)
{
    mf_obj_t *s = (mf_obj_t *)AP(0);
    if (!A(2)) RET(0x80004003u);
    mf_obj_t *b = mf_new_obj(5, g_mf_vt_buf);
    b->is_audio = s ? s->is_audio : 0;
    if (s && s->fbuf) {
        __atomic_add_fetch(&s->fbuf->refs, 1, __ATOMIC_RELAXED);
        b->fbuf = s->fbuf;
    } else if (!b->is_audio) {
        mf_black_user_add(b); /* wave8: may Lock the black frame */
    }
    wr64(A(2), (uint64_t)(uintptr_t)b);
    RET(0);
}
static void mf_sample_GetBufferCount_(CPU *c) { if (A(1)) wr32(A(1), 1); RET(0); }
static void mf_sample_GetTotalLength_(CPU *c)
{
    mf_obj_t *s = (mf_obj_t *)AP(0);
    uint32_t len = (s && s->fbuf) ? s->fbuf->len : ((s && s->is_audio) ? MF_PCM_BYTES : MF_NV12_BYTES);
    if (A(1)) wr32(A(1), len);
    RET(0);
}
static void mf_sr_SetCurrentPosition_(CPU *c)
{
    mf_obj_t *sr = (mf_obj_t *)AP(0);
    if (sr) {
        sr->frame_idx = 0;
#ifdef __ANDROID__
        if (sr->vid && sr->vid->ex && sr->vid->codec) {
            int64_t pos_us = 0;
            uint64_t pv = A(2);
            if (pv) {
                uint16_t vt = rd16(pv);
                if (vt == 20 || vt == 21) pos_us = (int64_t)(rd64(pv + 8) / 10ull);
            }
            pthread_mutex_lock(&sr->vid->mu);
            AMediaExtractor_seekTo(sr->vid->ex, pos_us, AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC);
            AMediaCodec_flush(sr->vid->codec);
            sr->vid->input_eos = 0;
            sr->vid->output_eos = 0;
            sr->eos_logged = 0;
            pthread_mutex_unlock(&sr->vid->mu);
        }
#endif
    }
    RET(0);
}
static void mf_sr_Flush_(CPU *c)
{
    mf_obj_t *sr = (mf_obj_t *)AP(0);
#ifdef __ANDROID__
    if (sr && sr->vid && sr->vid->codec) {
        pthread_mutex_lock(&sr->vid->mu);
        AMediaCodec_flush(sr->vid->codec);
        pthread_mutex_unlock(&sr->vid->mu);
    }
#endif
    RET(0);
}
static void mf_sr_ReadSample_inner_(CPU *c)
{
    /* ReadSample(this, dwStreamIndex, dwControlFlags, pdwActualStreamIndex, pdwStreamFlags, pllTimestamp, ppSample) */
    mf_obj_t *sr = (mf_obj_t *)AP(0);
    uint32_t stream = AU(1);
    uint64_t pActual = A(3), pFlags = A(4), pTs = A(5), pSample = A(6);
    uint32_t idx = sr ? sr->frame_idx : 99u;
    int req_audio = (stream == 1u || stream == 0xFFFFFFFDu);
    int req_any = (stream == 0xFFFFFFFEu);

#ifdef __ANDROID__
    if (sr && sr->vid && !req_audio) {
        mf_frame_buf_t *fb = NULL;
        uint64_t ts_100ns = 0;
        int dr = mf_vid_decode_next(sr->vid, &fb, &ts_100ns);
        if (dr == 1 && fb) {
            if (!sr->first_logged) {
                sr->first_logged = 1;
                w64_log("[mf-codec] reader %p delivering first real video frame (%ux%u NV12, stream=%#x, ts=%.3fs)",
                        (void *)sr, sr->vid->w, sr->vid->h, stream, (double)ts_100ns / 1e7);
            }
            sr->frame_idx++;
            sr->total_delivered++;
            mf_obj_t *samp = mf_new_obj(4, g_mf_vt_sample);
            samp->is_audio = 0;
            samp->fbuf = fb;
            samp->sample_time_100ns = ts_100ns;
            samp->sample_dur_100ns = (sr->vid->fps_num > 0)
                ? (10000000ull * sr->vid->fps_den / sr->vid->fps_num) : 333333ull;
            if (pActual) wr32(pActual, 0u);
            if (pFlags) wr32(pFlags, 0u);
            if (pTs) wr64(pTs, ts_100ns);
            if (pSample) wr64(pSample, (uint64_t)(uintptr_t)samp);
            RET(0);
        }
        if (!sr->eos_logged) {
            sr->eos_logged = 1;
            w64_log("[mf-codec] reader %p reached EOS after %u decoded frames (rc=%d)",
                    (void *)sr, sr->vid->frames_decoded, dr);
        }
        if (pActual) wr32(pActual, 0u);
        if (pFlags) wr32(pFlags, 0x00000002u); /* MF_SOURCE_READERF_ENDOFSTREAM */
        if (pTs) wr64(pTs, (uint64_t)idx * 333333ull);
        if (pSample) wr64(pSample, 0);
        RET(0);
    }
#endif

    if (req_audio && idx < 4u) {
        if (sr && !sr->first_logged) {
            sr->first_logged = 1;
            w64_log("[mf] shim reader %p delivering first sample (audio, stream=%#x)", (void *)sr, stream);
        }
        if (sr) { sr->frame_idx++; sr->total_delivered++; }
        mf_obj_t *samp = mf_new_obj(4, g_mf_vt_sample);
        samp->is_audio = 1;
        if (pActual) wr32(pActual, 1u);
        if (pFlags) wr32(pFlags, 0u);
        if (pTs) wr64(pTs, (uint64_t)idx * 333333ull);
        if (pSample) wr64(pSample, (uint64_t)(uintptr_t)samp);
        RET(0);
    }
    if (!req_audio && idx == 0u && req_any && (!sr || !sr->audio_disabled)) {
        /* Prime audio stream timestamp ([rbx+0x4538] = 0) on the first ANY_STREAM read. */
        if (sr && !sr->first_logged) {
            sr->first_logged = 1;
            w64_log("[mf] shim reader %p delivering first sample (audio prime, stream=%#x)", (void *)sr, stream);
        }
        if (sr) { sr->frame_idx++; sr->total_delivered++; }
        mf_obj_t *samp = mf_new_obj(4, g_mf_vt_sample);
        samp->is_audio = 1;
        if (pActual) wr32(pActual, 1u);
        if (pFlags) wr32(pFlags, 0u);
        if (pTs) wr64(pTs, 0ull);
        if (pSample) wr64(pSample, (uint64_t)(uintptr_t)samp);
        RET(0);
    }
    if (!req_audio && idx <= 16u) {
        /* Deliver 16 valid black NV12 video frames (satisfies [rdi+0x68] >= 15 prebuffer gate). */
        if (sr && !sr->first_logged) {
            sr->first_logged = 1;
            w64_log("[mf] shim reader %p delivering first sample (video, stream=%#x)", (void *)sr, stream);
        }
        uint32_t vframe = (req_any && idx > 0u) ? (idx - 1u) : idx;
        if (sr) { sr->frame_idx++; sr->total_delivered++; }
        mf_obj_t *samp = mf_new_obj(4, g_mf_vt_sample);
        samp->is_audio = 0;
        mf_black_user_add(samp); /* wave8: may Lock the black frame */
        if (pActual) wr32(pActual, 0u);
        if (pFlags) wr32(pFlags, 0u);
        if (pTs) wr64(pTs, (uint64_t)vframe * 333333ull);
        if (pSample) wr64(pSample, (uint64_t)(uintptr_t)samp);
        RET(0);
    }
    if (sr && !sr->eos_logged) {
        sr->eos_logged = 1;
        w64_log("[mf] shim reader %p reached EOS after %u samples", (void *)sr, idx);
    }
    if (pActual) wr32(pActual, req_audio ? 1u : 0u);
    if (pFlags) wr32(pFlags, 0x00000002u); /* MF_SOURCE_READERF_ENDOFSTREAM */
    if (pTs) wr64(pTs, (uint64_t)idx * 333333ull);
    if (pSample) wr64(pSample, 0);
    RET(0);
}
/* Spike profiler wrapper: ReadSample has many RET exits, so time it
 * from outside. RET already advanced rsp in the inner call. */
static void mf_sr_ReadSample_(CPU *c)
{
    if (!hp_spike_prof_on()) { mf_sr_ReadSample_inner_(c); return; }
    uint64_t t0 = w64_now_ns();
    mf_sr_ReadSample_inner_(c);
    hp_spike_add(HP_SPIKE_MF, (w64_now_ns() - t0) / 1000ull, 0);
}
static void mf_sr_GetPresAttr_(CPU *c)
{
    /* GetPresentationAttribute(this, dwStreamIndex, guidAttribute, pvarAttribute) */
    mf_obj_t *sr = (mf_obj_t *)AP(0);
    uint64_t pv = A(3);
    if (pv) {
        memset(AP(3), 0, 24);
        wr16(pv, 21 /* VT_UI8 */);
        uint64_t dur = (sr && sr->vid && sr->vid->duration_100ns > 0) ? sr->vid->duration_100ns : 500000ull;
        wr64(pv + 8, dur);
    }
    RET(0);
}
static void mf_dxgi_OpenHandle_(CPU *c) { if (A(1)) wr64(A(1), 1); RET(0); }

static void mf_init_vtables(void)
{
    /* Wave8 item 7: with release enabled the black frame is allocated
     * lazily on first Lock (real-codec cutscenes may never need it)
     * and freed when MF goes inactive; HP_W8_MF_RELEASE=0 keeps the
     * old allocate-here-and-retain behaviour. */
    if (!mf_release_enabled())
        (void)mf_ensure_black_frame();
    for (int i = 0; i < 40; i++) g_mf_vt_attr[i] = w64_hostfn("IMFAttributes::stub", mf_ok_);
    g_mf_vt_attr[0] = w64_hostfn("IMFAttributes::QueryInterface", mf_QI_);
    g_mf_vt_attr[1] = w64_hostfn("IMFAttributes::AddRef", mf_AddRef_);
    g_mf_vt_attr[2] = w64_hostfn("IMFAttributes::Release", mf_Release_);
    g_mf_vt_attr[7] = w64_hostfn("IMFAttributes::GetUINT32", mf_attr_GetUINT32_);
    g_mf_vt_attr[8] = w64_hostfn("IMFAttributes::GetUINT64", mf_attr_GetUINT64_);
    g_mf_vt_attr[10] = w64_hostfn("IMFAttributes::GetGUID", mf_attr_GetGUID_);
    g_mf_vt_attr[21] = w64_hostfn("IMFAttributes::SetUINT32", mf_attr_SetUINT32_);
    g_mf_vt_attr[22] = w64_hostfn("IMFAttributes::SetUINT64", mf_attr_SetUINT64_);
    g_mf_vt_attr[24] = w64_hostfn("IMFAttributes::SetGUID", mf_attr_SetGUID_);
    g_mf_vt_attr[27] = w64_hostfn("IMFAttributes::SetUnknown", mf_attr_SetUnknown_);
    g_mf_vt_attr[30] = w64_hostfn("IMFAttributes::GetCount", mf_attr_GetCount_);
    g_mf_vt_attr[33] = w64_hostfn("IMFMediaType::GetMajorType", mf_mt_GetMajorType_);
    g_mf_vt_attr[38] = w64_hostfn("IMFAudioMediaType::GetAudioFormat", mf_mt_GetAudioFormat_);

    for (int i = 0; i < 20; i++) g_mf_vt_bs[i] = w64_hostfn("IMFByteStream::stub", mf_ok_);
    g_mf_vt_bs[0] = w64_hostfn("IMFByteStream::QueryInterface", mf_QI_);
    g_mf_vt_bs[1] = w64_hostfn("IMFByteStream::AddRef", mf_AddRef_);
    g_mf_vt_bs[2] = w64_hostfn("IMFByteStream::Release", mf_Release_);

    for (int i = 0; i < 16; i++) g_mf_vt_sr[i] = w64_hostfn("IMFSourceReader::stub", mf_ok_);
    g_mf_vt_sr[0] = w64_hostfn("IMFSourceReader::QueryInterface", mf_QI_);
    g_mf_vt_sr[1] = w64_hostfn("IMFSourceReader::AddRef", mf_AddRef_);
    g_mf_vt_sr[2] = w64_hostfn("IMFSourceReader::Release", mf_Release_);
    g_mf_vt_sr[3] = w64_hostfn("IMFSourceReader::GetStreamSelection", mf_sr_GetStreamSelection_);
    g_mf_vt_sr[4] = w64_hostfn("IMFSourceReader::SetStreamSelection", mf_sr_SetStreamSelection_);
    g_mf_vt_sr[5] = w64_hostfn("IMFSourceReader::GetNativeMediaType", mf_sr_GetNativeMediaType_);
    g_mf_vt_sr[6] = w64_hostfn("IMFSourceReader::GetCurrentMediaType", mf_sr_GetCurrentMediaType_);
    g_mf_vt_sr[7] = w64_hostfn("IMFSourceReader::SetCurrentMediaType", mf_ok_);
    g_mf_vt_sr[8] = w64_hostfn("IMFSourceReader::SetCurrentPosition", mf_sr_SetCurrentPosition_);
    g_mf_vt_sr[9] = w64_hostfn("IMFSourceReader::ReadSample", mf_sr_ReadSample_);
    g_mf_vt_sr[10] = w64_hostfn("IMFSourceReader::Flush", mf_sr_Flush_);
    g_mf_vt_sr[11] = w64_hostfn("IMFSourceReader::GetServiceForStream", ret_enotimpl_);
    g_mf_vt_sr[12] = w64_hostfn("IMFSourceReader::GetPresentationAttribute", mf_sr_GetPresAttr_);

    for (int i = 0; i < 48; i++) g_mf_vt_sample[i] = (i < 33) ? g_mf_vt_attr[i] : w64_hostfn("IMFSample::stub", mf_ok_);
    g_mf_vt_sample[35] = w64_hostfn("IMFSample::GetSampleTime", mf_sample_GetTime_);
    g_mf_vt_sample[37] = w64_hostfn("IMFSample::GetSampleDuration", mf_sample_GetDur_);
    g_mf_vt_sample[38] = w64_hostfn("IMFSample::GetBufferCount", mf_sample_GetBufferCount_);
    g_mf_vt_sample[39] = w64_hostfn("IMFSample::GetBufferByIndex", mf_sample_GetBufferByIndex_);
    g_mf_vt_sample[41] = w64_hostfn("IMFSample::ConvertToContiguousBuffer", mf_sample_ConvertToContiguousBuffer_);
    g_mf_vt_sample[46] = w64_hostfn("IMFSample::GetTotalLength", mf_sample_GetTotalLength_);

    for (int i = 0; i < 12; i++) g_mf_vt_buf[i] = w64_hostfn("IMFMediaBuffer::stub", mf_ok_);
    g_mf_vt_buf[0] = w64_hostfn("IMFMediaBuffer::QueryInterface", mf_QI_);
    g_mf_vt_buf[1] = w64_hostfn("IMFMediaBuffer::AddRef", mf_AddRef_);
    g_mf_vt_buf[2] = w64_hostfn("IMFMediaBuffer::Release", mf_Release_);
    g_mf_vt_buf[3] = w64_hostfn("IMFMediaBuffer::Lock", mf_buf_Lock_);
    g_mf_vt_buf[4] = w64_hostfn("IMFMediaBuffer::Unlock", mf_ok_);
    g_mf_vt_buf[5] = w64_hostfn("IMFMediaBuffer::GetCurrentLength", mf_buf_GetLen_);
    g_mf_vt_buf[7] = w64_hostfn("IMFMediaBuffer::GetMaxLength", mf_buf_GetLen_);

    for (int i = 0; i < 12; i++) g_mf_vt_dxgi[i] = w64_hostfn("IMFDXGIDeviceManager::stub", mf_ok_);
    g_mf_vt_dxgi[0] = w64_hostfn("IMFDXGIDeviceManager::QueryInterface", mf_QI_);
    g_mf_vt_dxgi[1] = w64_hostfn("IMFDXGIDeviceManager::AddRef", mf_AddRef_);
    g_mf_vt_dxgi[2] = w64_hostfn("IMFDXGIDeviceManager::Release", mf_Release_);
    g_mf_vt_dxgi[5] = w64_hostfn("IMFDXGIDeviceManager::LockDevice", ret_enotimpl_);
    g_mf_vt_dxgi[6] = w64_hostfn("IMFDXGIDeviceManager::OpenDeviceHandle", mf_dxgi_OpenHandle_);
}

static void mf_Startup_(CPU *c) { pthread_once(&g_mf_once, mf_init_vtables); RET(0); /* S_OK */ }
static void mf_Shutdown_(CPU *c) { RET(0); }
static void mf_CreateAttributes_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    if (!A(0)) RET(0x80004003u);
    wr64(A(0), (uint64_t)(uintptr_t)mf_new_obj(0, g_mf_vt_attr));
    RET(0);
}
static void mf_CreateMediaType_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    if (!A(0)) RET(0x80004003u);
    wr64(A(0), (uint64_t)(uintptr_t)mf_new_obj(0, g_mf_vt_attr));
    RET(0);
}
static void mf_CreateByteStream_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    uint64_t istream = A(0);
    uint64_t out_pp = A(1);
    if (!out_pp) RET(0x80004003u);
    mf_obj_t *bs = mf_new_obj(1, g_mf_vt_bs);
    bs->guest_istream = istream;
    if (istream) {
        uint64_t vt = rd64(istream);
        if (vt) w64_call(c, rd64(vt + 8), 1, istream); /* IUnknown::AddRef */
    }
    wr64(out_pp, (uint64_t)(uintptr_t)bs);
    RET(0);
}
#ifdef __ANDROID__
/* MP4 override for ASF/WMV FMVs: Android cannot decode WMV, but the existing
 * AMediaCodec path plays MP4/H.264. The guest hands us an anonymous memory
 * stream (extracted from the .pak, no filename), so the stream is identified
 * by FNV-1a64 of its first 64 KiB (and by total size when the IStream can
 * report it). A user-supplied conversion placed at
 *   <userdir>/videos_mp4/<hash16>.mp4   (or <size>.mp4)
 * is validated (regular file, size cap, ftyp signature) and handed to the
 * real decoder. Candidate names are generated internally (hex/digits only),
 * so no path traversal is possible. Any miss/failure keeps the shim. */
static uint64_t mf_fnv1a64_update(uint64_t h, const uint8_t *p, size_t n)
{
    return hp_mf_fnv1a64_update(h, p, n);
}
/* Consolidated missing-MP4 list for batch conversion by the owner.
 * Diagnostic only: playback path unchanged (shim fallback). One line
 * per unique hash16 name, appended to <userdir>/videos_mp4_faltantes.txt
 * (outside videos_mp4/ so it is never mistaken for an override).
 * Dedup is in-memory per session, capped at 64 names; beyond the cap
 * nothing more is appended. Kill-switch HP_MF_MISSING_LIST=0.
 * mf can be entered from more than one guest thread, so the dedup
 * table and the append are serialized by g_mf_missing_mu. */
static pthread_mutex_t g_mf_missing_mu = PTHREAD_MUTEX_INITIALIZER;
static void mf_note_missing_mp4(const char *name, uint64_t stream_size)
{
    const char *kill = getenv("HP_MF_MISSING_LIST");
    if (kill && strcmp(kill, "0") == 0) return;
    if (!w64_userdir[0]) return;
    static char seen[64][40];
    static int nseen;
    pthread_mutex_lock(&g_mf_missing_mu);
    for (int i = 0; i < nseen; i++)
        if (strcmp(seen[i], name) == 0) { pthread_mutex_unlock(&g_mf_missing_mu); return; }
    if (nseen >= 64) { pthread_mutex_unlock(&g_mf_missing_mu); return; }
    snprintf(seen[nseen++], sizeof seen[0], "%s", name);
    char path[1400];
    snprintf(path, sizeof path, "%s/videos_mp4_faltantes.txt", w64_userdir);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s size=%llu\n", name, (unsigned long long)stream_size);
        fclose(f);
    }
    pthread_mutex_unlock(&g_mf_missing_mu);
}
static mf_vid_t *mf_try_mp4_override(uint64_t hash, uint64_t stream_size, void *reader_ptr)
{
    const char *kill = getenv("HP_MF_MP4_OVERRIDE");
    if (kill && strcmp(kill, "0") == 0) return NULL;
    if (!w64_userdir[0]) return NULL;
    char names[2][40];
    int nnames = 0;
    snprintf(names[nnames++], sizeof names[0], "%016llx.mp4", (unsigned long long)hash);
    if (stream_size > 0)
        snprintf(names[nnames++], sizeof names[0], "%llu.mp4", (unsigned long long)stream_size);
    for (int i = 0; i < nnames; i++) {
        char path[1400];
        snprintf(path, sizeof path, "%s/videos_mp4/%s", w64_userdir, names[i]);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        struct stat st;
        uint8_t sig[12] = { 0 };
        int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                 st.st_size > 64 && st.st_size <= (512ll << 20) &&
                 pread(fd, sig, sizeof sig, 0) == (ssize_t)sizeof sig &&
                 memcmp(sig + 4, "ftyp", 4) == 0;
        if (!ok) {
            w64_log("[mf-codec] reader %p: MP4 override %s rejected (not regular/ftyp/size)", reader_ptr, names[i]);
            close(fd);
            continue;
        }
        w64_log("[mf-codec] reader %p: MP4 override hit %s (%.2f MiB), using AMediaCodec",
                reader_ptr, names[i], (double)st.st_size / (1024.0 * 1024.0));
        mf_vid_t *vid = mf_vid_open_fd(fd, (uint64_t)st.st_size, reader_ptr);
        if (vid) return vid; /* vid owns fd, same as buffered path */
        close(fd);
        w64_log("[mf-codec] reader %p: MP4 override %s failed to decode, shim fallback", reader_ptr, names[i]);
        return NULL;
    }
    mf_note_missing_mp4(names[0], stream_size);
    w64_log("[mf-codec] reader %p: MP4 override miss (place conversion at user/videos_mp4/%s), shim fallback",
            reader_ptr, names[0]);
    return NULL;
}

/* ---- ASF/WMV capture for local cutscene conversion ----
 * When the MP4 override is missing, the user's own WMV stream
 * (handed to us by the game, extracted from the user's own .pak)
 * is written chunk-by-chunk to <userdir>/videos_wmv/<hash16>.wmv
 * via a .part file + atomic rename, so the launcher can convert
 * it to videos_mp4/<hash16>.mp4 on-device. Nothing is downloaded
 * or distributed. The first cutscene still plays the shim (the
 * capture happens during that same call); after conversion the
 * next play uses the MP4 override above. Kill-switch:
 * HP_MF_CAPTURE_WMV=0 restores the exact pre-capture behavior.
 * Any disk failure deletes the .part and the shim continues --
 * capture must never break playback. Decision/hash logic is the
 * pure hp_mf_capture.h (host-tested). */
static int mf_mp4_file_valid(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    uint8_t sig[12] = { 0 };
    int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
             st.st_size > 64 && st.st_size <= (512ll << 20) &&
             pread(fd, sig, sizeof sig, 0) == (ssize_t)sizeof sig &&
             memcmp(sig + 4, "ftyp", 4) == 0;
    close(fd);
    return ok;
}
static int mf_mp4_override_exists(uint64_t hash, uint64_t stream_size)
{
    if (!w64_userdir[0]) return 0;
    char name[40], path[1400];
    if (hp_mf_hash_name(hash, "mp4", name, sizeof name) == 0) {
        snprintf(path, sizeof path, "%s/videos_mp4/%s", w64_userdir, name);
        if (mf_mp4_file_valid(path)) return 1;
    }
    if (stream_size > 0) {
        snprintf(path, sizeof path, "%s/videos_mp4/%llu.mp4",
                 w64_userdir, (unsigned long long)stream_size);
        if (mf_mp4_file_valid(path)) return 1;
    }
    return 0;
}
static int mf_wmv_captured_exists(uint64_t hash)
{
    if (!w64_userdir[0]) return 0;
    char name[40], path[1400];
    if (hp_mf_hash_name(hash, "wmv", name, sizeof name) != 0) return 0;
    snprintf(path, sizeof path, "%s/videos_wmv/%s", w64_userdir, name);
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
           st.st_size > (off_t)HP_MF_HASH_BYTES;
}
static uint64_t mf_capture_free_bytes(void)
{
    struct statvfs vfs;
    if (!w64_userdir[0] || statvfs(w64_userdir, &vfs) != 0)
        return UINT64_MAX; /* unknown: do not block capture */
    return (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
}
/* Open videos_wmv/.capture_XXXXXX.part (unique per reader, so two
 * guest threads capturing at once never share a file). The hash
 * is not known yet when ASF is first detected, hence the temp
 * name; the rename at the end gives it <hash16>.wmv. */
static int mf_capture_open_part(char *part, size_t part_sz)
{
    char dir[1400];
    snprintf(dir, sizeof dir, "%s/videos_wmv", w64_userdir);
    if (mkdir(dir, 0775) != 0 && errno != EEXIST) return -1;
    int n = snprintf(part, part_sz, "%s/.capture_XXXXXX", dir);
    if (n <= 0 || (size_t)n >= part_sz) return -1;
    int fd = mkstemp(part);
    if (fd < 0) return -1;
    /* mkstemp creates 0600; the launcher is the same app/uid, but
     * keep the captured file readable for USB inspection too. */
    fchmod(fd, 0664);
    return fd;
}
static int mf_capture_write(int fd, const uint8_t *p, uint32_t n)
{
    uint32_t off = 0;
    while (off < n) {
        ssize_t wr = write(fd, p + off, n - off);
        if (wr <= 0) return -1;
        off += (uint32_t)wr;
    }
    return 0;
}
static const char *mf_capture_skip_reason(enum hp_mf_capture_decision d)
{
    switch (d) {
    case HP_MF_CAPTURE_SKIP_DISABLED: return "disabled (HP_MF_CAPTURE_WMV=0)";
    case HP_MF_CAPTURE_SKIP_MP4: return "MP4 override already exists";
    case HP_MF_CAPTURE_SKIP_ALREADY: return "WMV already captured";
    case HP_MF_CAPTURE_SKIP_TOO_BIG: return "stream over 512 MiB cap";
    case HP_MF_CAPTURE_SKIP_NO_SPACE: return "not enough free space";
    default: return "yes";
    }
}
/* Rename a provably complete capture into place, or delete the
 * .part. Called with the hash known; never touches playback. */
static void mf_capture_finish(int cap_fd, const char *part, uint64_t hash,
                              uint64_t captured, uint64_t stream_size,
                              double secs, void *reader_ptr)
{
    char name[40], dest[1400];
    if (hp_mf_hash_name(hash, "wmv", name, sizeof name) != 0 ||
        !hp_mf_capture_complete(captured, stream_size)) {
        close(cap_fd);
        unlink(part);
        w64_log("[mf-codec] reader %p: WMV capture discarded (incomplete: %llu bytes, stream size %llu), shim fallback",
                reader_ptr, (unsigned long long)captured,
                (unsigned long long)stream_size);
        return;
    }
    snprintf(dest, sizeof dest, "%s/videos_wmv/%s", w64_userdir, name);
    if (fsync(cap_fd) != 0) { /* data may still be fine; rename decides */ }
    close(cap_fd);
    if (mf_wmv_captured_exists(hash)) {
        unlink(part); /* another reader captured it first */
        w64_log("[mf-codec] reader %p: WMV capture %s already present, duplicate discarded",
                reader_ptr, name);
        return;
    }
    if (rename(part, dest) != 0) {
        unlink(part);
        w64_log("[mf-codec] reader %p: WMV capture rename failed (%s), shim fallback",
                reader_ptr, strerror(errno));
        return;
    }
    w64_log("[mf-codec] reader %p: WMV captured user/videos_wmv/%s (%.2f MiB in %.1fs) -- convert it in launcher > Dados e cache > Converter cutscenes; this play stays shim, next play uses the MP4",
            reader_ptr, name, (double)captured / (1024.0 * 1024.0), secs);
}
#endif
static void mf_CreateSourceReader_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    uint64_t bs_arg = A(0);
    uint64_t out_pp = A(2);
    if (!out_pp) RET(0x80004003u);
    mf_obj_t *sr = mf_new_obj(2, g_mf_vt_sr);
    __atomic_add_fetch(&g_mf_active_readers, 1, __ATOMIC_RELAXED); /* wave8 */

#ifdef __ANDROID__
    if (bs_arg) {
        uint64_t vt = rd64(bs_arg);
        uint64_t guest_obj = 0;
        int is_istream = 0;
        if (vt == (uint64_t)(uintptr_t)g_mf_vt_bs) {
            mf_obj_t *bs = (mf_obj_t *)(uintptr_t)bs_arg;
            if (bs->guest_istream) {
                guest_obj = bs->guest_istream;
                is_istream = 1;
            }
        } else if (vt != 0) {
            /* Direct guest-implemented IMFByteStream */
            guest_obj = bs_arg;
            is_istream = 0;
        }
        if (guest_obj) {
            uint64_t gvt = rd64(guest_obj);
            char tmpp[1400];
            snprintf(tmpp, sizeof tmpp, "%s/.mf_vid_XXXXXX", w64_userdir[0] ? w64_userdir : "/data/local/tmp");
            int fd = mkstemp(tmpp);
            if (fd >= 0) {
                unlink(tmpp); /* auto-freed when fd closes */
                uint8_t *chunk = (uint8_t *)malloc(262144);
                uint64_t *pos_out = (uint64_t *)calloc(2, sizeof(uint64_t));
                uint32_t *got_out = (uint32_t *)calloc(2, sizeof(uint32_t));
                uint64_t total = 0;
                uint64_t stream_size = 0, first_hash = HP_MF_FNV1A64_INIT;
                uint32_t hashed = 0;
                int seek_failed = 0;
                uint8_t hdr[16] = { 0 };
                uint32_t hdr_filled = 0;
                int skipped_asf = 0;
                /* WMV capture state: 0 none, 1 writing .part (hash
                 * not decided yet), 2 writing confirmed (read to
                 * EOF), 3 aborted/skipped (discard, shim as
                 * before). Writing goes straight to disk in the
                 * same 256 KiB chunks -- the whole 61-119 MiB
                 * stream is never buffered in RAM. */
                int cap_fd = -1, cap_state = 0;
                char cap_part[1400] = { 0 };
                uint64_t cap_total = 0;
                struct timespec cap_t0 = { 0, 0 };
                if (chunk && pos_out && got_out && gvt) {
                    if (is_istream) {
                        /* IStream::Seek(this, 0, STREAM_SEEK_SET=0, &pos) -> slot 5 */
                        uint64_t seek_fn = rd64(gvt + 5 * 8);
                        if (seek_fn) {
                            /* STREAM_SEEK_END=2 first: total size identifies the
                             * stream for the MP4 override; then rewind. */
                            *pos_out = 0;
                            int32_t shr = (int32_t)w64_call(c, seek_fn, 4, guest_obj, 0ull, 2ull, (uint64_t)(uintptr_t)pos_out);
                            if (shr >= 0 && *pos_out > 0 && *pos_out <= (512ull << 20)) stream_size = *pos_out;
                            /* The END probe moved the position: rewind must
                             * succeed or every read below sees EOF (wrong
                             * hash, empty buffer). Retry once, then give
                             * up to the shim instead of misidentifying. */
                            int32_t rhr = (int32_t)w64_call(c, seek_fn, 4, guest_obj, 0ull, 0ull, (uint64_t)(uintptr_t)pos_out);
                            if (rhr < 0)
                                rhr = (int32_t)w64_call(c, seek_fn, 4, guest_obj, 0ull, 0ull, (uint64_t)(uintptr_t)pos_out);
                            if (rhr < 0) {
                                seek_failed = 1;
                                w64_log("[mf-codec] reader %p: IStream rewind failed hr=0x%08x, shim fallback",
                                        (void *)sr, (uint32_t)rhr);
                            }
                        }
                    } else {
                        /* IMFByteStream::SetCurrentPosition(this, 0) -> slot 10 */
                        uint64_t seek_fn = rd64(gvt + 10 * 8);
                        if (seek_fn) w64_call(c, seek_fn, 2, guest_obj, 0ull);
                    }
                    uint64_t read_fn = rd64(gvt + (is_istream ? 3 * 8 : 5 * 8));
                    while (!seek_failed && read_fn && total < (512ull << 20) &&
                           cap_total <= HP_MF_CAPTURE_CAP_BYTES) {
                        *got_out = 0;
                        int32_t hr = (int32_t)w64_call(c, read_fn, 4, guest_obj,
                                                       (uint64_t)(uintptr_t)chunk, 262144ull,
                                                       (uint64_t)(uintptr_t)got_out);
                        uint32_t got = *got_out;
                        if (got == 0 || hr < 0) break;
                        /* Accumulate the override hash over exactly the
                         * first 64 KiB, across short reads too. */
                        if (hashed < HP_MF_HASH_BYTES) {
                            uint32_t take = got < (HP_MF_HASH_BYTES - hashed)
                                          ? got : (HP_MF_HASH_BYTES - hashed);
                            first_hash = mf_fnv1a64_update(first_hash, chunk, take);
                            hashed += take;
                        }
                        if (hdr_filled < 16) {
                            uint32_t hdr_before = hdr_filled;
                            uint32_t take = got < (16 - hdr_filled) ? got : (16 - hdr_filled);
                            memcpy(hdr + hdr_filled, chunk, take);
                            hdr_filled += take;
                            if (hdr_filled == 16 && hp_mf_is_asf_guid(hdr)) {
                                /* ASF/WMV: Android has no ASF extractor or VC-1/WMA
                                 * decoder in this path. Playback is unchanged (MP4
                                 * override or shim below); capture only writes the
                                 * user's own stream to videos_wmv/ for later local
                                 * conversion. It starts undecided (.part) because
                                 * the hash -- and therefore whether an MP4/WMV
                                 * already exists -- is known only after 64 KiB. */
                                skipped_asf = 1;
                                total = 0;
                                const char *kill = getenv("HP_MF_CAPTURE_WMV");
                                if ((kill && strcmp(kill, "0") == 0) ||
                                    !w64_userdir[0] ||
                                    stream_size > HP_MF_CAPTURE_CAP_BYTES) {
                                    cap_state = 3;
                                    w64_log("[mf-codec] reader %p: WMV capture skipped (%s)",
                                            (void *)sr,
                                            stream_size > HP_MF_CAPTURE_CAP_BYTES
                                                ? "stream over 512 MiB cap"
                                                : "disabled (HP_MF_CAPTURE_WMV=0)");
                                } else {
                                    cap_fd = mf_capture_open_part(cap_part, sizeof cap_part);
                                    if (cap_fd >= 0) {
                                        cap_state = 1;
                                        clock_gettime(CLOCK_MONOTONIC, &cap_t0);
                                        /* Short first reads (<16 B) went
                                         * to the tmp fd before ASF was
                                         * known; they are exactly
                                         * hdr[0..hdr_before). Prepend
                                         * them so the .part is the whole
                                         * stream from byte 0. The current
                                         * chunk is written below. */
                                        if (hdr_before > 0 &&
                                            mf_capture_write(cap_fd, hdr, hdr_before) != 0) {
                                            close(cap_fd); cap_fd = -1;
                                            unlink(cap_part);
                                            cap_state = 3;
                                        } else {
                                            cap_total += hdr_before;
                                        }
                                    } else {
                                        cap_state = 3;
                                        w64_log("[mf-codec] reader %p: WMV capture could not open .part (%s), shim fallback",
                                                (void *)sr, strerror(errno));
                                    }
                                }
                            }
                        }
                        if (skipped_asf) {
                            if ((cap_state == 1 || cap_state == 2) && cap_fd >= 0) {
                                if (mf_capture_write(cap_fd, chunk, got) != 0) {
                                    w64_log("[mf-codec] reader %p: WMV capture write failed (%s), discarding .part, shim fallback",
                                            (void *)sr, strerror(errno));
                                    close(cap_fd); cap_fd = -1;
                                    unlink(cap_part);
                                    cap_state = 3;
                                } else {
                                    cap_total += got;
                                    if (cap_total > HP_MF_CAPTURE_CAP_BYTES) {
                                        w64_log("[mf-codec] reader %p: WMV capture over 512 MiB cap, discarding .part, shim fallback",
                                                (void *)sr);
                                        close(cap_fd); cap_fd = -1;
                                        unlink(cap_part);
                                        cap_state = 3;
                                    }
                                }
                            }
                            if (cap_state == 1 && hashed >= HP_MF_HASH_BYTES) {
                                enum hp_mf_capture_decision d = hp_mf_capture_decide(
                                    0, mf_mp4_override_exists(first_hash, stream_size),
                                    mf_wmv_captured_exists(first_hash),
                                    stream_size, mf_capture_free_bytes());
                                if (d == HP_MF_CAPTURE_YES) {
                                    cap_state = 2; /* read the rest to EOF */
                                    w64_log("[mf-codec] reader %p: capturing WMV for local conversion (stream %.2f MiB)...",
                                            (void *)sr,
                                            (double)(stream_size ? stream_size : cap_total)
                                                / (1024.0 * 1024.0));
                                } else {
                                    w64_log("[mf-codec] reader %p: WMV capture skipped (%s)",
                                            (void *)sr, mf_capture_skip_reason(d));
                                    if (cap_fd >= 0) { close(cap_fd); cap_fd = -1; }
                                    unlink(cap_part);
                                    cap_state = 3;
                                }
                            }
                            /* Confirmed capture reads to EOF; every
                             * other state stops at the hash exactly
                             * like the pre-capture code. */
                            if (cap_state == 2) {
                                if (hr == 1 /* S_FALSE */) break;
                            } else if (hashed >= HP_MF_HASH_BYTES || hr == 1) break;
                            continue; /* never write ASF to the tmp fd */
                        }
                        uint32_t off = 0;
                        while (off < got) {
                            ssize_t wr = write(fd, chunk + off, got - off);
                            if (wr <= 0) { total = 0; break; }
                            off += (uint32_t)wr;
                        }
                        if (off < got) break;
                        total += got;
                        if (hr == 1 /* S_FALSE */) break;
                    }
                }
                free(chunk); free(pos_out); free(got_out);
                if (total > 64) {
                    lseek(fd, 0, SEEK_SET);
                    w64_log("[mf-codec] reader %p: buffered %.2f MiB from %s (hdr=%02x%02x%02x%02x '%c%c%c%c')",
                            (void *)sr, (double)total / (1024.0 * 1024.0),
                            is_istream ? "IStream" : "IMFByteStream",
                            hdr[0], hdr[1], hdr[2], hdr[3],
                            isprint(hdr[4]) ? hdr[4] : '.', isprint(hdr[5]) ? hdr[5] : '.',
                            isprint(hdr[6]) ? hdr[6] : '.', isprint(hdr[7]) ? hdr[7] : '.');
                    if (hdr_filled >= 8 && memcmp(hdr + 4, "ftyp", 4) == 0)
                        w64_log("[mf-codec] reader %p: MP4 ftyp signature, direct AMediaCodec", (void *)sr);
                    sr->vid = mf_vid_open_fd(fd, total, sr);
                    if (!sr->vid) close(fd);
                } else if (skipped_asf) {
                    close(fd);
                    if (cap_fd >= 0) {
                        struct timespec cap_t1;
                        clock_gettime(CLOCK_MONOTONIC, &cap_t1);
                        double secs = (double)(cap_t1.tv_sec - cap_t0.tv_sec) +
                                      (double)(cap_t1.tv_nsec - cap_t0.tv_nsec) / 1e9;
                        mf_capture_finish(cap_fd, cap_part, first_hash,
                                          cap_total, stream_size, secs, sr);
                        cap_fd = -1;
                    }
                    if (hashed > 0) sr->vid = mf_try_mp4_override(first_hash, stream_size, sr);
                    if (!sr->vid)
                        w64_log("[mf-codec] reader %p: ASF/WMV detected, no MP4 override yet (shim fallback this play)",
                                (void *)sr);
                } else {
                    w64_log("[mf-codec] reader %p: stream empty/short (%llu bytes), using shim fallback",
                            (void *)sr, (unsigned long long)total);
                    close(fd);
                }
            }
        }
    }
#endif

    wr64(out_pp, (uint64_t)(uintptr_t)sr);
    if (!sr->vid)
        w64_log("[mf] MFCreateSourceReaderFromByteStream -> shim reader %p (16 NV12 frames + EOS)", (void *)sr);
    RET(0);
}
static void mf_CreateDXGIDeviceManager_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    if (A(0)) wr32(A(0), 1);
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)mf_new_obj(3, g_mf_vt_dxgi));
    RET(0);
}
static void dinput8_Create_(CPU *c) { if (A(3)) wr64(A(3), 0); RET(0x80004001u); }
static void ws2_InetPtonW_(CPU *c)
{
    int af_win = AI(0);
    const uint16_t *ws = AW(1);
    void *dst = AP(2);
    if (!ws || !dst) RET(-1);
    char *s = w16_to_utf8(ws, -1);
    if (!s) RET(-1);
    int af = (af_win == 2) ? AF_INET : (af_win == 23) ? AF_INET6 : -1;
    int r = (af >= 0) ? inet_pton(af, s, dst) : -1;
    free(s);
    RET((uint32_t)r);
}
static void ws2_inet_ntoa_(CPU *c)
{
    static __thread char buf[32];
    uint32_t addr = AU(0);
    snprintf(buf, sizeof buf, "%u.%u.%u.%u",
             addr & 0xFFu, (addr >> 8) & 0xFFu, (addr >> 16) & 0xFFu, (addr >> 24) & 0xFFu);
    RET((uint64_t)(uintptr_t)buf);
}
static void ws2_gethostbyname_(CPU *c)
{
    /* Offline-safe stub (avoids blocking DNS/telemetry stalls) */
    w64_set_last_error(11001); /* WSAHOST_NOT_FOUND */
    RET(0);
}

#define R(dll, fn, impl) { dll, fn, impl }
/* ---- SETUPAPI + GDI32 D3DKMT (RE Engine VRAM budget detection on DX11) ----
 * RE Engine enumerates display adapters via SetupDiGetClassDevsW(GUID_DISPLAY_DEVICE_ARRIVAL),
 * opens the adapter with D3DKMTOpenAdapterFromDeviceName, and queries segment CommitLimit
 * via D3DKMTQueryStatistics(Type=0 ADAPTER, Type=3 SEGMENT). Returning the device's real
 * safe UMA VRAM budget (50% of physical RAM, clamped to 2..8 GiB) fixes the "0.00 GB" red
 * VRAM warning in Options -> Graphics and unlocks Medium/High texture streaming cleanly. */
#define FAKE_DISPLAY_DEVINFO 0x53455401ull
static const uint8_t kGuidDisplayArrival[16] = {
    0x80, 0x51, 0xa0, 0x1c, 0x99, 0xa6, 0x0a, 0x45,
    0x9a, 0x0c, 0xde, 0x4f, 0xbe, 0x3d, 0xdd, 0x89
};
static uint64_t re2_vram_budget_bytes(void)
{
    const char *env = getenv("W64_VRAM_MB");
    if (env && *env) {
        long mb = strtol(env, NULL, 10);
        if (mb >= 1024 && mb <= 16384)
            return (uint64_t)mb << 20;
    }
    /* Auto budget cap 1800 MiB (Eai isolated test 2026-12-15): PanVK on
     * Mali-G57 reports ~2.24 GiB real budget; reporting 3072 MiB let RE
     * Engine over-allocate textures past the physical limit, collapsing
     * FPS on area transitions. VK_EXT_memory_budget is not accessible
     * here (no Vulkan device in this layer), so the fixed 1800 MiB cap
     * (~75% of 2.24 GiB) is used. Manual W64_VRAM_MB above still wins. */
    return 1800ull << 20;
}
static void setupdi_GetClassDevsW_(CPU *c)
{
    const void *guid = AP(0);
    if (guid && memcmp(guid, kGuidDisplayArrival, 16) == 0) RET(FAKE_DISPLAY_DEVINFO);
    RET(0);
}
static void setupdi_EnumDeviceInterfaces_(CPU *c)
{
    /* (hDevInfo, pDevInfoData, pInterfaceClassGuid, memberIndex, pInterfaceData) */
    if (A(0) != FAKE_DISPLAY_DEVINFO || AU(3) != 0) RET(0);
    uint8_t *out = (uint8_t *)AP(4);
    if (out) {
        memcpy(out + 4, kGuidDisplayArrival, 16);
        wr32((uint64_t)(uintptr_t)(out + 20), 1); /* SPINT_ACTIVE */
    }
    RET(1);
}
static void setupdi_GetDeviceInterfaceDetailW_(CPU *c)
{
    /* (hDevInfo, pIfData, pDetail, detailSize, pReqSize, pDevInfoData) */
    if (A(0) != FAKE_DISPLAY_DEVINFO) RET(0);
    static const uint16_t kDevPath[] = { '\\','\\','?','\\','D','I','S','P','L','A','Y','1',0 };
    uint32_t need = 4u + (uint32_t)sizeof(kDevPath);
    if (A(4)) wr32(A(4), need);
    uint64_t devinfo = w64_arg(c, 5);
    if (devinfo) {
        memcpy((uint8_t *)(uintptr_t)devinfo + 4, kGuidDisplayArrival, 16);
        wr32(devinfo + 20, 1); /* DevInst */
    }
    if (!A(2) || AU(3) < need) RET(0);
    memcpy((uint8_t *)AP(2) + 4, kDevPath, sizeof(kDevPath));
    RET(1);
}
static void setupdi_GetDeviceRegistryPropertyW_(CPU *c)
{
    /* (hDevInfo, pDevInfoData, prop, pRegDataType, pBuf, bufSize, pReqSize) */
    if (A(0) != FAKE_DISPLAY_DEVINFO) RET(0);
    static const uint16_t kDesc[] = { 'A','n','d','r','o','i','d',' ','V','u','l','k','a','n',' ','G','P','U',0 };
    uint32_t need = (uint32_t)sizeof(kDesc);
    if (A(3)) wr32(A(3), 1); /* REG_SZ */
    if (w64_arg(c, 6)) wr32(w64_arg(c, 6), need);
    if (!A(4) || AU(5) < need) RET(0);
    memcpy(AP(4), kDesc, sizeof(kDesc));
    RET(1);
}
static void d3dkmt_OpenAdapterFromDeviceName_(CPU *c)
{
    /* D3DKMT_OPENADAPTERFROMDEVICENAME: +0 pDeviceName, +8 hAdapter, +12 AdapterLuid(8) */
    uint64_t p = A(0);
    if (!p) RET(0xC000000Du);
    wr32(p + 8, 1);     /* hAdapter */
    wr64(p + 12, 0);    /* AdapterLuid matching DXVK native LUID {0,0} */
    RET(0);             /* STATUS_SUCCESS */
}
static void d3dkmt_QueryStatistics_(CPU *c)
{
    /* D3DKMT_QUERYSTATISTICS (Win64): +0 Type, +4 AdapterLuid(8), +16 hProcess(8), +24 QueryResult */
    uint64_t p = A(0);
    if (!p) RET(0xC000000Du);
    uint32_t type = rd32(p);
    if (type == 0) {
        /* D3DKMT_QUERYSTATISTICS_ADAPTER: +0x18 NbSegments, +0x1c NodeCount */
        wr32(p + 0x18, 1);
        wr32(p + 0x1c, 1);
        RET(0);
    }
    if (type == 3) {
        /* D3DKMT_QUERYSTATISTICS_SEGMENT: +0x18 CommitLimit (u64), +0x40 Aperture (u32, 0 = dedicated VRAM) */
        uint64_t vram = re2_vram_budget_bytes();
        wr64(p + 0x18, vram);
        wr64(p + 0x20, 0); /* BytesCommitted */
        wr64(p + 0x28, 0); /* BytesResident */
        wr32(p + 0x38, 0); /* Win7 Aperture offset */
        wr32(p + 0x40, 0); /* Win8+ Aperture = 0 (dedicated local VRAM) */
        static int logged = 0;
        if (!logged) {
            logged = 1;
            w64_log("[d3dkmt] reporting dedicated VRAM budget: %llu MiB", (unsigned long long)(vram >> 20));
        }
        RET(0);
    }
    RET(0);
}

static const w64_export_t re2_compat_exports[] = {
    /* CONCRT140.dll */
    R("CONCRT140.dll", "??0_Concurrent_queue_base_v4@details@Concurrency@@IEAA@_K@Z", concrt_cq_ctor_),
    R("CONCRT140.dll", "??1_Concurrent_queue_base_v4@details@Concurrency@@MEAA@XZ", concrt_cq_dtor_),
    R("CONCRT140.dll", "?_Internal_push@_Concurrent_queue_base_v4@details@Concurrency@@IEAAXPEBX@Z", concrt_cq_push_),
    R("CONCRT140.dll", "?_Internal_pop_if_present@_Concurrent_queue_base_v4@details@Concurrency@@IEAA_NPEAX@Z", concrt_cq_pop_),
    R("CONCRT140.dll", "?_Internal_empty@_Concurrent_queue_base_v4@details@Concurrency@@IEBA_NXZ", concrt_cq_empty_),
    R("CONCRT140.dll", "?_Internal_finish_clear@_Concurrent_queue_base_v4@details@Concurrency@@IEAAXXZ", concrt_cq_finish_clear_),
    R("CONCRT140.dll", "?_Internal_throw_exception@_Concurrent_queue_base_v4@details@Concurrency@@IEBAXXZ", concrt_cq_throw_),

    /* UCRT */
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsscanf", crt_vsscanf_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswscanf", crt_vswscanf_),
    R("api-ms-win-crt-string-l1-1-0.dll", "towupper", crt_towupper_),
    R("api-ms-win-crt-string-l1-1-0.dll", "_wcslwr", crt_wcslwr_),
    R("api-ms-win-crt-string-l1-1-0.dll", "_wcsupr", crt_wcsupr_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcsncat_s", crt_wcsncat_s_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcsncat", crt_wcsncat_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_itow_s", crt_itow_s_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_strtoi64_l", crt_strtoi64_l_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_strtoui64_l", crt_strtoui64_l_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_strtod_l", crt_strtod_l_),
    R("api-ms-win-crt-time-l1-1-0.dll", "clock", crt_clock_),
    R("api-ms-win-crt-locale-l1-1-0.dll", "_create_locale", crt_create_locale_),
    R("ucrtbase.dll", "_strtoi64_l", crt_strtoi64_l_),
    R("ucrtbase.dll", "_strtoui64_l", crt_strtoui64_l_),
    R("ucrtbase.dll", "_strtod_l", crt_strtod_l_),
    R("ucrtbase.dll", "clock", crt_clock_),
    R("ucrtbase.dll", "_create_locale", crt_create_locale_),
    R("api-ms-win-crt-utility-l1-1-0.dll", "ldiv", crt_ldiv_),
    R("api-ms-win-crt-math-l1-1-0.dll", "exp2f", m_exp2f_),
    R("api-ms-win-crt-math-l1-1-0.dll", "log2f", m_log2f_),
    R("api-ms-win-crt-math-l1-1-0.dll", "log2l", m_log2l_),
    R("api-ms-win-crt-math-l1-1-0.dll", "cbrtf", m_cbrtf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "copysignf", m_copysignf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_hypotf", m_hypotf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "ceilf", m_ceilf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "sinhf", m_sinhf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "coshf", m_coshf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "tanhf", m_tanhf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "sinh", m_sinh_),
    R("api-ms-win-crt-math-l1-1-0.dll", "cosh", m_cosh_),
    R("api-ms-win-crt-math-l1-1-0.dll", "tanh", m_tanh_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_dsign", m_dsign_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_dtest", m_dtest_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_fpclass", m_fpclass_),
    R("ucrtbase.dll", "__stdio_common_vsscanf", crt_vsscanf_),
    R("ucrtbase.dll", "__stdio_common_vswscanf", crt_vswscanf_),
    R("ucrtbase.dll", "towupper", crt_towupper_),
    R("ucrtbase.dll", "_wcslwr", crt_wcslwr_),
    R("ucrtbase.dll", "_wcsupr", crt_wcsupr_),
    R("ucrtbase.dll", "wcsncat_s", crt_wcsncat_s_),
    R("ucrtbase.dll", "ldiv", crt_ldiv_),

    /* KERNEL32 */
    R("KERNEL32.dll", "SetProcessAffinityMask", k32_SetProcessAffinityMask_),
    R("KERNEL32.dll", "FileTimeToLocalFileTime", k32_FileTimeToLocalFileTime_),
    R("KERNEL32.dll", "LocalFileTimeToFileTime", k32_FileTimeToLocalFileTime_),
    R("KERNEL32.dll", "GetUserDefaultLangID", k32_GetUserDefaultLangID_),
    R("SHELL32.dll", "DragAcceptFiles", ret_zero_),
    R("XINPUT1_3.dll", "#6", xinput_GetKeystroke_),
    R("XINPUT1_3.dll", "XInputGetKeystroke", xinput_GetKeystroke_),
    R("IPHLPAPI.DLL", "NotifyAddrChange", iphlp_NotifyAddrChange_),
    R("KERNEL32.dll", "GetLargePageMinimum", k32_GetLargePageMinimum_),
    R("KERNEL32.dll", "ProcessIdToSessionId", k32_ProcessIdToSessionId_),
    R("KERNEL32.dll", "CreateToolhelp32Snapshot", k32_CreateToolhelp32Snapshot_),
    R("KERNEL32.dll", "Module32FirstW", k32_Module32FirstW_),
    R("KERNEL32.dll", "Module32NextW", k32_Module32NextW_),
    R("KERNEL32.dll", "K32EnumProcessModules", k32_K32EnumProcessModules_),
    R("KERNEL32.dll", "K32GetModuleFileNameExA", k32_K32GetModuleFileNameExA_),
    R("KERNEL32.dll", "WriteProcessMemory", k32_WriteProcessMemory_),
    R("KERNEL32.dll", "FatalAppExitW", k32_FatalAppExitW_),
    R("KERNEL32.dll", "ReadDirectoryChangesW", k32_ReadDirectoryChangesW_),
    R("KERNEL32.dll", "QueueUserAPC", k32_QueueUserAPC_),
    R("KERNEL32.dll", "GlobalMemoryStatus", k32_GlobalMemoryStatus_),

    /* SETUPAPI & HID */
    R("SETUPAPI.dll", "SetupDiGetClassDevsW", setupdi_GetClassDevsW_),
    R("SETUPAPI.dll", "SetupDiEnumDeviceInterfaces", setupdi_EnumDeviceInterfaces_),
    R("SETUPAPI.dll", "SetupDiGetDeviceInterfaceDetailW", setupdi_GetDeviceInterfaceDetailW_),
    R("SETUPAPI.dll", "SetupDiEnumDeviceInfo", ret_zero_),
    R("SETUPAPI.dll", "SetupDiGetDeviceRegistryPropertyW", setupdi_GetDeviceRegistryPropertyW_),
    R("SETUPAPI.dll", "SetupDiGetDeviceInstanceIdW", ret_zero_),
    R("SETUPAPI.dll", "SetupDiDestroyDeviceInfoList", ret_one_),
    R("HID.DLL", "HidD_GetHidGuid", hid_GetHidGuid_),
    R("HID.DLL", "HidD_GetAttributes", ret_zero_),
    R("HID.DLL", "HidD_GetPreparsedData", ret_zero_),
    R("HID.DLL", "HidD_FreePreparsedData", ret_one_),
    R("HID.DLL", "HidP_GetCaps", ret_zero_),

    /* GDI32 D3DKMT */
    R("GDI32.dll", "D3DKMTOpenAdapterFromDeviceName", d3dkmt_OpenAdapterFromDeviceName_),
    R("GDI32.dll", "D3DKMTCloseAdapter", ret_zero_),
    R("GDI32.dll", "D3DKMTQueryStatistics", d3dkmt_QueryStatistics_),

    /* amd_ags_x64.dll */
    R("amd_ags_x64.dll", "agsInitialize", ags_Initialize_),
    R("amd_ags_x64.dll", "agsDeInitialize", ags_DeInitialize_),
    R("amd_ags_x64.dll", "agsInit", ags_Initialize_),
    R("amd_ags_x64.dll", "agsDeInit", ags_DeInitialize_),
    R("amd_ags_x64.dll", "agsSetDisplayMode", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_CreateDevice", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_DestroyDevice", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_Init", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_DeInit", ags_DeInitialize_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_BeginUAVOverlap", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_EndUAVOverlap", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_SetDepthBounds", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_WriteBreadcrumb", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_MultiDrawIndexedInstancedIndirect", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_MultiDrawIndexedInstancedIndirectCountIndirect", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX12_CreateDevice", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX12_DestroyDevice", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX12_PushMarker", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX12_PopMarker", ags_Fail_),

    /* USER32 */
    R("USER32.dll", "GetDisplayConfigBufferSizes", u32_GetDisplayConfigBufferSizes_),
    R("USER32.dll", "QueryDisplayConfig", u32_QueryDisplayConfig_),
    R("USER32.dll", "DisplayConfigGetDeviceInfo", u32_DisplayConfigGetDeviceInfo_),
    R("USER32.dll", "GetRegisteredRawInputDevices", u32_GetRegisteredRawInputDevices_),
    R("USER32.dll", "SetRect", u32_SetRect_),
    R("USER32.dll", "AdjustWindowRect", u32_AdjustWindowRect_),
    R("USER32.dll", "IsWindowEnabled", u32_IsWindowEnabled_),
    R("USER32.dll", "SetActiveWindow", u32_SetActiveWindow_),
    R("USER32.dll", "GetWindow", u32_GetWindow_),
    R("USER32.dll", "CallWindowProcW", u32_CallWindowProcW_),
    R("USER32.dll", "SendInput", u32_SendInput_),
    R("USER32.dll", "SetPropW", ret_one_),
    R("USER32.dll", "GetPropW", ret_zero_),
    R("USER32.dll", "GetLastActivePopup", u32_SetActiveWindow_),
    R("dbghelp.dll", "ImageDirectoryEntryToData", ret_zero_),
    R("dbghelp.dll", "SymInitializeW", ret_zero_),
    R("dbghelp.dll", "SymCleanup", ret_one_),

    /* DINPUT8 / IMM32 / MFPlat / MFReadWrite / WINHTTP / CRYPT32 / PROPSYS / WS2_32 */
    R("WS2_32.dll", "InetPtonW", ws2_InetPtonW_),
    R("WS2_32.dll", "inet_ntoa", ws2_inet_ntoa_),
    R("WS2_32.dll", "#12", ws2_inet_ntoa_),
    R("WS2_32.dll", "gethostbyname", ws2_gethostbyname_),
    R("WS2_32.dll", "#52", ws2_gethostbyname_),
    R("DINPUT8.dll", "DirectInput8Create", dinput8_Create_),
    R("IMM32.dll", "ImmAssociateContext", ret_zero_),
    R("IMM32.dll", "ImmGetContext", ret_zero_),
    R("IMM32.dll", "ImmReleaseContext", ret_one_),
    R("IMM32.dll", "ImmGetCompositionStringW", ret_zero_),
    R("IMM32.dll", "ImmNotifyIME", ret_one_),
    R("IMM32.dll", "ImmGetDefaultIMEWnd", ret_zero_),
    R("MFPlat.DLL", "MFStartup", mf_Startup_),
    R("MFPlat.DLL", "MFShutdown", mf_Shutdown_),
    R("MFPlat.DLL", "MFCreateDXGIDeviceManager", mf_CreateDXGIDeviceManager_),
    R("MFPlat.DLL", "MFCreateAttributes", mf_CreateAttributes_),
    R("MFPlat.DLL", "MFCreateMediaType", mf_CreateMediaType_),
    R("MFPlat.DLL", "MFCreateMFByteStreamOnStream", mf_CreateByteStream_),
    R("MFReadWrite.dll", "MFCreateSourceReaderFromByteStream", mf_CreateSourceReader_),
    R("PROPSYS.dll", "PropVariantToStringAlloc", ret_enotimpl_),
    R("CRYPT32.dll", "CertOpenSystemStoreW", ret_zero_),
    R("CRYPT32.dll", "CertEnumCertificatesInStore", ret_zero_),
    R("CRYPT32.dll", "CertGetNameStringW", ret_zero_),
    R("CRYPT32.dll", "CertFreeCertificateContext", ret_one_),
    R("CRYPT32.dll", "CertCloseStore", ret_one_),
    R("WINHTTP.dll", "WinHttpOpen", ret_zero_),
    R("WINHTTP.dll", "WinHttpConnect", ret_zero_),
    R("WINHTTP.dll", "WinHttpOpenRequest", ret_zero_),
    R("WINHTTP.dll", "WinHttpSendRequest", ret_zero_),
    R("WINHTTP.dll", "WinHttpReceiveResponse", ret_zero_),
    R("WINHTTP.dll", "WinHttpQueryHeaders", ret_zero_),
    R("WINHTTP.dll", "WinHttpReadData", ret_zero_),
    R("WINHTTP.dll", "WinHttpCloseHandle", ret_one_),
    R("WINHTTP.dll", "WinHttpSetOption", ret_one_),
    R("WINHTTP.dll", "WinHttpSetTimeouts", ret_one_),
    R("WINHTTP.dll", "WinHttpSetStatusCallback", ret_zero_),
    R("WINHTTP.dll", "WinHttpCheckPlatform", ret_one_),
    R("WINHTTP.dll", "WinHttpCrackUrl", ret_zero_),

    { NULL, NULL, NULL }
};

__attribute__((constructor(104))) static void re2_compat_init(void) { w64_register(re2_compat_exports); }
