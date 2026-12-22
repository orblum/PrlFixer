// bufwrap.h - fix "bufwrap": recycle transient DEFAULT SRV/UAV buffers instead of destroying them.
//
// Measured: on Parallels, destroying buffers that had views makes the GPU queue stall
// periodically (23 per frame: every ~32 frames two frames of 150-470 ms). Genshin creates and destroys 300-700 such
// buffers per second while the camera turns. Keeping them alive removes the stall.
//
// The runtime frees a resource's private memory right after DestroyResource, so a driver object cannot be kept alive
// in it (copying it elsewhere breaks the driver's internal pointers: tried, driver error + hang). Instead, for these
// buffers the driver object lives in memory we allocate ("block"); the runtime's private memory only holds a tag and a
// pointer to the block. Every DDI that receives a resource handle translates it to the block before calling down.
// DestroyResource puts the block in a pool (driver object stays alive); a later CreateResource with the same
// description takes it from the pool and schedules its contents to be set like a fresh buffer: zero (Parallels
// returns zero for new buffers, zerobuf_test) or the initial data. That write is done on the context thread before
// the next context call that could touch the buffer (draw, dispatch, copy, update, clear, discard, indirect).
//
// Must be the outermost layer: installed after every other hook, so all inner layers and the driver see blocks.
#pragma once
#include <mutex>
namespace bw {

static const UINT64 kTag = 0x5752504246554857ull;     // runtime private memory: [kTag][block*]
static const UINT64 kBlk = 0x4B4C4246555757ull;       // block header magic
struct Hdr { UINT64 magic; SIZE_T drvSize; void* rt; UINT width, bind, misc, stride, fmt, reused; };   // reused: given to a second runtime resource; the driver must never destroy it (driver error, measured)   // then driver data
struct Key { UINT width, bind, misc, stride, fmt; bool operator==(const Key& o) const { return !memcmp(this, &o, sizeof o); } };
struct KeyHash { size_t operator()(const Key& k) const { return (size_t)k.width * 2654435761u ^ k.bind * 97u ^ k.misc * 13u ^ k.stride ^ (size_t)k.fmt << 20; } };
struct Pending { BYTE* drv; UINT size; std::vector<BYTE> data; };   // data empty = zero fill

static volatile LONG g_on;                 // fix.txt "bufwrap"
static volatile LONG g_wrapped, g_reused, g_pooled, g_destroyed, g_fills, g_rtPatched, g_live;
static size_t g_poolBytes; static const size_t kPoolMax = 128u << 20; static const UINT kMaxWidth = 4u << 20;
static std::mutex g_lock;
static std::unordered_map<Key, std::vector<Hdr*>, KeyHash>* g_pool;
static std::vector<Pending>* g_pend; static volatile LONG g_pendN;

static std::vector<BYTE> g_zero;

static inline Hdr* HdrOf(BYTE* drv) { return (Hdr*)(drv - sizeof(Hdr)); }
// runtime handle -> driver handle (unchanged for everything we did not wrap)
static inline void* Tr(void* p) {
    if (p && *(const UINT64*)p == kTag) { BYTE* d = ((BYTE**)p)[1]; if (d && HdrOf(d)->magic == kBlk) return d; }
    return p;
}
static inline D3D10DDI_HRESOURCE Tr(D3D10DDI_HRESOURCE h) { h.pDrvPrivate = Tr(h.pDrvPrivate); return h; }

static bool Kind(const D3D11DDIARG_CREATERESOURCE* a, Key* k) {
    if (!a || a->ResourceDimension != D3D10DDIRESOURCE_BUFFER || a->Usage != D3D10_DDI_USAGE_DEFAULT || a->MapFlags) return false;
    if (!a->BindFlags || (a->BindFlags & ~(UINT)(D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS))) return false;
    if (a->MiscFlags & ~0x70u) return false;   // only DRAWINDIRECT_ARGS / ALLOW_RAW_VIEWS / STRUCTURED
    if (!a->pMipInfoList || a->MipLevels != 1 || a->ArraySize != 1) return false;
    k->width = a->pMipInfoList[0].TexelWidth; k->bind = a->BindFlags; k->misc = a->MiscFlags; k->stride = a->ByteStride; k->fmt = (UINT)a->Format;
    return k->width && k->width <= kMaxWidth;
}

// ---- device side
static PFND3D11DDI_CALCPRIVATERESOURCESIZE oCalc;
static PFND3D11DDI_CREATERESOURCE oCreate;
static PFND3D10DDI_DESTROYRESOURCE oDestroy;
static PFND3D11_1DDI_RESOURCEUPDATESUBRESOURCEUP oUpd;

// the runtime's private memory keeps the driver's size, so wrapped or not, it always fits (no Calc/Create pairing)
static SIZE_T APIENTRY Calc(D3D10DDI_HDEVICE hd, const D3D11DDIARG_CREATERESOURCE* a) { SIZE_T s = oCalc(hd, a); return s < 2 * sizeof(void*) ? 2 * sizeof(void*) : s; }
static void AddPending(BYTE* drv, UINT size, const void* init) {
    Pending p; p.drv = drv; p.size = size; if (init) p.data.assign((const BYTE*)init, (const BYTE*)init + size);
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_pend) g_pend = new std::vector<Pending>();
    g_pend->push_back(std::move(p)); InterlockedIncrement(&g_pendN);
}
static void APIENTRY Create(D3D10DDI_HDEVICE hd, const D3D11DDIARG_CREATERESOURCE* a, D3D10DDI_HRESOURCE h, D3D10DDI_HRTRESOURCE rt) {
    Key k = {}; bool w = g_on && Kind(a, &k);
    if (!w) { oCreate(hd, a, h, rt); return; }
    const void* init = (a->pInitialDataUP && a->pInitialDataUP[0].pSysMem) ? a->pInitialDataUP[0].pSysMem : nullptr;
    Hdr* hb = nullptr;
    {
        std::lock_guard<std::mutex> g(g_lock);
        if (g_pool) { auto it = g_pool->find(k); if (it != g_pool->end() && !it->second.empty()) { hb = it->second.back(); it->second.pop_back(); g_poolBytes -= k.width; } }
    }
    if (hb) {
        BYTE* drv = (BYTE*)(hb + 1);
        // the driver keeps the runtime resource handle it was created with: point it at the new one
        if (hb->rt != rt.handle) for (SIZE_T i = 0; i + sizeof(void*) <= hb->drvSize; i += sizeof(void*)) if (*(void**)(drv + i) == hb->rt) { *(void**)(drv + i) = rt.handle; InterlockedIncrement(&g_rtPatched); }
        hb->rt = rt.handle; hb->reused = 1;
        AddPending(drv, k.width, init);
        InterlockedIncrement(&g_reused);
    } else {
        SIZE_T ds = oCalc(hd, a);
        hb = (Hdr*)_aligned_malloc(sizeof(Hdr) + ds, 16);
        if (!hb) { oCreate(hd, a, h, rt); return; }   // out of memory: create unwrapped in the runtime memory (it has the driver size)
        memset(hb, 0, sizeof(Hdr)); hb->magic = kBlk; hb->drvSize = ds; hb->rt = rt.handle;
        hb->width = k.width; hb->bind = k.bind; hb->misc = k.misc; hb->stride = k.stride; hb->fmt = k.fmt;
        D3D10DDI_HRESOURCE hdrv; hdrv.pDrvPrivate = hb + 1;
        oCreate(hd, a, hdrv, rt);
        InterlockedIncrement(&g_wrapped);
    }
    ((UINT64*)h.pDrvPrivate)[0] = kTag; ((void**)h.pDrvPrivate)[1] = hb + 1;
    InterlockedIncrement(&g_live);
}
static void DropPending(BYTE* drv) {   // caller holds g_lock
    if (!g_pend) return;
    for (size_t i = 0; i < g_pend->size(); ) if ((*g_pend)[i].drv == drv) { g_pend->erase(g_pend->begin() + i); InterlockedDecrement(&g_pendN); } else ++i;
}
static void APIENTRY Destroy(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE h) {
    void* d = Tr(h.pDrvPrivate);
    if (d == h.pDrvPrivate) { oDestroy(hd, h); return; }
    Hdr* hb = HdrOf((BYTE*)d);
    ((UINT64*)h.pDrvPrivate)[0] = 0;
    InterlockedDecrement(&g_live);
    {
        std::lock_guard<std::mutex> g(g_lock);
        DropPending((BYTE*)d);
        if (hb->reused || (g_on && g_poolBytes + hb->width <= kPoolMax)) {
            if (!g_pool) g_pool = new std::unordered_map<Key, std::vector<Hdr*>, KeyHash>();
            Key k{ hb->width, hb->bind, hb->misc, hb->stride, hb->fmt };
            (*g_pool)[k].push_back(hb); g_poolBytes += hb->width; InterlockedIncrement(&g_pooled);
            return;
        }
    }
    D3D10DDI_HRESOURCE hdrv; hdrv.pDrvPrivate = d;
    oDestroy(hd, hdrv);
    _aligned_free(hb);
    InterlockedIncrement(&g_destroyed);
}

// ---- context side: give recycled buffers their "fresh" contents before anything can use them
static void Drain(D3D10DDI_HDEVICE hd) {
    if (!g_pendN) return;
    std::vector<Pending> v;
    { std::lock_guard<std::mutex> g(g_lock); if (g_pend) v.swap(*g_pend); g_pendN = 0; }
    for (auto& p : v) {
        const void* src = p.data.empty() ? nullptr : p.data.data();
        if (!src) { if (g_zero.size() < p.size) g_zero.assign(p.size, 0); src = g_zero.data(); }
        D3D10DDI_HRESOURCE hdrv; hdrv.pDrvPrivate = p.drv;
        oUpd(hd, hdrv, 0, nullptr, src, p.size, p.size, 0);
        InterlockedIncrement(&g_fills);
    }
}

// generic wrappers: drain first, translate resource handles
template <class Fn, int Id> struct D;
template <class... A, int Id> struct D<void(APIENTRY*)(D3D10DDI_HDEVICE, A...), Id> {
    static inline void(APIENTRY* o)(D3D10DDI_HDEVICE, A...);
    static void APIENTRY F(D3D10DDI_HDEVICE hd, A... a) { Drain(hd); o(hd, a...); }
};
template <class A, int Id> struct DT;   // first argument is a resource handle
template <class... A, int Id> struct DT<void(APIENTRY*)(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, A...), Id> {
    static inline void(APIENTRY* o)(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, A...);
    static void APIENTRY F(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, A... a) { Drain(hd); o(hd, Tr(r), a...); }
};
static PFND3D11_1DDI_RESOURCECOPYREGION oCopyRegion, oConvertRegion;
static PFND3D10DDI_RESOURCECOPY oCopy, oConvert;
static void APIENTRY CopyRegion(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE d, UINT ds, UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE s, UINT ss, const D3D10_DDI_BOX* b, UINT f) { Drain(hd); oCopyRegion(hd, Tr(d), ds, x, y, z, Tr(s), ss, b, f); }
static void APIENTRY ConvertRegion(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE d, UINT ds, UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE s, UINT ss, const D3D10_DDI_BOX* b, UINT f) { Drain(hd); oConvertRegion(hd, Tr(d), ds, x, y, z, Tr(s), ss, b, f); }
static void APIENTRY Copy(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE d, D3D10DDI_HRESOURCE s) { Drain(hd); oCopy(hd, Tr(d), Tr(s)); }
static void APIENTRY Convert(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE d, D3D10DDI_HRESOURCE s) { Drain(hd); oConvert(hd, Tr(d), Tr(s)); }
static void APIENTRY Upd(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, UINT s, const D3D10_DDI_BOX* b, const VOID* p, UINT rp, UINT dp, UINT f) { Drain(hd); oUpd(hd, Tr(r), s, b, p, rp, dp, f); }
static PFND3D11DDI_COPYSTRUCTURECOUNT oCopyCount;
static void APIENTRY CopyCount(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, UINT off, D3D11DDI_HUNORDEREDACCESSVIEW u) { Drain(hd); oCopyCount(hd, Tr(r), off, u); }
static PFND3D11_1DDI_DISCARD oDiscard;
static void APIENTRY Discard(D3D10DDI_HDEVICE hd, D3D11DDI_HANDLETYPE t, VOID* h, const D3D10_DDI_RECT* rc, UINT n) { Drain(hd); oDiscard(hd, t, t == D3D10DDI_HT_RESOURCE ? Tr(h) : h, rc, n); }
static PFND3D10DDI_SHADERRESOURCEVIEWREADAFTERWRITEHAZARD oSrvHaz;
static void APIENTRY SrvHaz(D3D10DDI_HDEVICE hd, D3D10DDI_HSHADERRESOURCEVIEW v, D3D10DDI_HRESOURCE r) { oSrvHaz(hd, v, Tr(r)); }
static PFND3D10DDI_RESOURCEREADAFTERWRITEHAZARD oResHaz;
static void APIENTRY ResHaz(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r) { oResHaz(hd, Tr(r)); }

// views: the argument struct carries the resource handle
template <class Fn> struct VC;
template <class A, class H, class HRT> struct VC<void(APIENTRY*)(D3D10DDI_HDEVICE, const A*, H, HRT)> {
    static inline void(APIENTRY* o)(D3D10DDI_HDEVICE, const A*, H, HRT);
    static void APIENTRY F(D3D10DDI_HDEVICE hd, const A* a, H h, HRT rt) { A c = *a; c.hDrvResource = Tr(c.hDrvResource); o(hd, &c, h, rt); }
};
template <class Fn> struct VS;
template <class A> struct VS<SIZE_T(APIENTRY*)(D3D10DDI_HDEVICE, const A*)> {
    static inline SIZE_T(APIENTRY* o)(D3D10DDI_HDEVICE, const A*);
    static SIZE_T APIENTRY F(D3D10DDI_HDEVICE hd, const A* a) { A c = *a; c.hDrvResource = Tr(c.hDrvResource); return o(hd, &c); }
};

template <class T> static void Sw(T& slot, T& orig, T mine) { if (slot && slot != mine) { orig = slot; slot = mine; } }
template <class F> static void Install(F* f) {
    Sw(f->pfnCalcPrivateResourceSize, oCalc, &Calc);
    Sw(f->pfnCreateResource, oCreate, &Create);
    Sw(f->pfnDestroyResource, oDestroy, &Destroy);
    Sw(f->pfnResourceUpdateSubresourceUP, oUpd, &Upd);
    Sw(f->pfnResourceCopyRegion, oCopyRegion, &CopyRegion);
    Sw(f->pfnResourceConvertRegion, oConvertRegion, &ConvertRegion);
    Sw(f->pfnResourceCopy, oCopy, &Copy);
    Sw(f->pfnResourceConvert, oConvert, &Convert);
    Sw(f->pfnCopyStructureCount, oCopyCount, &CopyCount);
    Sw(f->pfnDiscard, oDiscard, &Discard);
    Sw(f->pfnShaderResourceViewReadAfterWriteHazard, oSrvHaz, &SrvHaz);
    Sw(f->pfnResourceReadAfterWriteHazard, oResHaz, &ResHaz);
    { using T = DT<decltype(f->pfnDrawIndexedInstancedIndirect), 1>; Sw(f->pfnDrawIndexedInstancedIndirect, T::o, &T::F); }
    { using T = DT<decltype(f->pfnDrawInstancedIndirect), 2>; Sw(f->pfnDrawInstancedIndirect, T::o, &T::F); }
    { using T = DT<decltype(f->pfnDispatchIndirect), 3>; Sw(f->pfnDispatchIndirect, T::o, &T::F); }
    { using T = D<decltype(f->pfnDraw), 10>; Sw(f->pfnDraw, T::o, &T::F); }
    { using T = D<decltype(f->pfnDrawIndexed), 11>; Sw(f->pfnDrawIndexed, T::o, &T::F); }
    { using T = D<decltype(f->pfnDrawInstanced), 12>; Sw(f->pfnDrawInstanced, T::o, &T::F); }
    { using T = D<decltype(f->pfnDrawIndexedInstanced), 13>; Sw(f->pfnDrawIndexedInstanced, T::o, &T::F); }
    { using T = D<decltype(f->pfnDrawAuto), 14>; Sw(f->pfnDrawAuto, T::o, &T::F); }
    { using T = D<decltype(f->pfnDispatch), 15>; Sw(f->pfnDispatch, T::o, &T::F); }
    { using T = D<decltype(f->pfnClearUnorderedAccessViewUint), 16>; Sw(f->pfnClearUnorderedAccessViewUint, T::o, &T::F); }
    { using T = D<decltype(f->pfnClearUnorderedAccessViewFloat), 17>; Sw(f->pfnClearUnorderedAccessViewFloat, T::o, &T::F); }
    { using T = D<decltype(f->pfnClearView), 18>; Sw(f->pfnClearView, T::o, &T::F); }
    { using T = VC<decltype(f->pfnCreateShaderResourceView)>; Sw(f->pfnCreateShaderResourceView, T::o, &T::F); }
    { using T = VS<decltype(f->pfnCalcPrivateShaderResourceViewSize)>; Sw(f->pfnCalcPrivateShaderResourceViewSize, T::o, &T::F); }
    { using T = VC<decltype(f->pfnCreateUnorderedAccessView)>; Sw(f->pfnCreateUnorderedAccessView, T::o, &T::F); }
    { using T = VS<decltype(f->pfnCalcPrivateUnorderedAccessViewSize)>; Sw(f->pfnCalcPrivateUnorderedAccessViewSize, T::o, &T::F); }
}
}   // namespace bw
