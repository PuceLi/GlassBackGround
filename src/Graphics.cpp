#ifdef LL_PLAT_C
#include <atomic>
#include <format>
#include <memory>
#include <string>


#include "Blur.h"
#include "MenuPlate.h"

#include <d3d11_4.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <mutex>
#include <wrl/client.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "D3DCompiler.lib")
#pragma comment(lib, "user32.lib")

namespace blur_effect {
int  bindGraphics(void*, void*, void**);
bool releaseGraphics(void*, void*);
void logGraphics(std::string const&);
namespace {
using Microsoft::WRL::ComPtr;
using Present  = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using Present1 = HRESULT(WINAPI*)(IDXGISwapChain1*, UINT, UINT, DXGI_PRESENT_PARAMETERS const*);
using Execute  = void(WINAPI*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
Present          present{};
Present1         present1{};
Execute          execute{};
std::atomic_bool active{}, failed{};
enum class MenuPass { None, Plate, Home, World, Ore };
std::atomic<MenuPass>      menu{MenuPass::None};
std::mutex                 graphicsLock, queueLock;
ComPtr<ID3D12CommandQueue> queue;
std::atomic_bool           acquired{};
thread_local bool          internal{};


// Only the game surface enters this shader. Windows owns the live backdrop.
constexpr char shader[] = R"(
Texture2D source:register(t0);
float4 vs(uint id:SV_VertexID):SV_Position {
    return float4(id==2?3:-1,id==1?3:-1,0,1);
}
float4 ps(float4 pos:SV_Position):SV_Target {
    float3 c=source.Load(int3(pos.xy,0)).rgb;
    // For neutral UI, source = grey * alpha + plate * (1-alpha).
    const float3 plate = float3(PLATE_R,PLATE_G,PLATE_B) / 255.0;
    float3 delta = c - plate;
    if (max(max(abs(delta.r), abs(delta.g)), abs(delta.b)) < 1.51/255.0) discard;
    float t = (c.b-c.r)/(plate.b-plate.r);
    float error = abs((c.g-c.r) - t*(plate.g-plate.r));
    float match = (1-smoothstep(1.05/255.0,2.1/255.0,error))
                * (1-smoothstep(1.01,1.09,t));
    // Reject colours that cannot be produced by a valid premultiplied blend.
    float excess = max(t*plate.r-c.r, c.r+t*(1-plate.r)-1);
    match *= 1-smoothstep(.022,.065,excess);
    t = saturate(t)*match;
    float a = 1-t;
    clip(a-.003);
    // Composite the original 20% white acrylic tint into the same surface. Premultiplied source-over keeps all four edges on the same surface.
    return float4(clamp(c-t*plate,0,a),a) + (0.2*t);
}
// An occasional second pass counts opaque pixels only. It writes the same value as the normal pass and never transfers a frame to the CPU.
float4 probe(float4 pos:SV_Position):SV_Target {
    float4 c = ps(pos);
    clip(c.a-.98);
    return c;
}
)";
#define CHECK_DX(call)                                                                  \
    do {                                                                                \
        HRESULT hr_ = (call);                                                           \
        if (FAILED(hr_)) {                                                              \
            logGraphics(std::format("DX line {}: {:#x}", __LINE__, unsigned(hr_)));     \
            return hr_;                                                                 \
        }                                                                               \
    } while (false)
struct Foreground {
    ComPtr<ID3D11Device>             device;
    ComPtr<ID3D11DeviceContext>      context;
    ComPtr<ID3D11On12Device>         bridge;
    ComPtr<ID3D11Texture2D>          output;
    ComPtr<ID3D11RenderTargetView>   rtv;
    std::shared_ptr<MenuSurface>     surface;
    ComPtr<ID3D11Texture2D>          copy;
    ComPtr<ID3D11ShaderResourceView> view;
    ComPtr<ID3D11VertexShader>       vs;
    ComPtr<ID3D11PixelShader>        ps, probeShader;
    unsigned                         oreFrames{};
    bool                             pendingProbe{};
    UINT                             width{}, height{};
    DXGI_FORMAT                      format{};
    HWND                             window{};
    ComPtr<ID3D11RasterizerState>    raster;
    ComPtr<ID3D11Query>              coverage;
    bool                             checking{};
    unsigned                         checks{}, opaqueFrames{};
    bool                             awaitingHome{};
    static constexpr float           tint[4]{.2f, .2f, .2f, .2f};
    HRESULT
    init(ID3D12Device* gpu, ID3D12CommandQueue* direct, DXGI_SWAP_CHAIN_DESC const& desc) {
        width  = desc.BufferDesc.Width;
        height = desc.BufferDesc.Height;
        format = desc.BufferDesc.Format;
        window = desc.OutputWindow;
        IUnknown* queues[]{direct};
        CHECK_DX(D3D11On12CreateDevice(
            gpu,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr,
            0,
            queues,
            1,
            0,
            &device,
            &context,
            nullptr
        ));
        CHECK_DX(device.As(&bridge));
        // Composition may access the immediate context while the game builds the next frame. Protect only our private D3D11On12 device.
        ComPtr<ID3D11Multithread> protection;
        CHECK_DX(context.As(&protection));
        protection->SetMultithreadProtected(TRUE);
        // The full-screen pass has no back faces. Do not rely on the default winding.
        D3D11_RASTERIZER_DESC rs{};
        rs.FillMode        = D3D11_FILL_SOLID;
        rs.CullMode        = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        rs.ScissorEnable   = TRUE;
        CHECK_DX(device->CreateRasterizerState(&rs, &raster));
        D3D11_QUERY_DESC query{D3D11_QUERY_OCCLUSION, 0};
        CHECK_DX(device->CreateQuery(&query, &coverage));
        D3D11_TEXTURE2D_DESC tex{};
        tex.Width     = width;
        tex.Height    = height;
        tex.MipLevels = tex.ArraySize = tex.SampleDesc.Count = 1;
        tex.Format                                           = format;
        tex.BindFlags                                        = D3D11_BIND_SHADER_RESOURCE;
        CHECK_DX(device->CreateTexture2D(&tex, nullptr, &copy));
        CHECK_DX(device->CreateShaderResourceView(copy.Get(), nullptr, &view));
        tex.Format    = DXGI_FORMAT_B8G8R8A8_UNORM;
        tex.BindFlags = D3D11_BIND_RENDER_TARGET;
        CHECK_DX(device->CreateTexture2D(&tex, nullptr, &output));
        CHECK_DX(device->CreateRenderTargetView(output.Get(), nullptr, &rtv));
        auto             r = std::to_string(plateR), g = std::to_string(plateG), b = std::to_string(plateB);
        D3D_SHADER_MACRO defines[]{
            {"PLATE_R", r.c_str()},
            {"PLATE_G", g.c_str()},
            {"PLATE_B", b.c_str()},
            {nullptr,   nullptr  }
        };
        ComPtr<ID3DBlob> v, p;
        CHECK_DX(D3DCompile(shader, sizeof(shader) - 1, nullptr, defines, nullptr, "vs", "vs_5_0", 0, 0, &v, nullptr));
        CHECK_DX(D3DCompile(shader, sizeof(shader) - 1, nullptr, defines, nullptr, "ps", "ps_5_0", 0, 0, &p, nullptr));
        CHECK_DX(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs));
        CHECK_DX(device->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps));
        ComPtr<ID3DBlob> probe;
        CHECK_DX(
            D3DCompile(shader, sizeof(shader) - 1, nullptr, defines, nullptr, "probe", "ps_5_0", 0, 0, &probe, nullptr)
        );
        CHECK_DX(device->CreatePixelShader(probe->GetBufferPointer(), probe->GetBufferSize(), nullptr, &probeShader));
        return S_OK;
    }
    HRESULT wrap(IDXGISwapChain3* chain, ID3D11Resource** result) {
        ComPtr<ID3D12Resource> buffer;
        CHECK_DX(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)));
        D3D11_RESOURCE_FLAGS f{};
        // The game buffer is already in PRESENT when the hook runs.
        CHECK_DX(bridge->CreateWrappedResource(
            buffer.Get(),
            &f,
            D3D12_RESOURCE_STATE_PRESENT,
            D3D12_RESOURCE_STATE_PRESENT,
            IID_PPV_ARGS(result)
        ));
        return S_OK;
    }

    HRESULT draw(IDXGISwapChain3* game, MenuPass pass, bool resizing) {
        bool ore = pass == MenuPass::Ore;
        if (pass != MenuPass::Home) awaitingHome = false;
        // Start with just live acrylic before the first asynchronous query. On resize the previous, already validated surface stays on screen.
        if (!surface && !checking && !resizing && pass == MenuPass::Home) {
            context->ClearRenderTargetView(rtv.Get(), tint);
            context->Flush();
            CHECK_DX(showBackdrop(window, output.Get(), surface));
            checks       = 0;
            awaitingHome = true;
            logGraphics(std::format("Layered acrylic before first menu frame ({}x{})", width, height));
        }
        // Count pixels surviving the colour key, never read back image data.
        if (checking) {
            UINT64  pixels{};
            HRESULT status = context->GetData(coverage.Get(), &pixels, sizeof pixels, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            CHECK_DX(status);
            // The query describes the pending menu texture. Never overwrite it or block the render thread while the GPU is still working.
            if (status == S_FALSE) return S_OK;
            checking = false;
            if (pendingProbe) {
                logGraphics(
                    std::format(
                        "OreUI: {:.1f}% of pixels expose the backdrop (alpha below 98%)",
                        100.0 * (1.0 - double(pixels) / (double(width) * height))
                    )
                );
                pendingProbe = false;
            }
            if (checks == 0 || checks == 6)
                logGraphics(std::format("Menu foreground: {} / {} pixels", pixels, width * height));
            ++checks;
            bool opaque  = pixels >= UINT64(width) * height * 999 / 1000;
            opaqueFrames = opaque ? opaqueFrames + 1 : 0;
            // The very first game buffers can contain a panorama with a few transparent pixels. Wait for the menu plate, even at high FPS.
            if (awaitingHome) {
                // A custom UI pack may really cover the entire menu. Do not leave it hidden indefinitely if no transparent plate appears.
                if (pixels < UINT64(width) * height * 95 / 100 || checks >= 60) awaitingHome = false;
            }
            if (!awaitingHome && (!opaque || opaqueFrames > 5)) {
                // Zero coverage is the transparent part of a menu fade. Keep the same host brush alive and let just the controls fade.
                bool first = !surface;
                CHECK_DX(showBackdrop(window, output.Get(), surface));
                if (first) logGraphics(std::format("Layered acrylic + drawing surface ({}x{})", width, height));
            }
        }
        ComPtr<ID3D11Resource> input;
        CHECK_DX(wrap(game, &input));
        bridge->AcquireWrappedResources(input.GetAddressOf(), 1);
        context->CopyResource(copy.Get(), input.Get());

        D3D11_VIEWPORT vp{0, 0, float(width), float(height), 0, 1};
        context->ClearRenderTargetView(rtv.Get(), tint);
        context->RSSetState(raster.Get());
        D3D11_RECT bounds{0, 0, LONG(width), LONG(height)};
        context->RSSetScissorRects(1, &bounds);
        context->RSSetViewports(1, &vp);
        context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(ps.Get(), nullptr, 0);
        context->PSSetShaderResources(0, 1, view.GetAddressOf());
        oreFrames    = ore ? oreFrames + 1 : 0;
        pendingProbe = oreFrames == 4 || oreFrames == 24 || oreFrames == 60;
        if (pendingProbe) {
            context->Draw(3, 0);
            context->PSSetShader(probeShader.Get(), nullptr, 0);
        }
        context->Begin(coverage.Get());
        context->Draw(3, 0);
        context->End(coverage.Get());
        checking = true;
        context->ClearState();
        bridge->ReleaseWrappedResources(input.GetAddressOf(), 1);
        input.Reset();
        context->Flush();
        return S_OK;
    }
};
std::unique_ptr<Foreground> layer;
void                        onFrame(IDXGISwapChain* chain, UINT& sync, UINT& flags) {
    if (internal || !active || failed || (flags & DXGI_PRESENT_TEST)) return;
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(chain->GetDesc(&d)) || !d.OutputWindow || !d.BufferDesc.Width || !d.BufferDesc.Height) return;
    std::lock_guard lock(graphicsLock);
    if (!active) return;
    auto pass = menu.exchange(MenuPass::None);
    // A new scene may use a different UI stack. Never leave a stale foreground covering it indefinitely. Ignore isolated extra presents and lost focus.
    static unsigned unclaimed{};
    if (pass == MenuPass::None) {
        if (!layer || GetForegroundWindow() != d.OutputWindow || IsIconic(d.OutputWindow)) {
            unclaimed = 0;
            return;
        }
        if (++unclaimed < 8) return;
    }
    unclaimed = 0;
    if (pass != MenuPass::Plate && pass != MenuPass::Home && pass != MenuPass::Ore) {
        if (layer && d.OutputWindow == layer->window) {
            if (layer->surface || layer->checking) {
                hideBackdrop();
                logGraphics(pass == MenuPass::World ? "World owns the foreground" : "Released inactive UI layer");
            }
            layer->surface.reset();
            layer->checking     = false;
            layer->opaqueFrames = 0;
            layer->awaitingHome = false;
            layer->oreFrames    = 0;
        }
        return;
    }
    ComPtr<ID3D12CommandQueue> direct;
    {
        std::lock_guard guard(queueLock);
        direct = queue;
    }
    if (!direct) return;
    ComPtr<ID3D12Device>    gpu, other;
    ComPtr<IDXGISwapChain3> game;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&gpu))) || FAILED(direct->GetDevice(IID_PPV_ARGS(&other)))
        || gpu.Get() != other.Get() || FAILED(chain->QueryInterface(IID_PPV_ARGS(&game))))
        return;
    internal   = true;
    HRESULT hr = S_OK;
    // While the client is being resized, let the compositor scale the previous surface. Reallocate only once the new pixel size settles.
    static UINT pendingWidth{}, pendingHeight{}, stable{};
    auto        width = d.BufferDesc.Width, height = d.BufferDesc.Height;
    bool        sameWindow = layer && layer->window == d.OutputWindow && layer->format == d.BufferDesc.Format;
    bool        resize     = sameWindow && (layer->width != width || layer->height != height);
    if (resize && layer->surface) {
        if (width != pendingWidth || height != pendingHeight) {
            pendingWidth  = width;
            pendingHeight = height;
            stable        = 0;
        }
        if (++stable < 3) {
            internal = false;
            return;
        }
    }
    stable = 0;
    if (!sameWindow || resize) {
        layer = std::make_unique<Foreground>();
        hr    = layer->init(gpu.Get(), direct.Get(), d);
    }
    bool first = !layer->surface;
    if (SUCCEEDED(hr)) hr = layer->draw(game.Get(), pass, resize);
    if (FAILED(hr)) {
        failed = true;
        hideBackdrop();
        layer.reset();
        logGraphics(std::format("Native composition unavailable ({:#x}), restoring panorama", unsigned(hr)));
    } else if (layer->surface) {
        if (first)
            logGraphics(
                std::format("Menu swap chain: sync {}, present flags {:#x}, chain flags {:#x}", sync, flags, d.Flags)
            );
        if (!sync && !(flags & DXGI_PRESENT_DO_NOT_WAIT)) {
            flags &= ~(DXGI_PRESENT_ALLOW_TEARING | DXGI_PRESENT_RESTART);
            sync   = 1;
        }
    }
    internal = false;
}
HRESULT WINAPI onPresent(IDXGISwapChain* chain, UINT sync, UINT flags) {
    onFrame(chain, sync, flags);
    return present(chain, sync, flags);
}
HRESULT WINAPI onPresent1(IDXGISwapChain1* chain, UINT sync, UINT flags, DXGI_PRESENT_PARAMETERS const* params) {
    onFrame(chain, sync, flags);
    return present1(chain, sync, flags, params);
}
void WINAPI onExecute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* list) {
    if (active && !internal && !acquired && q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        std::lock_guard guard(queueLock);
        if (!queue) {
            queue    = q;
            acquired = true;
        }
    }
    execute(q, n, list);
}

struct Binding {
    void* address{};
    void* callback{};
    template <class F>
    bool bind(void* object, int index, F fn, F& original) {
        auto ptr  = (*static_cast<void***>(object))[index];
        auto call = reinterpret_cast<void*>(fn);
        if (bindGraphics(ptr, call, reinterpret_cast<void**>(&original)) < 0) return false;
        address  = ptr;
        callback = call;
        return true;
    }
    bool release() {
        if (!address) return true;
        if (!releaseGraphics(address, callback)) return false;
        address = nullptr;
        return true;
    }
} flip, flip1, submit;
bool install() {
    ComPtr<ID3D12Device>       gpu;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<IDXGIFactory2>      factory;
    ComPtr<IDXGISwapChain1>    test;
    D3D12_COMMAND_QUEUE_DESC   cmd{};
    DXGI_SWAP_CHAIN_DESC1      d{};
    d.Width = d.Height = 16;
    d.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.BufferCount      = 2;
    d.SampleDesc.Count = 1;
    d.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode        = DXGI_ALPHA_MODE_PREMULTIPLIED;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gpu)))
        || FAILED(gpu->CreateCommandQueue(&cmd, IID_PPV_ARGS(&q))) || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))
        || FAILED(factory->CreateSwapChainForComposition(q.Get(), &d, nullptr, &test)))
        return false;
    return submit.bind(q.Get(), 10, onExecute, execute) && flip.bind(test.Get(), 8, onPresent, present)
        && flip1.bind(test.Get(), 22, onPresent1, present1);
}

} // namespace
bool canPaintMenu() { return active && !failed && acquired; }
void markOrePlate() {
    if (active && !failed) menu.store(MenuPass::Ore);
}
void enterWorldFrame() {
    if (active && !failed) menu.store(MenuPass::World);
}
bool nativeFrame(bool home) {
    if (!active || failed) return false;
    // Paint the first menu frame too, even before the new surface is attached.
    menu.store(home ? MenuPass::Home : MenuPass::Plate);
    return acquired;
}
bool startGraphics() {
    failed = false;
    if (!install()) {
        flip1.release();
        flip.release();
        submit.release();
        return false;
    }
    active = true;
    logGraphics("Native desktop composition enabled");
    return true;
}
bool stopGraphics() {
    active = false;

    menu    = MenuPass::None;
    bool ok = true;
    ok      = flip1.release() && ok;
    ok      = flip.release() && ok;
    ok      = submit.release() && ok;
    {
        std::lock_guard lock(graphicsLock);
        layer.reset();
        stopBackdrop();
    }
    {
        std::lock_guard guard(queueLock);
        queue.Reset();
        acquired = false;
    }
    return ok;
}
} // namespace blur_effect
#endif
