// D3D9 part of PrlFixerDecoder.dll: proxy D3D9 user-mode driver (DXVA2).
//
// Sits between the D3D9 runtime and Parallels' prl_umddx64.dll. Every DDI call
// goes straight to the Parallels driver except:
//   * pfnGetCaps decode queries, answered with one H.264 VLD decoder (NV12),
//   * the decode device functions, whose decoding is done in software
//     (sw_decoder.cpp) and written into the NV12 render target with the
//     driver's own Lock/Unlock,
//   * compressed buffers (picture parameters, slice control, bitstream...):
//     the driver has no decoder, so they are plain memory owned here; Lock,
//     Unlock and DestroyResource recognise them and never pass them on.
// The decoder is only offered to processes listed in IsEnabled9(); for every
// other process the proxy hands back Parallels' tables unchanged.
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A00000C
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <d3d9types.h>
#include <d3dumddi.h>
#include <dxva.h>
#include <algorithm>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <new>
#include "sw_decoder.h"
#include "h264_headers.h"

using namespace hwdec;

static const GUID kH264 = { 0x1b81be68, 0xa0c7, 0x11d3, { 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5 } };
static const GUID kNoEncrypt9 = { 0x1b81beD0, 0xa0c7, 0x11d3, { 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5 } };
static const D3DDDIFORMAT kNV12 = (D3DDDIFORMAT)MAKEFOURCC('N', 'V', '1', '2');

// --------------------------------------------------------------------------
// Real driver
// --------------------------------------------------------------------------
static PFND3DDDI_OPENADAPTER g_realOpen9;
static INIT_ONCE g_load9 = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK Load9(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n > MAX_PATH - 32) return TRUE;
    wcscat_s(path, L"\\prl_umddx64.dll");
    HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (m) g_realOpen9 = (PFND3DDDI_OPENADAPTER)GetProcAddress(m, "OpenAdapter");
    return TRUE;
}

static bool g_enabled9;
static INIT_ONCE g_enable9 = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK Decide9(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    const wchar_t* base = wcsrchr(exe, L'\\');
    base = base ? base + 1 : exe;
    g_enabled9 = !_wcsicmp(base, L"Genshin Impact Cloud Game.exe");   // China client (DXVA2 only)
    return TRUE;
}
static bool IsEnabled9() { InitOnceExecuteOnce(&g_enable9, Decide9, NULL, NULL); return g_enabled9; }

// --------------------------------------------------------------------------
// Captured Parallels entry points (identical for every device of the process)
// --------------------------------------------------------------------------
static PFND3DDDI_GETCAPS g_origGetCaps;
static PFND3DDDI_CREATEDEVICE g_origCreateDevice9;
static PFND3DDDI_CREATERESOURCE2 g_origCreateRes2;
static PFND3DDDI_DESTROYRESOURCE g_origDestroyRes;
static PFND3DDDI_LOCK g_origLock;
static PFND3DDDI_UNLOCK g_origUnlock;
static PFND3DDDI_LOCKASYNC g_origLockAsync;
static PFND3DDDI_UNLOCKASYNC g_origUnlockAsync;

// Compressed buffers: our own memory. The handle given to the runtime is the
// CompBuf pointer; g_bufs says whether a handle is one of ours.
struct CompBuf {
    D3DDDIFORMAT type;
    UINT size;
    std::vector<uint8_t> mem;
};
// NV12 surfaces: size of each subresource (to place the UV plane) and the
// colour conversion its pixels currently carry (see "Colour" below).
struct RtSub { UINT w, h; int fmt; };
struct RtInfo { std::vector<RtSub> subs; };

static SRWLOCK g_lock9 = SRWLOCK_INIT;
static std::unordered_set<HANDLE>* g_bufs;
static std::unordered_map<HANDLE, RtInfo>* g_rts;

static CompBuf* FindBuf(HANDLE h) {
    AcquireSRWLockShared(&g_lock9);
    bool ours = g_bufs && g_bufs->count(h);
    ReleaseSRWLockShared(&g_lock9);
    return ours ? reinterpret_cast<CompBuf*>(h) : nullptr;
}
static bool FindRt(HANDLE h, UINT sub, UINT& w, UINT& hgt, int* fmt = nullptr) {
    AcquireSRWLockShared(&g_lock9);
    bool ok = false;
    if (g_rts) {
        auto it = g_rts->find(h);
        if (it != g_rts->end() && sub < it->second.subs.size()) {
            const RtSub& s = it->second.subs[sub];
            w = s.w; hgt = s.h; if (fmt) *fmt = s.fmt; ok = true;
        }
    }
    ReleaseSRWLockShared(&g_lock9);
    return ok;
}
static void SetRtFmt(HANDLE h, UINT sub, int fmt) {
    AcquireSRWLockExclusive(&g_lock9);
    if (g_rts) { auto it = g_rts->find(h); if (it != g_rts->end() && sub < it->second.subs.size()) it->second.subs[sub].fmt = fmt; }
    ReleaseSRWLockExclusive(&g_lock9);
}

static bool CreateOurBuffer(D3DDDIARG_CREATERESOURCE2* a) {
    if (!a->Flags.DecodeCompressedBuffer) return false;
    CompBuf* b = new (std::nothrow) CompBuf();
    if (!b) return false;
    b->type = a->Format;
    b->size = (a->SurfCount && a->pSurfList) ? a->pSurfList[0].Width * std::max(1u, a->pSurfList[0].Height) : 0;
    b->mem.assign(std::max(b->size, 1u), 0);
    a->hResource = reinterpret_cast<HANDLE>(b);
    AcquireSRWLockExclusive(&g_lock9);
    if (!g_bufs) g_bufs = new std::unordered_set<HANDLE>();
    g_bufs->insert(a->hResource);
    ReleaseSRWLockExclusive(&g_lock9);
    return true;
}

static void RememberRt(const D3DDDIARG_CREATERESOURCE2* a) {
    if (a->Format != kNV12) return;
    RtInfo ri;
    for (UINT i = 0; i < a->SurfCount; ++i) ri.subs.push_back({ a->pSurfList[i].Width, a->pSurfList[i].Height, 0 });
    AcquireSRWLockExclusive(&g_lock9);
    if (!g_rts) g_rts = new std::unordered_map<HANDLE, RtInfo>();
    (*g_rts)[a->hResource] = ri;
    ReleaseSRWLockExclusive(&g_lock9);
}

static HRESULT APIENTRY My9_CreateResource2(HANDLE hDev, D3DDDIARG_CREATERESOURCE2* a) {
    if (CreateOurBuffer(a)) return S_OK;
    HRESULT hr = g_origCreateRes2(hDev, a);
    if (SUCCEEDED(hr)) RememberRt(a);
    return hr;
}
static HRESULT APIENTRY My9_DestroyResource(HANDLE hDev, HANDLE h) {
    if (CompBuf* b = FindBuf(h)) {
        AcquireSRWLockExclusive(&g_lock9);
        g_bufs->erase(h);
        ReleaseSRWLockExclusive(&g_lock9);
        delete b;
        return S_OK;
    }
    AcquireSRWLockExclusive(&g_lock9);
    if (g_rts) g_rts->erase(h);
    ReleaseSRWLockExclusive(&g_lock9);
    return g_origDestroyRes(hDev, h);
}
static HRESULT APIENTRY My9_Lock(HANDLE hDev, D3DDDIARG_LOCK* a) {
    if (CompBuf* b = FindBuf(a->hResource)) {
        a->pSurfData = b->mem.data(); a->Pitch = b->size; a->SlicePitch = b->size;
        return S_OK;
    }
    // The program may write its own pixels: they carry no conversion.
    if (!a->Flags.ReadOnly) SetRtFmt(a->hResource, a->SubResourceIndex, 0);
    return g_origLock(hDev, a);
}
static HRESULT APIENTRY My9_Unlock(HANDLE hDev, const D3DDDIARG_UNLOCK* a) {
    if (FindBuf(a->hResource)) return S_OK;
    return g_origUnlock(hDev, a);
}
static HRESULT APIENTRY My9_LockAsync(HANDLE hDev, D3DDDIARG_LOCKASYNC* a) {
    if (CompBuf* b = FindBuf(a->hResource)) {
        a->pSurfData = b->mem.data(); a->Pitch = b->size; a->SlicePitch = b->size;
        return S_OK;
    }
    return g_origLockAsync ? g_origLockAsync(hDev, a) : E_NOTIMPL;
}
static HRESULT APIENTRY My9_UnlockAsync(HANDLE hDev, const D3DDDIARG_UNLOCKASYNC* a) {
    if (FindBuf(a->hResource)) return S_OK;
    return g_origUnlockAsync ? g_origUnlockAsync(hDev, a) : E_NOTIMPL;
}

// --------------------------------------------------------------------------
// Colour
// Parallels' video processor converts YUV to RGB with BT.601 limited range
// whatever colour information the program gives (measured: BT.601/BT.709 and
// 16-235/0-255 all give the same RGB), and so does not report
// YUV2RGBExtended, which the China client requires. The extended conversion
// is done here instead: before a blit, the source pixels are rewritten so that
// Parallels' BT.601 limited-range conversion gives the RGB the program's
// colour information asks for. Format ids: 0 = BT.601 limited (no change),
// otherwise 1 + matrix * 2 + full range.
// --------------------------------------------------------------------------
static int FmtId(DXVADDI_EXTENDEDFORMAT f) {
    const int m = f.VideoTransferMatrix == DXVADDI_VideoTransferMatrix_BT709 ? 1 :
                  f.VideoTransferMatrix == DXVADDI_VideoTransferMatrix_SMPTE240M ? 2 : 0;   // unknown -> BT.601
    const int full = f.NominalRange == DXVADDI_NominalRange_0_255 ? 1 : 0;              // unknown -> 16-235
    return (m == 0 && !full) ? 0 : 1 + m * 2 + full;
}

// YUV -> RGB of a format as 3x3 matrix + offset (rows R, G, B; columns Y, U, V).
struct Affine { double m[3][3]; double o[3]; };
static Affine ToRgb(int id) {
    const int m = id ? (id - 1) / 2 : 0, full = id ? (id - 1) % 2 : 0;
    const double kr = m == 1 ? 0.2126 : m == 2 ? 0.212 : 0.299, kb = m == 1 ? 0.0722 : m == 2 ? 0.087 : 0.114, kg = 1 - kr - kb;
    const double ys = full ? 1.0 : 255.0 / 219, yo = full ? 0 : 16, cs = full ? 1.0 : 255.0 / 224;
    Affine a = {};
    const double cr[3] = { 0, -2 * kb * (1 - kb) / kg, 2 * (1 - kb) };   // U contribution to R, G, B
    const double cv[3] = { 2 * (1 - kr), -2 * kr * (1 - kr) / kg, 0 };   // V contribution
    for (int r = 0; r < 3; ++r) {
        a.m[r][0] = ys; a.m[r][1] = cr[r] * cs; a.m[r][2] = cv[r] * cs;
        a.o[r] = -yo * ys - 128 * (a.m[r][1] + a.m[r][2]);
    }
    return a;
}
static Affine Inverse(const Affine& a) {
    const double (*m)[3] = a.m;
    const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                       m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    Affine r = {};
    r.m[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det; r.m[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det; r.m[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
    r.m[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det; r.m[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det; r.m[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
    r.m[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det; r.m[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det; r.m[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    for (int i = 0; i < 3; ++i) r.o[i] = -(r.m[i][0] * a.o[0] + r.m[i][1] * a.o[1] + r.m[i][2] * a.o[2]);
    return r;
}
static Affine Mul(const Affine& a, const Affine& b) {   // a after b
    Affine r = {};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        r.o[i] = a.m[i][0] * b.o[0] + a.m[i][1] * b.o[1] + a.m[i][2] * b.o[2] + a.o[i];
    }
    return r;
}
// Pixel values that carry conversion "from" -> pixel values that carry "to".
static Affine Between(int from, int to) {
    const Affine toYuv601 = Inverse(ToRgb(0));
    const Affine carryTo = Mul(toYuv601, ToRgb(to));              // native -> rewritten for "to"
    const Affine undoFrom = Inverse(Mul(toYuv601, ToRgb(from)));  // rewritten for "from" -> native
    return Mul(carryTo, undoFrom);
}

// Rewrites an NV12 picture (src may be dst). Luma uses the chroma of its 2x2 block.
static void ConvertNv12(const uint8_t* sy, const uint8_t* suv, UINT sp, uint8_t* dy, uint8_t* duv, UINT dp, UINT w, UINT h, const Affine& a) {
    int c[3][4];
    for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) c[i][j] = (int)lround(a.m[i][j] * 65536); c[i][3] = (int)lround(a.o[i] * 65536) + 32768; }
    auto clamp = [](int v) { v >>= 16; return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (UINT y = 0; y + 1 < h; y += 2) {
        const uint8_t* s0 = sy + (size_t)y * sp; const uint8_t* s1 = s0 + sp;
        const uint8_t* sc = suv + (size_t)(y / 2) * sp;
        uint8_t* d0 = dy + (size_t)y * dp; uint8_t* d1 = d0 + dp;
        uint8_t* dc = duv + (size_t)(y / 2) * dp;
        for (UINT x = 0; x + 1 < w; x += 2) {
            const int U = sc[x], V = sc[x + 1];
            const int y00 = s0[x], y01 = s0[x + 1], y10 = s1[x], y11 = s1[x + 1];
            const int ch = c[0][1] * U + c[0][2] * V + c[0][3];
            d0[x] = clamp(c[0][0] * y00 + ch); d0[x + 1] = clamp(c[0][0] * y01 + ch);
            d1[x] = clamp(c[0][0] * y10 + ch); d1[x + 1] = clamp(c[0][0] * y11 + ch);
            const int ya = (y00 + y01 + y10 + y11 + 2) >> 2;
            dc[x] = clamp(c[1][0] * ya + c[1][1] * U + c[1][2] * V + c[1][3]);
            dc[x + 1] = clamp(c[2][0] * ya + c[2][1] * U + c[2][2] * V + c[2][3]);
        }
    }
}

static volatile LONG g_bltFmt;   // format of the last blit: new pictures are written for it directly

static void ConvertSurface(HANDLE hDev, HANDLE res, UINT sub, int from, int to) {
    UINT w = 0, h = 0;
    if (!FindRt(res, sub, w, h)) return;
    D3DDDIARG_LOCK lk = {};
    lk.hResource = res; lk.SubResourceIndex = sub;
    if (FAILED(g_origLock(hDev, &lk)) || !lk.pSurfData) return;
    uint8_t* y = (uint8_t*)lk.pSurfData; uint8_t* uv = y + (size_t)lk.Pitch * h;
    ConvertNv12(y, uv, lk.Pitch, y, uv, lk.Pitch, w, h, Between(from, to));
    D3DDDIARG_UNLOCK ul = {}; ul.hResource = res; ul.SubResourceIndex = sub;
    g_origUnlock(hDev, &ul);
    SetRtFmt(res, sub, to);
}

static PFND3DDDI_VIDEOPROCESSBLT g_origBlt;
static HRESULT APIENTRY My9_VideoProcessBlt(HANDLE hDev, const D3DDDIARG_VIDEOPROCESSBLT* a) {
    for (UINT i = 0; i < a->NumSrcSurfaces; ++i) {
        const DXVADDI_VIDEOSAMPLE& s = a->pSrcSurfaces[i];
        const int want = FmtId(s.SampleFormat);
        UINT w = 0, h = 0; int have = 0;
        if (!FindRt(s.SrcResource, s.SrcSubResourceIndex, w, h, &have)) continue;
        if (have != want) ConvertSurface(hDev, s.SrcResource, s.SrcSubResourceIndex, have, want);
        InterlockedExchange(&g_bltFmt, want);
    }
    return g_origBlt(hDev, a);
}

// --------------------------------------------------------------------------
// Decode device
// --------------------------------------------------------------------------
struct Decoder9 {
    SwDecoder sw;
    HANDLE target = nullptr; UINT targetSub = 0;
    DXVA_PicParams_H264 pp = {}; bool havePP = false;
    DXVA_Qmatrix_H264 qm = {};   bool haveQM = false;
    std::vector<uint8_t> bitstream;
    std::vector<DXVA_Slice_H264_Short> slices;
    std::vector<uint8_t> lastParams, au;
    Nv12Frame frame;
};

static HRESULT APIENTRY My9_CreateDecodeDevice(HANDLE, D3DDDIARG_CREATEDECODEDEVICE* a) {
    if (!a->pGuid || *a->pGuid != kH264) return E_INVALIDARG;
    Decoder9* d = new (std::nothrow) Decoder9();
    if (!d) return E_OUTOFMEMORY;
    if (!d->sw.Open()) { delete d; return E_FAIL; }
    d->bitstream.reserve(1 << 20);
    a->hDecode = d;
    return S_OK;
}
static HRESULT APIENTRY My9_DestroyDecodeDevice(HANDLE, HANDLE h) { delete reinterpret_cast<Decoder9*>(h); return S_OK; }
static HRESULT APIENTRY My9_SetDecodeRenderTarget(HANDLE, const D3DDDIARG_SETDECODERENDERTARGET* a) {
    Decoder9* d = reinterpret_cast<Decoder9*>(a->hDecode);
    if (!d) return E_INVALIDARG;
    d->target = a->hRenderTarget; d->targetSub = a->SubResourceIndex;
    return S_OK;
}
static HRESULT APIENTRY My9_DecodeBeginFrame(HANDLE, D3DDDIARG_DECODEBEGINFRAME* a) {
    Decoder9* d = reinterpret_cast<Decoder9*>(a->hDecode);
    if (!d) return E_INVALIDARG;
    d->havePP = d->haveQM = false;
    d->bitstream.clear(); d->slices.clear();
    return S_OK;
}
static HRESULT APIENTRY My9_DecodeExecute(HANDLE, const D3DDDIARG_DECODEEXECUTE* a) {
    Decoder9* d = reinterpret_cast<Decoder9*>(a->hDecode);
    if (!d) return E_INVALIDARG;
    for (UINT i = 0; i < a->NumCompBuffers; ++i) {
        const DXVADDI_DECODEBUFFERDESC& bd = a->pCompressedBuffers[i];
        CompBuf* b = FindBuf(bd.hBuffer);
        if (!b || (size_t)bd.DataOffset + bd.DataSize > b->mem.size()) return E_INVALIDARG;
        const uint8_t* p = b->mem.data() + bd.DataOffset;
        switch (bd.CompressedBufferType) {
        case D3DDDIFMT_PICTUREPARAMSDATA:
            memcpy(&d->pp, p, std::min<size_t>(bd.DataSize, sizeof(d->pp))); d->havePP = true; break;
        case D3DDDIFMT_INVERSEQUANTIZATIONDATA:
            memcpy(&d->qm, p, std::min<size_t>(bd.DataSize, sizeof(d->qm))); d->haveQM = true; break;
        case D3DDDIFMT_SLICECONTROLDATA: {
            const DXVA_Slice_H264_Short* s = (const DXVA_Slice_H264_Short*)p;
            d->slices.insert(d->slices.end(), s, s + bd.DataSize / sizeof(DXVA_Slice_H264_Short));
            break;
        }
        case D3DDDIFMT_BITSTREAMDATA:
            d->bitstream.insert(d->bitstream.end(), p, p + bd.DataSize); break;
        default: break;
        }
    }
    return S_OK;
}

static void Upload(HANDLE hDev, Decoder9* d) {
    UINT w = 0, h = 0;
    if (!d->target || !FindRt(d->target, d->targetSub, w, h)) return;
    D3DDDIARG_LOCK lk = {};
    lk.hResource = d->target; lk.SubResourceIndex = d->targetSub;
    lk.Flags.WriteOnly = 1;
    HRESULT hr = g_origLock(hDev, &lk);
    if (FAILED(hr) || !lk.pSurfData) return;
    const Nv12Frame& f = d->frame;
    const UINT pitch = lk.Pitch;
    const UINT cw = std::min((UINT)f.width, w) & ~1u, ch = std::min((UINT)f.height, h) & ~1u;
    uint8_t* y = (uint8_t*)lk.pSurfData;
    uint8_t* uv = y + (size_t)pitch * h;   // NV12: UV plane right after the Y plane of the surface height
    const int fmt = g_bltFmt;
    if (fmt) {
        ConvertNv12(f.y.data(), f.uv.data(), (UINT)f.pitch, y, uv, pitch, cw, ch, Between(0, fmt));
    } else {
        for (UINT r = 0; r < ch; ++r) memcpy(y + (size_t)r * pitch, &f.y[(size_t)r * f.pitch], cw);
        for (UINT r = 0; r < ch / 2; ++r) memcpy(uv + (size_t)r * pitch, &f.uv[(size_t)r * f.pitch], cw);
    }
    D3DDDIARG_UNLOCK ul = {};
    ul.hResource = d->target; ul.SubResourceIndex = d->targetSub;
    g_origUnlock(hDev, &ul);
    SetRtFmt(d->target, d->targetSub, fmt);
}

static HRESULT APIENTRY My9_DecodeEndFrame(HANDLE hDev, D3DDDIARG_DECODEENDFRAME* a) {
    Decoder9* d = reinterpret_cast<Decoder9*>(a->hDecode);
    if (!d) return E_INVALIDARG;
    if (!d->havePP || d->bitstream.empty()) return S_OK;
    std::vector<uint8_t> params = BuildParamSets(d->pp, d->haveQM ? &d->qm : nullptr);
    d->au.clear();
    if (params != d->lastParams) { d->au = params; d->lastParams.swap(params); }
    if (!d->slices.empty()) {
        for (const auto& s : d->slices) {
            if ((size_t)s.BSNALunitDataLocation + s.SliceBytesInBuffer > d->bitstream.size()) break;
            const uint8_t* p = d->bitstream.data() + s.BSNALunitDataLocation;
            d->au.insert(d->au.end(), p, p + s.SliceBytesInBuffer);
        }
    } else {
        d->au.insert(d->au.end(), d->bitstream.begin(), d->bitstream.end());
    }
    if (d->sw.DecodeAccessUnit(d->au.data(), d->au.size(), d->frame)) Upload(hDev, d);
    return S_OK;
}
static HRESULT APIENTRY My9_DecodeExtensionExecute(HANDLE, const D3DDDIARG_DECODEEXTENSIONEXECUTE*) { return E_NOTIMPL; }

// --------------------------------------------------------------------------
// Adapter: decode capabilities
// --------------------------------------------------------------------------
static const D3DDDIFORMAT kBufTypes9[] = {
    D3DDDIFMT_PICTUREPARAMSDATA, D3DDDIFMT_INVERSEQUANTIZATIONDATA, D3DDDIFMT_SLICECONTROLDATA, D3DDDIFMT_BITSTREAMDATA,
};

static bool IsH264Input(const void* info) {
    const DXVADDI_DECODEINPUT* in = (const DXVADDI_DECODEINPUT*)info;
    return in && in->pGuid && *in->pGuid == kH264;
}

static HRESULT APIENTRY My9_GetCaps(HANDLE hAd, const D3DDDIARG_GETCAPS* c) {
    switch (c->Type) {
    case D3DDDICAPS_GETDECODEGUIDCOUNT:
        *(UINT*)c->pData = 1; return S_OK;
    case D3DDDICAPS_GETDECODEGUIDS:
        if (c->DataSize >= sizeof(GUID)) ((GUID*)c->pData)[0] = kH264;
        return S_OK;
    case D3DDDICAPS_GETDECODERTFORMATCOUNT:
        *(UINT*)c->pData = (c->pInfo && *(const GUID*)c->pInfo == kH264) ? 1 : 0; return S_OK;
    case D3DDDICAPS_GETDECODERTFORMATS:
        if (c->DataSize >= sizeof(D3DDDIFORMAT)) ((D3DDDIFORMAT*)c->pData)[0] = kNV12;
        return S_OK;
    case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFOCOUNT:
        *(UINT*)c->pData = IsH264Input(c->pInfo) ? ARRAYSIZE(kBufTypes9) : 0; return S_OK;
    case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFO: {
        const DXVADDI_DECODEINPUT* in = (const DXVADDI_DECODEINPUT*)c->pInfo;
        if (!IsH264Input(in)) return E_INVALIDARG;
        DXVADDI_DECODEBUFFERINFO* o = (DXVADDI_DECODEBUFFERINFO*)c->pData;
        const UINT n = std::min<UINT>(ARRAYSIZE(kBufTypes9), c->DataSize / sizeof(DXVADDI_DECODEBUFFERINFO));
        const UINT mbs = ((in->VideoDesc.SampleWidth + 15) / 16) * ((in->VideoDesc.SampleHeight + 15) / 16);
        for (UINT i = 0; i < n; ++i) {
            o[i].CompressedBufferType = kBufTypes9[i];
            UINT size = 4096;
            if (kBufTypes9[i] == D3DDDIFMT_BITSTREAMDATA) size = std::max(4u << 20, mbs * 384);
            if (kBufTypes9[i] == D3DDDIFMT_SLICECONTROLDATA) size = std::max(64u << 10, mbs * (UINT)sizeof(DXVA_Slice_H264_Long));
            o[i].CreationWidth = size; o[i].CreationHeight = 1;
            o[i].CreationPool = D3DDDIPOOL_VIDEOMEMORY;
        }
        return S_OK;
    }
    case D3DDDICAPS_GETDECODECONFIGURATIONCOUNT:
        *(UINT*)c->pData = IsH264Input(c->pInfo) ? 1 : 0; return S_OK;
    case D3DDDICAPS_GETDECODECONFIGURATIONS: {
        if (!IsH264Input(c->pInfo) || c->DataSize < sizeof(DXVADDI_CONFIGPICTUREDECODE)) return E_INVALIDARG;
        DXVADDI_CONFIGPICTUREDECODE* o = (DXVADDI_CONFIGPICTUREDECODE*)c->pData;
        ZeroMemory(o, sizeof(*o));
        o->guidConfigBitstreamEncryption = kNoEncrypt9;
        o->guidConfigMBcontrolEncryption = kNoEncrypt9;
        o->guidConfigResidDiffEncryption = kNoEncrypt9;
        o->ConfigBitstreamRaw = 2;   // short slice format: intact slice NAL units
        return S_OK;
    }
    case D3DDDICAPS_GETVIDEOPROCESSORCAPS: {
        HRESULT hr = g_origGetCaps(hAd, c);
        if (SUCCEEDED(hr) && c->pData && c->DataSize >= sizeof(DXVADDI_VIDEOPROCESSORCAPS)) {
            DXVADDI_VIDEOPROCESSORCAPS* vc = (DXVADDI_VIDEOPROCESSORCAPS*)c->pData;
            if (vc->VideoProcessorOperations & DXVADDI_VIDEOPROCESS_YUV2RGB) vc->VideoProcessorOperations |= DXVADDI_VIDEOPROCESS_YUV2RGBEXTENDED;
        }
        return hr;
    }
    default: {
        HRESULT hr = g_origGetCaps(hAd, c);
        return hr;
    }
    }
}

static HRESULT APIENTRY My9_CreateDevice(HANDLE hAd, D3DDDIARG_CREATEDEVICE* a) {
    HRESULT hr = g_origCreateDevice9(hAd, a);
    if (FAILED(hr) || !a->pDeviceFuncs) return hr;
    D3DDDI_DEVICEFUNCS* f = a->pDeviceFuncs;
    // The runtime creates every resource, compressed buffers included, through
    // pfnCreateResource2 (measured). Replacing the older pfnCreateResource as
    // well makes the runtime fail device creation (measured), so it is left alone.
    if (!f->pfnCreateResource2) return hr;
    if (f->pfnLock != &My9_Lock) {   // never capture our own wrappers as originals
        g_origCreateRes2 = f->pfnCreateResource2;
        g_origDestroyRes = f->pfnDestroyResource;
        g_origLock = f->pfnLock;
        g_origUnlock = f->pfnUnlock;
        g_origLockAsync = f->pfnLockAsync;
        g_origUnlockAsync = f->pfnUnlockAsync;
    }
    f->pfnCreateResource2 = &My9_CreateResource2;
    f->pfnDestroyResource = &My9_DestroyResource;
    f->pfnLock = &My9_Lock;
    f->pfnUnlock = &My9_Unlock;
    if (f->pfnLockAsync) f->pfnLockAsync = &My9_LockAsync;
    if (f->pfnUnlockAsync) f->pfnUnlockAsync = &My9_UnlockAsync;
    if (f->pfnVideoProcessBlt && f->pfnVideoProcessBlt != &My9_VideoProcessBlt) { g_origBlt = f->pfnVideoProcessBlt; f->pfnVideoProcessBlt = &My9_VideoProcessBlt; }
    f->pfnCreateDecodeDevice = &My9_CreateDecodeDevice;
    f->pfnDestroyDecodeDevice = &My9_DestroyDecodeDevice;
    f->pfnSetDecodeRenderTarget = &My9_SetDecodeRenderTarget;
    f->pfnDecodeBeginFrame = &My9_DecodeBeginFrame;
    f->pfnDecodeEndFrame = &My9_DecodeEndFrame;
    f->pfnDecodeExecute = &My9_DecodeExecute;
    f->pfnDecodeExtensionExecute = &My9_DecodeExtensionExecute;
    return hr;
}

extern "C" HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER* a) {
    InitOnceExecuteOnce(&g_load9, Load9, NULL, NULL);
    if (!g_realOpen9) return E_FAIL;
    HRESULT hr = g_realOpen9(a);
    if (FAILED(hr) || !IsEnabled9() || !SwDecoder::BackendAvailable()) return hr;
    D3DDDI_ADAPTERFUNCS* f = a->pAdapterFuncs;
    if (f->pfnGetCaps != &My9_GetCaps) { g_origGetCaps = f->pfnGetCaps; f->pfnGetCaps = &My9_GetCaps; }
    if (f->pfnCreateDevice != &My9_CreateDevice) { g_origCreateDevice9 = f->pfnCreateDevice; f->pfnCreateDevice = &My9_CreateDevice; }
    return hr;
}
