// Run in an x64 VS developer shell, from the project root after xmake.
// cl /std:c++20 /O2 /MD /EHsc /Fobuild/ /Febuild/ tests/MenuComposition.cpp
//
// build\MenuComposition.exe
//
// Exercise the actual shader and compositor path on a hidden synthetic window.
// Read only our test texture. Desktop composition is verified separately.
#define LL_PLAT_C
#define NOMINMAX
#include "../src/Blur.cpp"
#include "../src/Graphics.cpp"
#include <cstdio>
using Microsoft::WRL::ComPtr;
namespace blur_effect {
int  bindGraphics(void*, void*, void**) { return -1; }
bool releaseGraphics(void*, void*) { return true; }
void logGraphics(std::string const& msg) { puts(msg.c_str()); }
} // namespace blur_effect
#define TEST(x)                                                                                                        \
    if (HRESULT hr = (x); FAILED(hr)) {                                                                                \
        printf("line %d: %08x\n", __LINE__, (unsigned)hr);                                                             \
        return 2;                                                                                                      \
    }
int main() {
    auto h = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"STATIC",
        L"",
        WS_POPUP,
        0,
        0,
        1427,
        880,
        0,
        0,
        GetModuleHandleW(0),
        0
    );
    if (!h) return 4;
    ComPtr<ID3D12Device>       gpu;
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC   qd{};
    TEST(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gpu)));
    TEST(gpu->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
    ComPtr<IDXGIFactory4> factory;
    TEST(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width            = 1427;
    sd.Height           = 880;
    sd.SampleDesc.Count = 1;
    sd.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferCount      = 3;
    sd.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<IDXGISwapChain3> game;
    TEST(factory->CreateSwapChainForHwnd(queue.Get(), h, &sd, nullptr, nullptr, &swap));
    TEST(swap.As(&game));
    DXGI_SWAP_CHAIN_DESC desc{};
    TEST(game->GetDesc(&desc));
    // Use a separate D3D11On12 context to simulate the renderer that supplies game frames.
    blur_effect::Foreground fg;
    TEST(fg.init(gpu.Get(), queue.Get(), desc));
    ComPtr<ID3D11DeviceContext1> ctx;
    TEST(fg.context.As(&ctx));
    D3D11_TEXTURE2D_DESC read{};
    fg.output->GetDesc(&read);
    read.Usage          = D3D11_USAGE_STAGING;
    read.BindFlags      = 0;
    read.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> cpu;

    blur_effect::queue    = queue;
    blur_effect::active   = true;
    blur_effect::acquired = true;
    // Start with twelve opaque frames before the white panel on the plate.
    // Inject two brief full-screen menu frames and one after switching to OreUI.
    for (unsigned f = 0; f < 421; ++f) {
        {
            ComPtr<ID3D12Resource> back;
            TEST(game->GetBuffer(game->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)));
            ComPtr<ID3D11Resource> view;
            D3D11_RESOURCE_FLAGS   flags{D3D11_BIND_RENDER_TARGET};
            TEST(fg.bridge->CreateWrappedResource(
                back.Get(),
                &flags,
                D3D12_RESOURCE_STATE_PRESENT,
                D3D12_RESOURCE_STATE_PRESENT,
                IID_PPV_ARGS(&view)
            ));
            ComPtr<ID3D11RenderTargetView> rtv;
            TEST(fg.device->CreateRenderTargetView(view.Get(), nullptr, &rtv));
            fg.bridge->AcquireWrappedResources(view.GetAddressOf(), 1);
            float plate[] =
                {blur_effect::plateR / 255.f, blur_effect::plateG / 255.f, blur_effect::plateB / 255.f, 1.f},
                  ui[] = {1, 1, 1, 1}, black[] = {0, 0, 0, 1};
            D3D11_RECT panel{0, 0, 200, 880};
            ctx->ClearRenderTargetView(rtv.Get(), f < 12 ? black : plate);
            ctx->ClearView(rtv.Get(), ui, &panel, 1);
            if (f == 40 || f == 41 || f == 80) ctx->ClearRenderTargetView(rtv.Get(), black);
            fg.bridge->ReleaseWrappedResources(view.GetAddressOf(), 1);
            ctx->Flush();
        }
        if (f < 70) blur_effect::nativeFrame(f < 30);
        else blur_effect::markOrePlate();
        UINT sync = 0, flags = DXGI_PRESENT_RESTART;
        if (f == 95) flags |= DXGI_PRESENT_DO_NOT_WAIT;
        blur_effect::onFrame(game.Get(), sync, flags);
        if (!blur_effect::layer) return 5;
        auto& live = *blur_effect::layer;
        if (live.surface) {
            if (f != 95 && (sync != 1 || flags != 0)) return 6;
            if (f == 95 && (sync != 0 || flags != (DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART))) return 7;
            if (!cpu) TEST(live.device->CreateTexture2D(&read, nullptr, &cpu));
        }
        TEST(game->Present(0, 0));
        TEST(fg.device->GetDeviceRemovedReason());
        if (live.surface) {
            auto interop =
                live.surface->drawing.as<ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop2>();
            TEST(interop->CopySurface(cpu.Get(), 0, 0, nullptr));
            D3D11_MAPPED_SUBRESOURCE pixels{};
            TEST(live.context->Map(cpu.Get(), 0, D3D11_MAP_READ, 0, &pixels));
            for (unsigned y = 0; y < 880; ++y) {
                auto row = (unsigned*)((char*)pixels.pData + pixels.RowPitch * y);
                for (unsigned x = 0; x < 1427; ++x) {
                    unsigned expected = f > 12 && x < 200 ? 0xffffffffu : 0x33333333u;
                    if (row[x] != expected) {
                        printf("Mismatch at %u,%u frame %u: %08x vs %08x\n", x, y, f, row[x], expected);
                        return 3;
                    }
                }
            }
            live.context->Unmap(cpu.Get(), 0);
        } else return 10;
        Sleep(2);
    }
    printf("checked %u pending frames with brief opaque transitions\n", blur_effect::layer->checks);
    if (blur_effect::layer->checks < 125) return 12;
    blur_effect::enterWorldFrame();
    UINT sync = 0, flags = DXGI_PRESENT_ALLOW_TEARING;
    blur_effect::onFrame(game.Get(), sync, flags);
    if (sync != 0 || flags != DXGI_PRESENT_ALLOW_TEARING || blur_effect::layer->surface) return 11;
    blur_effect::stopGraphics();
    DestroyWindow(h);
    puts("pipeline OK");
}
