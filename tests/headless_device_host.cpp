#define HEADLESS_HOST_TEST
#include "../native/headless_device.cpp"
#include <cassert>
int main() {
    using namespace headless;
    alignas(8) unsigned char sprite[0x240]{};
    constexpr char icon[] = "gfx/interface/icons/test.dds";
    *reinterpret_cast<const char**>(sprite + 0x90) = icon;
    *reinterpret_cast<u64*>(sprite + 0xa0) = sizeof(icon) - 1;
    *reinterpret_cast<u64*>(sprite + 0xa8) = sizeof(icon);
    *reinterpret_cast<int*>(sprite + 0xe0) = 1;
    assert(standalone_icon(sprite));
    for (auto offset : {0xd0, 0x154, 0x1e0, 0xe0}) {
        ++sprite[offset];
        assert(!standalone_icon(sprite));
        --sprite[offset];
    }
    *reinterpret_cast<const char**>(sprite + 0x90) = "gfx/interface/buttons/test.dds";
    assert(!standalone_icon(sprite));
    setup_factory();
    setup_device();
    IDXGIAdapter1* card = nullptr;
    DXGI_ADAPTER_DESC1 ad{};
    assert(factory.lpVtbl->EnumAdapters1(&factory, 0, &card) == S_OK);
    assert(card->lpVtbl->GetDesc1(card, &ad) == S_OK && ad.Description[0]);
    IDXGIAdapter* legacy = nullptr;
    IDXGIOutput* output = nullptr;
    UINT modes = 0;
    assert(factory.lpVtbl->EnumAdapters(&factory, 0, &legacy) == S_OK);
    assert(legacy->lpVtbl->EnumOutputs(legacy, 0, &output) == S_OK);
    assert(output->lpVtbl->GetDisplayModeList(output, DXGI_FORMAT_B8G8R8A8_UNORM, 0, &modes, nullptr) ==
               S_OK &&
           modes == 1);
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    D3D_FEATURE_LEVEL level{};
    assert(make_device(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 32, nullptr, 0, 7, &d, &level, &c) ==
           S_OK);
    assert(level == D3D_FEATURE_LEVEL_11_0 && d && c);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 8192;
    ID3D11Buffer* buffer = nullptr;
    assert(d->lpVtbl->CreateBuffer(d, &bd, nullptr, &buffer) == S_OK);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    auto r = reinterpret_cast<ID3D11Resource*>(buffer);
    assert(c->lpVtbl->Map(c, r, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped) == S_OK);
    assert(mapped.pData && mapped.RowPitch == 8192);
    std::memset(mapped.pData, 42, 8192);
    c->lpVtbl->Unmap(c, r, 0);
    assert(buffer->lpVtbl->Release(buffer) == 0);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 1280;
    sd.Height = 720;
    IDXGISwapChain1* out = nullptr;
    assert(factory.lpVtbl->CreateSwapChainForHwnd(&factory, nullptr, nullptr, &sd, nullptr, nullptr,
                                                  &out) == S_OK);
    ID3D11Texture2D* tex = nullptr;
    GUID id{};
    assert(out->lpVtbl->GetBuffer(out, 0, id, (void**)&tex) == S_OK);
    D3D11_TEXTURE2D_DESC td{};
    tex->lpVtbl->GetDesc(tex, &td);
    assert(td.Width == 1280 && td.Height == 720);
    ID3D11RenderTargetView* view = nullptr;
    assert(d->lpVtbl->CreateRenderTargetView(d, (ID3D11Resource*)tex, nullptr, &view) == S_OK);
    assert(tex->lpVtbl->Release(tex) == 1 && info[Live] == 2);
    c->lpVtbl->DrawIndexed(c, 3, 0, 0);
    assert(view->lpVtbl->Release(view) == 0);
    assert(out->lpVtbl->Present(out, 0, 0) == S_OK);
    assert(info[Live] == 0 && info[Draws] == 1 && info[Presents] == 1 && !info[Unsupported]);
    trim = true;
    D3D11_SUBRESOURCE_DATA data{};
    unsigned char initial[8192]{};
    data.pSysMem = initial;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    ID3D11Buffer *one = nullptr, *two = nullptr, *three = nullptr;
    auto create = [&](ID3D11Buffer** p) { assert(d->lpVtbl->CreateBuffer(d, &bd, &data, p) == S_OK); };
    create(&one);
    create(&two);
    assert(one == two && info[ReusedMesh] == 1);
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    create(&three);
    assert(three != one);
    assert(three->lpVtbl->Release(three) == 0);
    release_meshes();
    assert(one->lpVtbl->Release(one) == 1);
    assert(two->lpVtbl->Release(two) == 0 && !info[Live]);
    assert(!GetModuleHandleW(L"d3d11.dll") && !GetModuleHandleW(L"dxgi.dll"));
}
