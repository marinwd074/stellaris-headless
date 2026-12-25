// CPU-only metadata backend for the isolated 4.6.2 Windows simulation lab.
// No platform device, presentation surface, graphics queue or shader execution.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define CINTERFACE
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <atomic>
#include <new>
#include <type_traits>
#include <cstring>
#include <cstdint>
#include <cwchar>

namespace headless {
using u64 = uint64_t;
enum Counter {
    Enabled,
    Factory,
    Probe,
    Device,
    Chain,
    Presents,
    Allocated,
    Live,
    Maps,
    MapBytes,
    Unsupported,
    Dummy,
    Pumps,
    Quit,
    Draws,
    WindowArg,
    RealWindow,
    ImportsBound,
    WinPump,
    FirstError,
    Contexts,
    Buffers,
    Textures,
    Views,
    ShaderObjects,
    MiscObjects,
    SampleCount,
    SkippedVertices = 32,
    Deferred,
    OmittedFrames,
    ReusedMesh,
    MeshMiss,
    TrimActive,
    CatalogPasses = 43
};
static LONG dummy[64]{};
static bool trim;
static LONG* info = dummy;
static uintptr_t lab_image;
static bool capture;
// Optional, bounded sampling. Retain only offsets in the verified game image.
// Row 0 is the shared counter header. Timed runs never walk the stack.
static void sample(Counter kind, LONG ordinal) {
#ifndef HEADLESS_HOST_TEST
    if (!capture || ordinal % 53 != 1)
        return;
    LONG index = InterlockedIncrement(info + SampleCount);
    if (index >= 16383)
        return;
    void* frames[48];
    auto n = CaptureStackBackTrace(1, 48, frames, nullptr);
    auto row = info + (index + 1) * 32;
    row[0] = kind;
    int j = 1;
    for (int k = 0; k < n && j < 32; ++k) {
        auto rva = uintptr_t(frames[k]) - lab_image;
        if (rva >= 0x1000 && rva < 0x23fc000)
            row[j++] = LONG(rva);
    }
#endif
}
static void count(Counter c) {
    LONG ordinal = InterlockedIncrement(info + c);
    if (capture && (c == Draws || c == Maps || c == Presents || (c >= Buffers && c <= MiscObjects)))
        sample(c, ordinal);
}
static void unexpected(int code) {
    count(Unsupported);
    InterlockedCompareExchange(info + FirstError, code, 0);
}
static HRESULT failure(int code) {
    unexpected(code);
    return E_NOTIMPL;
}
static ID3D11Device dev;
static ID3D11DeviceContext1 ctx;
static IDXGIDevice dx;
static IDXGIAdapter1 adapter;
static IDXGIOutput monitor;
static IDXGIFactory2 factory;
static IDXGISwapChain1 chain;
static ID3DUserDefinedAnnotation annotation;
static DXGI_SWAP_CHAIN_DESC1 desc{};
static D3D11_TEXTURE2D_DESC back{};

template <class T> using Table = std::remove_const_t<std::remove_pointer_t<decltype(T::lpVtbl)>>;
template <class T> static Table<T> table{};
template <class T> static void singleton(T& object) {
    auto& t = table<T>;
    object.lpVtbl = &t;
    t.AddRef = [](T*) -> ULONG { return 2; };
    t.Release = [](T*) -> ULONG { return 1; };
    t.QueryInterface = [](T*, REFIID, void** out) -> HRESULT {
        *out = nullptr;
        return E_NOINTERFACE;
    };
}
struct Resource {
    void* methods;
    std::atomic<ULONG> refs{1};
    IUnknown* parent = nullptr;
    void* mapped = nullptr;
    bool static_mesh = false;
    UINT pitch = 0, rows = 1, depth = 1;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    // Descriptors follow the header. Shader and command handles need none.
    void unmap() {
        if (mapped)
            HeapFree(GetProcessHeap(), 0, mapped);
        mapped = nullptr;
    }
    ~Resource() {
        if (parent)
            parent->lpVtbl->Release(parent);
        unmap();
        InterlockedDecrement(info + Live);
    }
};
static Resource* res(void* p) {
    return static_cast<Resource*>(p);
}
template <class T> static HRESULT make(T** out, IUnknown* parent = nullptr, size_t extra = 0) {
    if (!out)
        return S_FALSE;
    auto storage = ::operator new(sizeof(Resource) + extra, std::nothrow);
    if (!storage)
        return E_OUTOFMEMORY;
    auto* r = new (storage) Resource;
    r->methods = &table<T>;
    if ((r->parent = parent))
        parent->lpVtbl->AddRef(parent);
    count(Allocated);
    if constexpr (std::is_same_v<T, ID3D11Buffer>)
        count(Buffers);
    else if constexpr (std::is_same_v<T, ID3D11Texture2D> || std::is_same_v<T, ID3D11Texture3D>)
        count(Textures);
    else if constexpr (requires { table<T>.GetResource; })
        count(Views);
    else if constexpr (!requires { table<T>.GetDesc; })
        count(ShaderObjects);
    else
        count(MiscObjects);
    count(Live);
    *out = reinterpret_cast<T*>(r);
    return S_OK;
}
template <class T, class D> static HRESULT describe(T** out, const D* d, void* parent = nullptr) {
    HRESULT hr = make(out, static_cast<IUnknown*>(parent), sizeof(D));
    if (hr == S_OK) {
        void* bytes = res(*out) + 1;
        if (d)
            std::memcpy(bytes, d, sizeof(D));
        else
            std::memset(bytes, 0, sizeof(D));
    }
    return hr;
}
template <class T> static void child() {
    auto& t = table<T>;
    t.QueryInterface = [](T*, REFIID, void** out) -> HRESULT {
        *out = nullptr;
        return E_NOINTERFACE;
    };
    t.AddRef = [](T* p) -> ULONG { return ++res(p)->refs; };
    t.Release = [](T* p) -> ULONG {
        auto r = res(p);
        ULONG left = --r->refs;
        if (!left) {
            r->~Resource();
            ::operator delete(r);
        }
        return left;
    };
    t.GetDevice = [](T*, ID3D11Device** out) { *out = &dev; };
    t.SetPrivateData = [](auto...) -> HRESULT { return S_OK; };
    if constexpr (requires { t.GetDesc; })
        t.GetDesc = [](T* p, auto* out) -> void { std::memcpy(out, res(p) + 1, sizeof(*out)); };
    if constexpr (requires { t.GetResource; })
        t.GetResource = [](T* p, ID3D11Resource** out) {
            auto parent = res(p)->parent;
            if (parent)
                parent->lpVtbl->AddRef(parent);
            *out = reinterpret_cast<ID3D11Resource*>(parent);
        };
    if constexpr (requires { t.GetType; })
        t.GetType = [](T* p, D3D11_RESOURCE_DIMENSION* out) { *out = res(p)->dim; };
}
static HRESULT texture(const D3D11_TEXTURE2D_DESC* d, ID3D11Texture2D** out) {
    auto hr = describe(out, d);
    if (hr == S_OK) {
        auto r = res(*out);
        r->dim = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
        r->pitch = d->Width * 16;
        r->rows = d->Height;
    }
    return hr;
}
static void setup_factory() {
    singleton(dx);
    singleton(adapter);
    singleton(factory);
    singleton(chain);
    singleton(monitor);
    auto& f = table<IDXGIFactory2>;
    auto& a = table<IDXGIAdapter1>;
    auto& s = table<IDXGISwapChain1>;
    table<IDXGIDevice>.GetParent = [](IDXGIDevice*, REFIID, void** out) -> HRESULT {
        *out = &adapter;
        return S_OK;
    };
    a.GetParent = [](IDXGIAdapter1*, REFIID, void** out) -> HRESULT {
        *out = &factory;
        return S_OK;
    };
    a.GetDesc = [](IDXGIAdapter1*, DXGI_ADAPTER_DESC* out) -> HRESULT {
        *out = {};
        wcscpy(out->Description, L"Stellaris CPU metadata");
        return S_OK;
    };
    a.GetDesc1 = [](IDXGIAdapter1*, DXGI_ADAPTER_DESC1* out) -> HRESULT {
        *out = {};
        wcscpy(out->Description, L"Stellaris CPU metadata");
        return S_OK;
    };
    f.EnumAdapters = [](IDXGIFactory2*, UINT i, IDXGIAdapter** out) -> HRESULT {
        *out = i ? nullptr : reinterpret_cast<IDXGIAdapter*>(&adapter);
        return i ? DXGI_ERROR_NOT_FOUND : S_OK;
    };
    a.EnumOutputs = [](IDXGIAdapter1*, UINT i, IDXGIOutput** out) -> HRESULT {
        *out = i ? nullptr : &monitor;
        return i ? DXGI_ERROR_NOT_FOUND : S_OK;
    };
    table<IDXGIOutput>.GetDisplayModeList = [](IDXGIOutput*, DXGI_FORMAT fmt, UINT, UINT* n,
                                               DXGI_MODE_DESC* m) -> HRESULT {
        if (m && !*n)
            return DXGI_ERROR_MORE_DATA;
        *n = 1;
        if (m)
            *m = {1280,
                  720,
                  {60, 1},
                  fmt,
                  DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE,
                  DXGI_MODE_SCALING_UNSPECIFIED};
        return S_OK;
    };
    table<IDXGIOutput>.GetDesc = [](IDXGIOutput*, DXGI_OUTPUT_DESC* out) -> HRESULT {
        *out = {};
        out->DesktopCoordinates = {0, 0, 1280, 720};
        return S_OK;
    };
    a.CheckInterfaceSupport = [](IDXGIAdapter1*, REFGUID, LARGE_INTEGER* ver) -> HRESULT {
        if (ver)
            ver->QuadPart = 0;
        return S_OK;
    };
    f.EnumAdapters1 = [](IDXGIFactory2*, UINT i, IDXGIAdapter1** out) -> HRESULT {
        *out = i ? nullptr : &adapter;
        return i ? DXGI_ERROR_NOT_FOUND : S_OK;
    };
    f.GetWindowAssociation = [](IDXGIFactory2*, HWND* out) -> HRESULT {
        *out = nullptr;
        return S_OK;
    };
    f.MakeWindowAssociation = [](auto...) -> HRESULT { return S_OK; };
    f.CreateSwapChainForHwnd = [](IDXGIFactory2*, IUnknown*, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                                  const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                  IDXGISwapChain1** out) -> HRESULT {
        count(Chain);
        if (w) {
            count(WindowArg);
            DWORD pid = 0;
            if (GetWindowThreadProcessId(w, &pid) && pid == GetCurrentProcessId())
                count(RealWindow);
        }
        desc = *d;
        back = {};
        back.Width = d->Width;
        back.Height = d->Height;
        back.MipLevels = back.ArraySize = 1;
        back.Format = d->Format;
        back.SampleDesc = d->SampleDesc;
        back.BindFlags = D3D11_BIND_RENDER_TARGET;
        *out = &chain;
        return S_OK;
    };
    s.GetDesc1 = [](IDXGISwapChain1*, DXGI_SWAP_CHAIN_DESC1* out) -> HRESULT {
        *out = desc;
        return S_OK;
    };
    s.GetBuffer = [](IDXGISwapChain1*, UINT, REFIID, void** out) -> HRESULT {
        return texture(&back, reinterpret_cast<ID3D11Texture2D**>(out));
    };
    s.Present = [](auto...) -> HRESULT {
        count(Presents);
        return S_OK;
    };
    s.Present1 = [](auto...) -> HRESULT {
        count(Presents);
        return S_OK;
    };
    s.SetFullscreenState = [](auto...) -> HRESULT { return S_OK; };
    s.GetContainingOutput = [](IDXGISwapChain1*, IDXGIOutput** out) -> HRESULT {
        *out = &monitor;
        return S_OK;
    };
    s.GetFullscreenState = [](IDXGISwapChain1*, BOOL* out, IDXGIOutput** target) -> HRESULT {
        if (out)
            *out = FALSE;
        if (target)
            *target = nullptr;
        return S_OK;
    };
    s.ResizeBuffers = [](IDXGISwapChain1*, UINT, UINT w, UINT h, DXGI_FORMAT, UINT) -> HRESULT {
        if (w)
            back.Width = desc.Width = w;
        if (h)
            back.Height = desc.Height = h;
        return S_OK;
    };
}

// CPU metadata holds no vertex or index contents. Share only exact, GPU-only
// static layouts. A map of such an entry invalidates the entire experiment.
static SRWLOCK mesh_lock = SRWLOCK_INIT;
static ID3D11Buffer* meshes[1024]{};
static void release_meshes() {
    AcquireSRWLockExclusive(&mesh_lock);
    for (auto& p : meshes)
        if (p) {
            p->lpVtbl->Release(p);
            p = nullptr;
        }
    ReleaseSRWLockExclusive(&mesh_lock);
}
static void setup_device() {
    singleton(dev);
    singleton(ctx);
    singleton(annotation);
    auto& note = table<ID3DUserDefinedAnnotation>;
    note.BeginEvent = [](auto...) -> INT { return -1; };
    note.EndEvent = [](auto...) -> INT { return -1; };
    note.SetMarker = [](auto...) -> void {};
    note.GetStatus = [](auto...) -> WINBOOL { return FALSE; };
    auto& t = table<ID3D11Device>;
    auto& c = table<ID3D11DeviceContext1>;
    t.QueryInterface = [](ID3D11Device*, REFIID id, void** out) -> HRESULT {
        *out = id.Data1 == 0x05008617 ? &dx : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    };
    c.QueryInterface = [](ID3D11DeviceContext1*, REFIID id, void** out) -> HRESULT {
        *out = id.Data1 == 0xb2daad8b   ? (void*)&annotation
               : id.Data1 == 0xbb2c6faa ? (void*)&ctx
                                        : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    };
    // D3D11 context 1 and optional annotation interface.
    t.GetImmediateContext = [](ID3D11Device*, ID3D11DeviceContext** out) {
        *out = reinterpret_cast<ID3D11DeviceContext*>(&ctx);
    };
    t.CreateDeferredContext = [](ID3D11Device*, UINT, ID3D11DeviceContext** out) -> HRESULT {
        count(Contexts);
        *out = reinterpret_cast<ID3D11DeviceContext*>(&ctx);
        return S_OK;
    };
    t.GetFeatureLevel = [](auto...) -> D3D_FEATURE_LEVEL { return D3D_FEATURE_LEVEL_11_0; };
    t.GetDeviceRemovedReason = [](auto...) -> HRESULT { return S_OK; };
    t.CheckMultisampleQualityLevels = [](ID3D11Device*, DXGI_FORMAT, UINT n, UINT* q) -> HRESULT {
        *q = n == 1;
        return S_OK;
    };
    t.CheckFormatSupport = [](ID3D11Device*, DXGI_FORMAT, UINT* f) -> HRESULT {
        *f = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
             D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_MIP;
        return S_OK;
    };
    t.CheckFeatureSupport = [](ID3D11Device*, D3D11_FEATURE, void* p, UINT n) -> HRESULT {
        std::memset(p, 0, n);
        return S_OK;
    };
    child<ID3D11Buffer>();
    child<ID3D11Texture2D>();
    child<ID3D11Texture3D>();
    t.CreateBuffer = [](ID3D11Device*, const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* data,
                        ID3D11Buffer** out) -> HRESULT {
        bool pool =
            trim && out && data && data->pSysMem && !d->CPUAccessFlags && !d->MiscFlags &&
            d->Usage <= D3D11_USAGE_IMMUTABLE &&
            (d->BindFlags == D3D11_BIND_VERTEX_BUFFER || d->BindFlags == D3D11_BIND_INDEX_BUFFER);
        auto& entry = meshes[(((d->ByteWidth * 2654435769u) >> 22) ^ d->BindFlags) & 1023u];
        if (pool) {
            AcquireSRWLockExclusive(&mesh_lock);
            if (entry && !std::memcmp(res(entry) + 1, d, sizeof(*d))) {
                entry->lpVtbl->AddRef(entry);
                *out = entry;
                count(ReusedMesh);
                ReleaseSRWLockExclusive(&mesh_lock);
                return S_OK;
            }
        }
        auto hr = describe(out, d);
        if (hr == S_OK) {
            auto r = res(*out);
            r->dim = D3D11_RESOURCE_DIMENSION_BUFFER;
            r->pitch = d->ByteWidth;
            if (pool) {
                count(MeshMiss);
                if (entry)
                    entry->lpVtbl->Release(entry);
                entry = *out;
                r->static_mesh = true;
                entry->lpVtbl->AddRef(entry);
            }
        }
        if (pool)
            ReleaseSRWLockExclusive(&mesh_lock);
        return hr;
    };
    t.CreateTexture2D = [](auto*, auto* d, auto*, auto** out) -> HRESULT { return texture(d, out); };
    t.CreateTexture3D = [](auto*, auto* d, auto*, auto** out) -> HRESULT {
        auto hr = describe(out, d);
        if (hr == S_OK) {
            auto r = res(*out);
            r->dim = D3D11_RESOURCE_DIMENSION_TEXTURE3D;
            r->pitch = d->Width * 16;
            r->rows = d->Height;
            r->depth = d->Depth;
        }
        return hr;
    };
#define VIEW(X)                                                                                        \
    child<ID3D11##X>();                                                                                \
    t.Create##X = [](auto*, auto* p, auto* d, auto** out) -> HRESULT { return describe(out, d, p); };
    VIEW(ShaderResourceView)
    VIEW(RenderTargetView)
    VIEW(DepthStencilView)
    VIEW(UnorderedAccessView)
#undef VIEW
#define STATE(X)                                                                                       \
    child<ID3D11##X>();                                                                                \
    t.Create##X = [](auto*, auto* d, auto** out) -> HRESULT { return describe(out, d); };
    STATE(SamplerState)
    STATE(BlendState)
    STATE(RasterizerState)
    STATE(DepthStencilState)
    STATE(Query)
#undef STATE
#define SHADER(X)                                                                                      \
    child<ID3D11##X##Shader>();                                                                        \
    t.Create##X##Shader = [](auto*, auto*, auto, auto*, auto** out) -> HRESULT { return make(out); };
    SHADER(Vertex)
    SHADER(Pixel)
    SHADER(Geometry)
    SHADER(Hull)
    SHADER(Domain)
    SHADER(Compute)
#undef SHADER
    child<ID3D11InputLayout>();
    child<ID3D11CommandList>();
    t.CreateInputLayout = [](auto*, auto*, auto, auto*, auto, auto** out) -> HRESULT {
        return make(out);
    };
    c.FinishCommandList = [](auto*, auto, auto** out) -> HRESULT { return make(out); };
    c.GetDevice = [](auto*, ID3D11Device** out) -> void { *out = &dev; };
    c.Map = [](ID3D11DeviceContext1*, ID3D11Resource* p, UINT, D3D11_MAP, UINT,
               D3D11_MAPPED_SUBRESOURCE* out) -> HRESULT {
        auto r = res(p);
        if (r->static_mesh)
            return failure(16);
        auto bytes = u64(r->pitch) * r->rows * r->depth;
        if (!bytes || bytes > (256ull << 20) || r->mapped || !out)
            return failure(14);
        r->mapped = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
        if (!r->mapped)
            return E_OUTOFMEMORY;
        *out = {r->mapped, r->pitch, r->pitch * r->rows};
        count(Maps);
        InterlockedExchangeAdd(info + MapBytes, LONG(bytes >> 10));
        return S_OK;
    };
    c.Unmap = [](ID3D11DeviceContext1*, ID3D11Resource* p, UINT) {
        auto r = res(p);
        if (r->mapped)
            r->unmap();
        else
            unexpected(15);
    };
    c.GetData = [](ID3D11DeviceContext1*, ID3D11Asynchronous*, void* p, UINT n, UINT) -> HRESULT {
        if (p)
            std::memset(p, 0, n);
        return S_OK;
    };
    c.GetType = [](auto...) -> D3D11_DEVICE_CONTEXT_TYPE { return D3D11_DEVICE_CONTEXT_IMMEDIATE; };
    c.GetContextFlags = [](auto...) -> UINT { return 0; };
    c.SetPrivateData = [](auto...) -> HRESULT { return S_OK; };
    // Only stateless graphics submissions may be discarded.
#define DROP(n) c.n = [](auto...) -> void {};
#define DRAW(n) c.n = [](auto...) -> void { count(Draws); };
    DRAW(Draw)
    DRAW(DrawIndexed)
    DRAW(DrawInstanced)
    DRAW(DrawIndexedInstanced)
    DRAW(DrawAuto)
    DRAW(DrawIndexedInstancedIndirect)
    DRAW(DrawInstancedIndirect)
    DROP(Begin)
    DROP(End)
    DROP(SetPredication)
    DROP(Dispatch)
    DROP(DispatchIndirect)
    DROP(IASetInputLayout)
    DROP(IASetIndexBuffer)
    DROP(IASetVertexBuffers)
    DROP(IASetPrimitiveTopology)
    DROP(OMSetRenderTargets)
    DROP(OMSetRenderTargetsAndUnorderedAccessViews)
    DROP(OMSetDepthStencilState)
    DROP(OMSetBlendState)
    DROP(SOSetTargets)
    DROP(RSSetState)
    DROP(RSSetViewports)
    DROP(RSSetScissorRects)
    DROP(CopySubresourceRegion)
    DROP(CopyResource)
    DROP(CopyStructureCount)
    DROP(UpdateSubresource)
    DROP(ClearRenderTargetView)
    DROP(ClearUnorderedAccessViewUint)
    DROP(ClearUnorderedAccessViewFloat)
    DROP(ClearDepthStencilView)
    DROP(GenerateMips)
    DROP(SetResourceMinLOD)
    DROP(ResolveSubresource)
    DROP(ExecuteCommandList)
    DROP(ClearState)
    DROP(Flush)
    DROP(CSSetUnorderedAccessViews)
    DROP(DiscardResource)
    DROP(DiscardView)
    DROP(ClearView)
    DROP(DiscardView1)
    DROP(CopySubresourceRegion1)
    DROP(UpdateSubresource1)
#define STAGE(X)                                                                                       \
    DROP(X##SetShader)                                                                                 \
    DROP(X##SetShaderResources)                                                                        \
    DROP(X##SetConstantBuffers)                                                                        \
    DROP(X##SetSamplers)                                                                               \
    DROP(X##SetConstantBuffers1)
    STAGE(VS)
    STAGE(PS)
    STAGE(GS)
    STAGE(DS)
    STAGE(CS)
    STAGE(HS)
#undef STAGE
#undef DRAW
#undef DROP
}
static HRESULT WINAPI make_factory(REFIID, void** out) {
    count(Factory);
    *out = &factory;
    return S_OK;
}
static HRESULT WINAPI make_device(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT flags,
                                  const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device** output,
                                  D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    count(flags ? Device : Probe);
    if (level)
        *level = D3D_FEATURE_LEVEL_11_0;
    if (output)
        *output = &dev;
    if (context)
        dev.lpVtbl->GetImmediateContext(&dev, context);
    return S_OK;
}

static bool standalone_icon(const unsigned char* p) {
    // The UI also uses eager loads to register shared fallback textures.
    // Restrict lazy loading to the leaf icon directory, with no secondary
    // texture, animation, sprite sheet or mask.
    constexpr char prefix[] = "gfx/interface/icons/";
    u64 length = *reinterpret_cast<const u64*>(p + 0xa0);
    if (length < sizeof(prefix) || length > *reinterpret_cast<const u64*>(p + 0xa8) ||
        *reinterpret_cast<const u64*>(p + 0xd0) || *reinterpret_cast<const int*>(p + 0xe0) != 1 ||
        *reinterpret_cast<const int*>(p + 0x154) || *reinterpret_cast<const u64*>(p + 0x1e0))
        return false;
    auto name = *reinterpret_cast<const char* const*>(p + 0x90);
    return name && !memcmp(name, prefix, sizeof(prefix) - 1);
}

#ifndef HEADLESS_HOST_TEST
// The SDL catalogue task has no result. Its owner still registers the
// entries and retains the independent open-on-use path.
static void defer_catalog(void*) {
    count(CatalogPasses);
}
static bool catalog_task(u64 image) {
    auto slot = reinterpret_cast<void**>(image + 0x2776718);
    if (slot[-1] != (void*)(image + 0x1cc82c0) || slot[0] != (void*)(image + 0x1cc81b0) ||
        slot[1] != (void*)(image + 0x1cc81a0) ||
        std::memcmp((void*)(image + 0x1cc81da), "\x80\x7b\x04\xff\x0f\x84\xd4\x00\x00\x00", 10) ||
        std::memcmp((void*)(image + 0x1cc8210), "\x48\x8b\x7b\x38\x48\x8d\x4f\x10\xe8\x13\x93\x00\x00",
                    13) ||
        std::memcmp((void*)(image + 0x1cc82b8), "\x48\x83\xc4\x40\x5b\xc3", 6))
        return false;
    DWORD old = 0, unused = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old))
        return false;
    InterlockedExchangePointer(slot, (void*)defer_catalog);
    return VirtualProtect(slot, sizeof(*slot), old, &unused);
}

// 4.6.2 old GUI. Only the bulk worker uses these paths. The loading screen
// is initialized synchronously and keeps its original resources.
static thread_local void* bulk_sprite;
static void init_sprite(void* sprite, void* manager) {
    auto original = reinterpret_cast<void (*)(void*, void*)>(lab_image + 0x1dedad0);
    auto caller = uintptr_t(__builtin_return_address(0)) - lab_image;
    void* saved = bulk_sprite;
    bulk_sprite = caller == 0x1dcdf90 ? sprite : nullptr;
    original(sprite, manager);
    bulk_sprite = saved;
}

static void sprite_vertices(void* sprite) {
    auto p = static_cast<unsigned char*>(sprite);
    if (sprite == bulk_sprite && uintptr_t(__builtin_return_address(0)) == lab_image + 0x1dedd0d &&
        !*reinterpret_cast<void**>(p + 0x118) && p[0x138] == 1) {
        // Use the native deferred texture path for unloaded standalone textures.
        // Leave sprite sheets and animated entries on their existing path.
        if (!p[0x230] && *reinterpret_cast<int*>(p + 0x1f0) == -1 && standalone_icon(p)) {
            p[0x230] = 1;
            count(Deferred);
        }
        // The constructor starts dirty. No vertex upload is pending in the
        // CPU backend. Leave later explicit buffer creation on the native path.
        p[0x138] = 0;
        *reinterpret_cast<float*>(p + 0x120) = -1.0f;
        count(SkippedVertices);
        return;
    }
    reinterpret_cast<void (*)(void*)>(lab_image + 0x1deba00)(sprite);
}

// Instrument only. Restoring the scene renderer is unsafe with lean assets.
void reload_stage(unsigned stage) {
    InterlockedExchange(info + 51, LONG(stage));
    InterlockedIncrement(info + 51 + stage);
}
void reload_block(unsigned reason) {
    InterlockedOr(info + 63, LONG(reason));
}
static void omit_frame(uintptr_t idler, bool) {
    if (info[51] && info[51] < 7)
        InterlockedIncrement(info + 59);
    count(OmittedFrames);
    if (idler && *(unsigned char*)(idler + 0x594))
        Sleep(1);
}
bool owns_render_slot(uint64_t value) {
    return trim && value == uintptr_t(omit_frame);
}

static bool trim_startup(u64 image) {
    // Only these three data slots in the lab process. Validate the type, both
    // original sprite methods, destructor path, and draw method before changing any.
    auto init = (void**)(image + 0x278b3f0);
    auto vertex = (void**)(image + 0x278b4b8);
    auto draw = (void**)(image + 0x259ddd0);
    if (*init != (void*)(image + 0x1dedad0) || *vertex != (void*)(image + 0x1deba00) ||
        vertex[-1] != (void*)(image + 0x1deb9d0) || *draw != (void*)(image + 0xa3b140) ||
        std::memcmp((void*)(image + 0x1dcdf8d), "\xff\x50\x38", 3) ||
        std::memcmp((void*)(image + 0x1dedd07), "\xff\x90\x00\x01\x00\x00", 6))
        return false;
    DWORD a = 0, b = 0, unused = 0;
    if (!VirtualProtect(init, 0xd0, PAGE_READWRITE, &a))
        return false;
    if (!VirtualProtect(draw, sizeof(void*), PAGE_READWRITE, &b)) {
        VirtualProtect(init, 0xd0, a, &unused);
        return false;
    }
    InterlockedExchangePointer(init, (void*)init_sprite);
    InterlockedExchangePointer(vertex, (void*)sprite_vertices);
    InterlockedExchangePointer(draw, (void*)omit_frame);
    bool ok = VirtualProtect(draw, sizeof(void*), b, &unused);
    return VirtualProtect(init, 0xd0, a, &unused) && ok;
}
// Fixed imports of the exact Steam image checked by the lab. Never change
// platform DLLs. No arbitrary symbol, process, address or code parameters.
static bool bind_graphics(u64 image) {
    if (std::memcmp((void*)(image + 0x1eba459), "\xff\x15\x01\x40\x54\x00", 6) ||
        std::memcmp((void*)(image + 0x1eba77d), "\xff\x15\x75\x3c\x54\x00", 6) ||
        std::memcmp((void*)(image + 0x1eb4e83), "\xff\x15\x6f\x95\x54\x00", 6) ||
        std::memcmp((void*)(image + 0x1f838e0), "\x48\x89\x6c\x24\x20\x41\x56\x48", 8) ||
        std::memcmp((void*)(image + 0x1ef71e0), "\xc2\x00\x00", 3))
        return false;
    auto f = reinterpret_cast<void**>(image + 0x23fe460);
    auto d = reinterpret_cast<void**>(image + 0x23fe3f8);
    auto factory_api = GetModuleHandleW(L"dxgi.dll"), device_api = GetModuleHandleW(L"d3d11.dll");
    if (!factory_api || !device_api || *f != (void*)GetProcAddress(factory_api, "CreateDXGIFactory1") ||
        *d != (void*)GetProcAddress(device_api, "D3D11CreateDevice"))
        return false;
    setup_factory();
    setup_device();
    DWORD old = 0, unused = 0;
    // Both slots are on one page in this build.
    if (!VirtualProtect(d, 0x70, PAGE_READWRITE, &old))
        return false;
    InterlockedExchangePointer(d, (void*)make_device);
    InterlockedExchangePointer(f, (void*)make_factory);
    return VirtualProtect(d, 0x70, old, &unused);
}
bool start(u64 image, DWORD owner) {
    if (!owner || !wcsstr(GetCommandLineW(), L"\\work\\native\\runs\\") ||
        !wcsstr(GetCommandLineW(), L"-dx11"))
        return false;
    wchar_t name[96];
    swprintf(name, 96, L"Local\\StellarisCpuLab_%lu_%lu", owner, GetCurrentProcessId());
    auto section = OpenFileMappingW(FILE_MAP_WRITE, FALSE, name);
    if (!section)
        return false;
    auto p = (LONG*)MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 2u << 20);
    CloseHandle(section);
    if (!p)
        return false;
    // Refuse legacy controllers requesting script rewrites before touching game state.
    if (p[41] || p[50] || p[62] || p[31] != 462 || p[30] != LONG(owner) || p[29] != LONG(GetCurrentProcessId())) {
        UnmapViewOfFile(p);
        return false;
    }
    lab_image = image;
    capture = p[28] == 1;
    trim = p[27] == 1;
    info = p;
    if (*reinterpret_cast<void**>(image + 0x2b21568))
        info[WinPump] = 1;
    if (!SetEnvironmentVariableA("SDL_VIDEODRIVER", "dummy") || !bind_graphics(image)) {
        unexpected(100);
        return false;
    }
    if (trim) {
        if (!trim_startup(image)) {
            unexpected(101);
            return false;
        }
        count(TrimActive);
    }
    if (p[42] == 1 && (!trim || !catalog_task(image))) {
        unexpected(103);
        return false;
    }
    count(Enabled);
    return true;
}
void driver(bool is_dummy) {
    count(is_dummy ? Dummy : WinPump);
}
void pump() {
    count(Pumps);
}
void shutdown(u64 image) {
    if (trim)
        release_meshes();
    if (!info[Dummy] || !info[Pumps])
        return;
    if (*(void**)(image + 0x23fe460) == (void*)make_factory &&
        *(void**)(image + 0x23fe3f8) == (void*)make_device)
        count(ImportsBound);
    // The normal SDL event queue is independent of a native HWND.
    alignas(8) unsigned int e[16] = {0x100}; // SDL_QUIT
    auto push = reinterpret_cast<int (*)(void*)>(image + 0x1f838e0);
    InterlockedExchange(info + Quit, push(e));
}
#endif
} // namespace headless
