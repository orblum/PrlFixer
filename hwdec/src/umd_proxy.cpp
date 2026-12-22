// PrlFixerDecoder.dll - proxy D3D10/11 user-mode driver.
//
// Sits between the D3D11 runtime and Parallels' prl_umdd10x64.dll. Every DDI
// call goes straight to the Parallels driver (its own function pointers are
// returned to the runtime untouched) except:
//   * the video device function table, where an H.264 VLD decoder is added
//     whose decoding is done in software (sw_decoder.cpp), and
//   * pfnCreateResource / pfnDestroyResource, only to remember the layout of
//     textures created with the DECODER bind flag (needed to upload pictures).
// The decoder is only offered to processes listed in IsEnabledForProcess();
// for every other process the proxy hands back Parallels' tables unchanged.
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A00000C   // NTDDI_WIN10_NI: expose all DDI header versions
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <winternl.h>   // NTSTATUS for the kernel-side typedefs pulled in by d3d10umddi.h
#include <d3d10umddi.h>
#include <dxva.h>
#include <algorithm>
#include <unordered_map>
#include <vector>
#include <memory>
#include <new>
#include "sw_decoder.h"
#include "h264_headers.h"

using namespace hwdec;

// D3D11_DECODER_PROFILE_H264_VLD_NOFGT == DXVA2_ModeH264_E
static const GUID kProfileH264 = { 0x1b81be68, 0xa0c7, 0x11d3, { 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5 } };
static const GUID kNoEncrypt   = { 0x1b81beD0, 0xa0c7, 0x11d3, { 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5 } };

// --------------------------------------------------------------------------
// Real driver
// --------------------------------------------------------------------------
static HMODULE g_real;
static PFND3D10DDI_OPENADAPTER g_realOpen10;
static PFND3D10DDI_OPENADAPTER g_realOpen10_2;
static INIT_ONCE g_loadOnce = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK LoadReal(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n > MAX_PATH - 32) return TRUE;
    wcscat_s(path, L"\\prl_umdd10x64.dll");
    // A full path makes the loader map the real file even when a module with
    // the same base name (e.g. this proxy in the test harness) is loaded.
    g_real = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (g_real) {
        g_realOpen10 = (PFND3D10DDI_OPENADAPTER)GetProcAddress(g_real, "OpenAdapter10");
        g_realOpen10_2 = (PFND3D10DDI_OPENADAPTER)GetProcAddress(g_real, "OpenAdapter10_2");
    }
    return TRUE;
}

static bool g_enabled;
static INIT_ONCE g_enableOnce = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK DecideEnabled(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    const wchar_t* base = wcsrchr(exe, L'\\');
    base = base ? base + 1 : exe;
    g_enabled = _wcsicmp(base, L"Genshin Impact Cloud.exe") == 0;
    return TRUE;
}

static bool IsEnabledForProcess() {
    InitOnceExecuteOnce(&g_enableOnce, DecideEnabled, NULL, NULL);
    return g_enabled;
}

// --------------------------------------------------------------------------
// Captured Parallels entry points (identical for every device of the process)
// --------------------------------------------------------------------------
static PFND3D10DDI_CREATEDEVICE g_origCreateDevice;
static PFND3D10DDI_RETRIEVESUBOBJECT g_origRetrieveSubObject;
static PFND3D11DDI_CREATERESOURCE g_origCreateResource;
static PFND3D10DDI_DESTROYRESOURCE g_origDestroyResource;
static PFND3D10DDI_RESOURCEMAP g_origStagingMap;
static PFND3D10DDI_RESOURCEUNMAP g_origStagingUnmap;
static PFND3D10DDI_RESOURCEMAP g_origResourceMap;
static PFND3D10DDI_RESOURCEUNMAP g_origResourceUnmap;
static PFND3D11_1DDI_RESOURCEUPDATESUBRESOURCEUP g_origUpdateUP;

struct ResInfo {
    D3D10DDIRESOURCE_TYPE dim;
    D3D10_DDI_RESOURCE_USAGE usage;
    UINT bind, width, height, mips, arraySize;
    DXGI_FORMAT format;
};
static SRWLOCK g_resLock = SRWLOCK_INIT;
static std::unordered_map<void*, ResInfo>* g_res;   // only DECODER-bound resources

static bool LookupRes(D3D10DDI_HRESOURCE h, ResInfo& out) {
    AcquireSRWLockShared(&g_resLock);
    bool ok = false;
    if (g_res) { auto it = g_res->find(h.pDrvPrivate); if (it != g_res->end()) { out = it->second; ok = true; } }
    ReleaseSRWLockShared(&g_resLock);
    return ok;
}

static VOID APIENTRY My_CreateResource(D3D10DDI_HDEVICE hDev, const D3D11DDIARG_CREATERESOURCE* a,
                                       D3D10DDI_HRESOURCE hRes, D3D10DDI_HRTRESOURCE hRT) {
    g_origCreateResource(hDev, a, hRes, hRT);
    if (a->BindFlags & D3D11_DDI_BIND_DECODER) {
        ResInfo ri = {};
        ri.dim = a->ResourceDimension; ri.usage = (D3D10_DDI_RESOURCE_USAGE)a->Usage; ri.bind = a->BindFlags;
        ri.width = a->pMipInfoList ? a->pMipInfoList[0].TexelWidth : 0;
        ri.height = a->pMipInfoList ? a->pMipInfoList[0].TexelHeight : 0;
        ri.mips = a->MipLevels ? a->MipLevels : 1;
        ri.arraySize = a->ArraySize ? a->ArraySize : 1;
        ri.format = a->Format;
        AcquireSRWLockExclusive(&g_resLock);
        if (!g_res) g_res = new std::unordered_map<void*, ResInfo>();
        (*g_res)[hRes.pDrvPrivate] = ri;
        ReleaseSRWLockExclusive(&g_resLock);
    }
}

static VOID APIENTRY My_DestroyResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes) {
    AcquireSRWLockExclusive(&g_resLock);
    if (g_res) g_res->erase(hRes.pDrvPrivate);
    ReleaseSRWLockExclusive(&g_resLock);
    g_origDestroyResource(hDev, hRes);
}

// --------------------------------------------------------------------------
// Video decoder implementation
// --------------------------------------------------------------------------
struct ViewObj {
    D3D10DDI_HRESOURCE res;
    UINT mip, firstSlice;
};

struct DecoderObj {
    UINT width = 0, height = 0;
    SwDecoder sw;
    bool open = false;
    ViewObj* target = nullptr;
    DXVA_PicParams_H264 pp = {}; bool havePP = false;
    DXVA_Qmatrix_H264 qm = {};   bool haveQM = false;
    std::vector<uint8_t> bitstream;
    std::vector<DXVA_Slice_H264_Short> slices;
    std::vector<uint8_t> lastParams, au, upload;
    UINT uploadPitch = 0, uploadHeight = 0;
    Nv12Frame frame;
};

static DecoderObj*& DecFromHandle(D3D11_1DDI_HDECODE h) { return *reinterpret_cast<DecoderObj**>(h.pDrvPrivate); }

static VOID APIENTRY V_GetProfileCount(D3D10DDI_HDEVICE, UINT* n) { *n = 1; }
static VOID APIENTRY V_GetProfile(D3D10DDI_HDEVICE, UINT i, GUID* g) { if (i == 0) *g = kProfileH264; }
static VOID APIENTRY V_CheckFormat(D3D10DDI_HDEVICE, const GUID* g, DXGI_FORMAT f, BOOL* ok) {
    *ok = (*g == kProfileH264 && f == DXGI_FORMAT_NV12);
}
static VOID APIENTRY V_GetConfigCount(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC* d, UINT* n) {
    *n = (d->Guid == kProfileH264) ? 1 : 0;
}
static VOID APIENTRY V_GetConfig(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC*, UINT, D3D11_1DDI_VIDEO_DECODER_CONFIG* c) {
    ZeroMemory(c, sizeof(*c));
    c->guidConfigBitstreamEncryption = kNoEncrypt;
    c->guidConfigMBcontrolEncryption = kNoEncrypt;
    c->guidConfigResidDiffEncryption = kNoEncrypt;
    c->ConfigBitstreamRaw = 2;   // H.264 short slice format: intact slice NAL units
}

static const D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE kBufTypes[] = {
    D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
    D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,
    D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL,
    D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM,
};
static VOID APIENTRY V_GetBufferTypeCount(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC*, UINT* n) {
    *n = ARRAYSIZE(kBufTypes);
}
static VOID APIENTRY V_GetBufferInfo(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC* d, UINT i,
                                     D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO* info) {
    if (i >= ARRAYSIZE(kBufTypes)) return;
    info->Type = kBufTypes[i];
    UINT mbs = ((d->SampleWidth + 15) / 16) * ((d->SampleHeight + 15) / 16);
    switch (info->Type) {
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM: info->Size = std::max(4u << 20, mbs * 384); break;
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL: info->Size = std::max(64u << 10, mbs * (UINT)sizeof(DXVA_Slice_H264_Long)); break;
    default: info->Size = 4096; break;
    }
    info->Usage = D3D10_DDI_USAGE_STAGING;
}

static SIZE_T APIENTRY V_CalcDecoderSize(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODER*) {
    return sizeof(DecoderObj*);
}

static HRESULT APIENTRY V_CreateDecoder(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODER* a,
                                        D3D11_1DDI_HDECODE h, D3D11_1DDI_HRTDECODE) {
    DecFromHandle(h) = nullptr;
    if (a->Desc.Guid != kProfileH264 || a->Desc.OutputFormat != DXGI_FORMAT_NV12) return E_INVALIDARG;
    DecoderObj* d = new (std::nothrow) DecoderObj();
    if (!d) return E_OUTOFMEMORY;
    d->width = a->Desc.SampleWidth; d->height = a->Desc.SampleHeight;
    d->open = d->sw.Open();
    if (!d->open) { delete d; return E_FAIL; }
    d->bitstream.reserve(1 << 20);
    DecFromHandle(h) = d;
    return S_OK;
}

static VOID APIENTRY V_DestroyDecoder(D3D10DDI_HDEVICE, D3D11_1DDI_HDECODE h) {
    delete DecFromHandle(h);
    DecFromHandle(h) = nullptr;
}

static HRESULT APIENTRY V_Extension(D3D10DDI_HDEVICE, D3D11_1DDI_HDECODE, const D3D11_1DDIARG_VIDEODECODEREXTENSION*) {
    return E_NOTIMPL;
}

// Shared by the 11.1 and the WDDM 2.4 argument structs: both start with hOutputView.
static HRESULT APIENTRY V_BeginFrame(D3D10DDI_HDEVICE, D3D11_1DDI_HDECODE h, const D3D11_1DDIARG_VIDEODECODERBEGINFRAME* a) {
    DecoderObj* d = DecFromHandle(h);
    if (!d) return E_FAIL;
    d->target = reinterpret_cast<ViewObj*>(a->hOutputView.pDrvPrivate);
    d->havePP = d->haveQM = false;
    d->bitstream.clear();
    d->slices.clear();
    return S_OK;
}

static bool ReadBuffer(D3D10DDI_HDEVICE hDev, const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC& b, std::vector<uint8_t>& out) {
    D3D10DDI_MAPPED_SUBRESOURCE m = {};
    ResInfo ri = {};
    bool staging = !LookupRes(b.hResource, ri) || ri.usage == D3D10_DDI_USAGE_STAGING;
    if (staging) g_origStagingMap(hDev, b.hResource, 0, D3D10_DDI_MAP_READ, 0, &m);
    else g_origResourceMap(hDev, b.hResource, 0, D3D10_DDI_MAP_READ, 0, &m);
    if (!m.pData) return false;
    out.assign((const uint8_t*)m.pData + b.DataOffset, (const uint8_t*)m.pData + b.DataOffset + b.DataSize);
    if (staging) g_origStagingUnmap(hDev, b.hResource, 0);
    else g_origResourceUnmap(hDev, b.hResource, 0);
    return true;
}

static HRESULT APIENTRY V_SubmitBuffers(D3D10DDI_HDEVICE hDev, D3D11_1DDI_HDECODE h, UINT n,
                                        const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC* bufs) {
    DecoderObj* d = DecFromHandle(h);
    if (!d) return E_FAIL;
    std::vector<uint8_t> tmp;
    for (UINT i = 0; i < n; ++i) {
        const auto& b = bufs[i];
        if (!ReadBuffer(hDev, b, tmp)) return E_FAIL;
        switch (b.BufferType) {
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS:
            memcpy(&d->pp, tmp.data(), std::min(tmp.size(), sizeof(d->pp))); d->havePP = true; break;
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX:
            memcpy(&d->qm, tmp.data(), std::min(tmp.size(), sizeof(d->qm))); d->haveQM = true; break;
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL: {
            size_t cnt = tmp.size() / sizeof(DXVA_Slice_H264_Short);
            const DXVA_Slice_H264_Short* s = (const DXVA_Slice_H264_Short*)tmp.data();
            d->slices.insert(d->slices.end(), s, s + cnt);
            break;
        }
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM:
            d->bitstream.insert(d->bitstream.end(), tmp.begin(), tmp.end()); break;
        default: break;
        }
    }
    return S_OK;
}

static bool UploadPicture(D3D10DDI_HDEVICE hDev, DecoderObj* d) {
    ViewObj* v = d->target;
    ResInfo ri = {};
    if (!v || !LookupRes(v->res, ri)) return false;
    const Nv12Frame& f = d->frame;
    const LONG w = (LONG)(std::min((UINT)f.width, ri.width) & ~1u);
    const LONG hgt = (LONG)(std::min((UINT)f.height, ri.height) & ~1u);
    const UINT sub = v->mip + v->firstSlice * ri.mips;
    // Whole NV12 subresource in one call: Y rows followed by UV rows, full texture size.
    // The texture may be taller than the picture (FFmpeg aligns the pool);
    // rows below the picture get black so nothing stale shows.
    // Row pitch must equal the texture width: Parallels locates the UV rows
    // of the source data at width*height, whatever RowPitch says (verified:
    // any padded pitch corrupts chroma when width is not 64-aligned).
    const UINT pitch = ri.width;
    const UINT th = ri.height;
    const size_t need = (size_t)pitch * (th + th / 2);
    if (d->upload.size() != need || d->uploadPitch != pitch || d->uploadHeight != th) {
        d->upload.assign(need, 0x80);
        memset(d->upload.data(), 16, (size_t)pitch * th);
        d->uploadPitch = pitch; d->uploadHeight = th;
    }
    for (LONG r = 0; r < hgt; ++r) memcpy(&d->upload[(size_t)r * pitch], &f.y[(size_t)r * f.pitch], w);
    for (LONG r = 0; r < hgt / 2; ++r) memcpy(&d->upload[(size_t)(th + r) * pitch], &f.uv[(size_t)r * f.pitch], w);
    g_origUpdateUP(hDev, v->res, sub, nullptr, d->upload.data(), pitch, (UINT)need, 0);
    return true;
}

static VOID APIENTRY V_EndFrame(D3D10DDI_HDEVICE hDev, D3D11_1DDI_HDECODE h) {
    DecoderObj* d = DecFromHandle(h);
    if (!d) return;
    if (!d->havePP || d->bitstream.empty()) return;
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
    if (d->sw.DecodeAccessUnit(d->au.data(), d->au.size(), d->frame)) UploadPicture(hDev, d);
}

static SIZE_T APIENTRY V_CalcViewSize(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW*) {
    return sizeof(ViewObj);
}
static HRESULT APIENTRY V_CreateView(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW* a,
                                     D3D11_1DDI_HVIDEODECODEROUTPUTVIEW h, D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW) {
    ViewObj* v = reinterpret_cast<ViewObj*>(h.pDrvPrivate);
    v->res = a->hDrvResource; v->mip = a->MipSlice; v->firstSlice = a->FirstArraySlice;
    return S_OK;
}
static VOID APIENTRY V_DestroyView(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW) {}
static HRESULT APIENTRY V_GetHandle(D3D10DDI_HDEVICE, D3D11_1DDI_HDECODE, HANDLE* p) { if (p) *p = NULL; return E_NOTIMPL; }

// Generic stub for video-table entries Parallels leaves empty (video processor,
// crypto...). Returning E_NOTIMPL is harmless for VOID functions on x64/ARM64.
static HRESULT APIENTRY V_NotImpl() { return E_NOTIMPL; }

template <class T> static void PatchVideoTable(T* f, bool fillEmpty) {
    if (fillEmpty) {
        void** slots = reinterpret_cast<void**>(f);
        for (size_t i = 0; i < sizeof(T) / sizeof(void*); ++i) if (!slots[i]) slots[i] = (void*)&V_NotImpl;
    }
#define SET(member, fn) f->member = reinterpret_cast<decltype(f->member)>(&fn)
    SET(pfnGetVideoDecoderProfileCount, V_GetProfileCount);
    SET(pfnGetVideoDecoderProfile, V_GetProfile);
    SET(pfnCheckVideoDecoderFormat, V_CheckFormat);
    SET(pfnGetVideoDecoderConfigCount, V_GetConfigCount);
    SET(pfnGetVideoDecoderConfig, V_GetConfig);
    SET(pfnGetVideoDecoderBufferTypeCount, V_GetBufferTypeCount);
    SET(pfnGetVideoDecoderBufferInfo, V_GetBufferInfo);
    SET(pfnCalcPrivateVideoDecoderSize, V_CalcDecoderSize);
    SET(pfnCreateVideoDecoder, V_CreateDecoder);
    SET(pfnDestroyVideoDecoder, V_DestroyDecoder);
    SET(pfnVideoDecoderExtension, V_Extension);
    SET(pfnVideoDecoderBeginFrame, V_BeginFrame);
    SET(pfnVideoDecoderEndFrame, V_EndFrame);
    SET(pfnVideoDecoderSubmitBuffers, V_SubmitBuffers);
    SET(pfnCalcPrivateVideoDecoderOutputViewSize, V_CalcViewSize);
    SET(pfnCreateVideoDecoderOutputView, V_CreateView);
    SET(pfnDestroyVideoDecoderOutputView, V_DestroyView);
    SET(pfnVideoDecoderGetHandle, V_GetHandle);
#undef SET
}

static HRESULT APIENTRY My_RetrieveSubObject(D3D10DDI_HDEVICE hDev, UINT32 id, SIZE_T ps, void* p, SIZE_T os, void* out) {
    HRESULT hr = g_origRetrieveSubObject ? g_origRetrieveSubObject(hDev, id, ps, p, os, out) : E_NOTIMPL;
    bool video = id == D3D11_1DDI_VIDEO_FUNCTIONS || id == D3DWDDM2_0DDI_VIDEO_FUNCTIONS ||
                 id == D3DWDDM2_1DDI_VIDEO_FUNCTIONS || id == D3DWDDM2_4DDI_VIDEO_FUNCTIONS_RS4_0 ||
                 id == D3DWDDM2_4DDI_VIDEO_FUNCTIONS;
    if (!video || !p) return hr;
    bool fill = FAILED(hr);
    switch (id) {
    case D3D11_1DDI_VIDEO_FUNCTIONS:          PatchVideoTable(((D3D11_1DDI_VIDEO_INPUT*)p)->p11VideoDeviceFuncs, fill); break;
    case D3DWDDM2_0DDI_VIDEO_FUNCTIONS:       PatchVideoTable(((D3DWDDM2_0DDI_VIDEO_INPUT*)p)->pWDDM2_0VideoDeviceFuncs, fill); break;
    case D3DWDDM2_1DDI_VIDEO_FUNCTIONS:       PatchVideoTable(((D3DWDDM2_1DDI_VIDEO_INPUT*)p)->pWDDM2_1VideoDeviceFuncs, fill); break;
    case D3DWDDM2_4DDI_VIDEO_FUNCTIONS_RS4_0: PatchVideoTable(((D3DWDDM2_4DDI_VIDEO_INPUT_RS4_0*)p)->pWDDM2_4VideoDeviceFuncs, fill); break;
    case D3DWDDM2_4DDI_VIDEO_FUNCTIONS:       PatchVideoTable(((D3DWDDM2_4DDI_VIDEO_INPUT*)p)->pWDDM2_4VideoDeviceFuncs, fill); break;
    }
    return S_OK;
}

// --------------------------------------------------------------------------
// Device / adapter wrapping
// --------------------------------------------------------------------------
template <class F> static void HookDeviceFuncs(F* f) {
    // Never capture our own wrappers as "original" (a table filled twice).
    if (reinterpret_cast<void*>(f->pfnCreateResource) == reinterpret_cast<void*>(&My_CreateResource)) return;
    g_origCreateResource = reinterpret_cast<PFND3D11DDI_CREATERESOURCE>(f->pfnCreateResource);
    g_origDestroyResource = f->pfnDestroyResource;
    g_origStagingMap = f->pfnStagingResourceMap;
    g_origStagingUnmap = f->pfnStagingResourceUnmap;
    g_origResourceMap = f->pfnResourceMap;
    g_origResourceUnmap = f->pfnResourceUnmap;
    g_origUpdateUP = f->pfnResourceUpdateSubresourceUP;
    f->pfnCreateResource = reinterpret_cast<decltype(f->pfnCreateResource)>(&My_CreateResource);
    f->pfnDestroyResource = &My_DestroyResource;
}

static bool HookByInterface(D3D10DDIARG_CREATEDEVICE* a) {
    switch (a->Interface) {
    case D3D11_1_DDI_INTERFACE_VERSION:     HookDeviceFuncs(a->p11_1DeviceFuncs); return true;
    case D3DWDDM1_3_DDI_INTERFACE_VERSION:  HookDeviceFuncs(a->pWDDM1_3DeviceFuncs); return true;
    case D3DWDDM2_0_DDI_INTERFACE_VERSION:  HookDeviceFuncs(a->pWDDM2_0DeviceFuncs); return true;
    case D3DWDDM2_1_DDI_INTERFACE_VERSION:  HookDeviceFuncs(a->pWDDM2_1DeviceFuncs); return true;
    case D3DWDDM2_2_DDI_INTERFACE_VERSION:
    case D3DWDDM2_3_DDI_INTERFACE_VERSION:
    case D3DWDDM2_4_DDI_INTERFACE_VERSION:
    case D3DWDDM2_5_DDI_INTERFACE_VERSION:  HookDeviceFuncs(a->pWDDM2_2DeviceFuncs); return true;
    default:
        if ((a->Interface >> 16) == D3D11_DDI_MAJOR_VERSION && a->Interface > D3DWDDM2_5_DDI_INTERFACE_VERSION) {
            HookDeviceFuncs(a->pWDDM2_6DeviceFuncs); return true;
        }
        return false;   // D3D10 / D3D11.0 interfaces have no video DDI
    }
}

static HRESULT APIENTRY My_CreateDevice(D3D10DDI_HADAPTER hAd, D3D10DDIARG_CREATEDEVICE* a) {
    HRESULT hr = g_origCreateDevice(hAd, a);
    if (FAILED(hr)) return hr;

    if (!HookByInterface(a)) return hr;
    if (a->ppfnRetrieveSubObject) {
        if (*a->ppfnRetrieveSubObject != &My_RetrieveSubObject) g_origRetrieveSubObject = *a->ppfnRetrieveSubObject;
        *a->ppfnRetrieveSubObject = &My_RetrieveSubObject;
    }
    return hr;
}

static HRESULT ProxyOpen(D3D10DDIARG_OPENADAPTER* a, PFND3D10DDI_OPENADAPTER real) {
    if (!real) return E_FAIL;
    HRESULT hr = real(a);
    if (FAILED(hr) || !IsEnabledForProcess()) return hr;
    if (!SwDecoder::BackendAvailable()) return hr;
    // pfnCreateDevice is the 2nd member of both D3D10DDI_ADAPTERFUNCS and D3D10_2DDI_ADAPTERFUNCS.
    PFND3D10DDI_CREATEDEVICE* slot = &a->pAdapterFuncs_2->pfnCreateDevice;
    if (*slot != &My_CreateDevice) { g_origCreateDevice = *slot; *slot = &My_CreateDevice; }
    return hr;
}

extern "C" HRESULT APIENTRY OpenAdapter10(D3D10DDIARG_OPENADAPTER* a) {
    InitOnceExecuteOnce(&g_loadOnce, LoadReal, NULL, NULL);
    return ProxyOpen(a, g_realOpen10);
}

extern "C" HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER* a) {
    InitOnceExecuteOnce(&g_loadOnce, LoadReal, NULL, NULL);
    return ProxyOpen(a, g_realOpen10_2);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h);
    return TRUE;
}
