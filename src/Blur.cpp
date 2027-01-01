#ifdef LL_PLAT_C
#include "Blur.h"

#include <DispatcherQueue.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <future>
#include <mutex>
#include <thread>
#include <windows.graphics.effects.interop.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.Effects.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.h>
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "CoreMessaging.lib")
#pragma comment(lib, "dxguid.lib")

namespace blur_effect {
struct MenuSurface {
    winrt::Windows::UI::Composition::CompositionGraphicsDevice                       graphics{nullptr};
    winrt::com_ptr<ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop> drawing;
    HRESULT copy(ID3D11Texture2D* frame) noexcept {
        winrt::com_ptr<IDXGISurface> target;
        POINT                        offset{};
        HRESULT result = drawing->BeginDraw(nullptr, __uuidof(IDXGISurface), target.put_void(), &offset);
        if (FAILED(result)) return result;
        winrt::com_ptr<ID3D11Texture2D> texture;
        result = target->QueryInterface(__uuidof(ID3D11Texture2D), texture.put_void());
        if (SUCCEEDED(result)) {
            // A drawing surface can be a subrectangle of a larger DWM atlas.
            D3D11_TEXTURE2D_DESC src{}, dst{};
            frame->GetDesc(&src);
            texture->GetDesc(&dst);
            if (offset.x < 0 || offset.y < 0 || UINT(offset.x) + src.Width > dst.Width
                || UINT(offset.y) + src.Height > dst.Height || src.Format != dst.Format) {
                result = E_INVALIDARG;
            } else {
                winrt::com_ptr<ID3D11Device>        device;
                winrt::com_ptr<ID3D11DeviceContext> context;
                frame->GetDevice(device.put());
                device->GetImmediateContext(context.put());
                context->CopySubresourceRegion(texture.get(), 0, offset.x, offset.y, 0, frame, 0, nullptr);
                context->Flush();
            }
        }
        texture     = nullptr;
        target      = nullptr;
        HRESULT end = drawing->EndDraw();
        return FAILED(result) ? result : end;
    }
};
namespace {
using namespace winrt;
using namespace Windows::UI::Composition;

using namespace Windows::Graphics::Effects;
namespace abiEffects = ABI::Windows::Graphics::Effects;

struct BackdropFilter
: implements<BackdropFilter, IGraphicsEffect, IGraphicsEffectSource, abiEffects::IGraphicsEffectD2D1Interop> {
    CompositionEffectSourceParameter input{L"Backdrop"};
    hstring                          name{L"BackdropFilter"};
    hstring                          Name() const { return name; }
    void                             Name(hstring const& value) { name = value; }
    HRESULT __stdcall                GetEffectId(GUID* id) noexcept override {
        *id = CLSID_D2D1GaussianBlur;
        return S_OK;
    }
    HRESULT __stdcall
    GetNamedPropertyMapping(LPCWSTR, UINT*, abiEffects::GRAPHICS_EFFECT_PROPERTY_MAPPING*) noexcept override {
        return E_INVALIDARG;
    }
    HRESULT __stdcall GetPropertyCount(UINT* count) noexcept override {
        *count = 3;
        return S_OK;
    }
    HRESULT __stdcall GetProperty(UINT index, ABI::Windows::Foundation::IPropertyValue** out) noexcept override try {
        using Windows::Foundation::PropertyValue;
        switch (index) {
        case D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION:
            return PropertyValue::CreateSingle(1.5f).as(IID_PPV_ARGS(out));
        case D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION:
            return PropertyValue::CreateUInt32(D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED).as(IID_PPV_ARGS(out));
        case D2D1_GAUSSIANBLUR_PROP_BORDER_MODE:
            return PropertyValue::CreateUInt32(D2D1_BORDER_MODE_HARD).as(IID_PPV_ARGS(out));
        default:
            return E_INVALIDARG;
        }
    } catch (...) {
        return to_hresult();
    }
    HRESULT __stdcall GetSourceCount(UINT* count) noexcept override {
        *count = 1;
        return S_OK;
    }
    HRESULT __stdcall GetSource(UINT index, abiEffects::IGraphicsEffectSource** out) noexcept override {
        if (index) return E_INVALIDARG;
        return input.as(IID_PPV_ARGS(out));
    }
};
struct Scene {
    Windows::System::DispatcherQueueController queue{nullptr};
    Compositor                                 compositor{nullptr};
    Desktop::DesktopWindowTarget               target{nullptr};
    CompositionSurfaceBrush                    foreground{nullptr};
    SpriteVisual                               glass{nullptr};
    CompositionBackdropBrush                   desktop[2]{nullptr, nullptr};
    HWINEVENTHOOK                              locationHook{};
    inline static thread_local Scene*          current{};
    bool                                       dirty{}, alternate{};
    HWND                                       hwnd{};
    BOOL                                       prior{};
    // Out-of-context events run on this scene's dispatcher.
    static void CALLBACK
    locationChanged(HWINEVENTHOOK hook, DWORD, HWND changed, LONG object, LONG child, DWORD, DWORD) {
        auto* self = current;
        if (!self || self->locationHook != hook || self->dirty || !changed || changed == self->hwnd
            || object != OBJID_WINDOW || child != CHILDID_SELF || GetAncestor(changed, GA_ROOT) != changed
            || !IsWindowVisible(changed) || IsIconic(self->hwnd))
            return;
        RECT host{}, other{}, overlap{};
        if (GetWindowRect(self->hwnd, &host) && GetWindowRect(changed, &other)
            && IntersectRect(&overlap, &host, &other))
            self->dirty = true;
    }
    void refresh() noexcept {
        if (!dirty || !glass) return;
        dirty = false;
        // Changing the brush reference marks the full sprite as damaged.
        try {
            alternate = !alternate;
            glass.Brush(desktop[alternate]);
        } catch (...) {
            // A closing target needs no extra invalidation.
        }
    }
    void clear() noexcept {
        current = nullptr;
        if (locationHook) UnhookWinEvent(locationHook);
        locationHook = nullptr;
        dirty = alternate = false;
        glass             = nullptr;
        desktop[0] = desktop[1] = nullptr;
        foreground              = nullptr;
        target                  = nullptr;
        if (hwnd && IsWindow(hwnd)) DwmSetWindowAttribute(hwnd, 17, &prior, sizeof prior);
        hwnd = nullptr;
    }
    ~Scene() { clear(); }
    void attach(HWND window, ID3D11Texture2D* frame, MenuSurface& output) {
        if (!queue) {
            DispatcherQueueOptions opts{sizeof(opts), DQTYPE_THREAD_CURRENT, DQTAT_COM_STA};
            check_hresult(CreateDispatcherQueueController(
                opts,
                reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(put_abi(queue))
            ));
        }
        if (!compositor) compositor = Compositor();
        if (target && hwnd != window) clear();
        if (!target) {
            hwnd  = window;
            prior = FALSE;
            DwmGetWindowAttribute(window, 17, &prior, sizeof prior);
            BOOL enabled = TRUE;
            check_hresult(DwmSetWindowAttribute(window, 17, &enabled, sizeof enabled));
            auto factory = compositor.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
            check_hresult(factory->CreateDesktopWindowTarget(
                window,
                TRUE,
                reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(put_abi(target))
            ));
        }
        auto                  interop = compositor.as<ABI::Windows::UI::Composition::ICompositorInterop>();
        com_ptr<ID3D11Device> device;
        frame->GetDevice(device.put());
        check_hresult(interop->CreateGraphicsDevice(
            device.as<IDXGIDevice>().get(),
            reinterpret_cast<ABI::Windows::UI::Composition::ICompositionGraphicsDevice**>(put_abi(output.graphics))
        ));
        D3D11_TEXTURE2D_DESC desc{};
        frame->GetDesc(&desc);
        auto surface = output.graphics.CreateDrawingSurface(
            {float(desc.Width), float(desc.Height)},
            Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied
        );
        output.drawing = surface.as<ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop>();
        check_hresult(output.copy(frame));

        // Keep the old surface visible until the first full frame at the new size is ready. The desktop brush is independent of the foreground.
        if (foreground) {
            foreground.Surface(surface);
            return;
        }
        auto brush = compositor.CreateSurfaceBrush(surface);
        brush.Stretch(CompositionStretch::Fill);
        brush.SnapToPixels(true);
        brush.BitmapInterpolationMode(CompositionBitmapInterpolationMode::NearestNeighbor);
        auto root = compositor.CreateContainerVisual();
        root.RelativeSizeAdjustment({1, 1});
        root.IsPixelSnappingEnabled(true);
        root.BorderMode(CompositionBorderMode::Hard);
        // Give DWM an intermediate backing surface for desktop damage. Updating the menu must not invalidate the host backdrop's own effect input.
        auto background = compositor.CreateLayerVisual();
        background.RelativeSizeAdjustment({1, 1});
        background.BorderMode(CompositionBorderMode::Hard);
        background.IsPixelSnappingEnabled(true);
        glass = compositor.CreateSpriteVisual();
        glass.RelativeSizeAdjustment({1, 1});
        glass.BorderMode(CompositionBorderMode::Hard);
        desktop[0] = compositor.CreateHostBackdropBrush();
        desktop[1] = compositor.CreateHostBackdropBrush();
        glass.Brush(desktop[0]);
        background.Children().InsertAtTop(glass);
        background.Effect(compositor.CreateEffectFactory(make<BackdropFilter>()).CreateBrush());
        root.Children().InsertAtBottom(background);

        auto menu = compositor.CreateSpriteVisual();
        menu.RelativeSizeAdjustment({1, 1});
        menu.IsPixelSnappingEnabled(true);
        menu.BorderMode(CompositionBorderMode::Hard);
        menu.Brush(brush);
        root.Children().InsertAtTop(menu);
        foreground = brush;
        target.Root(root);
        current      = this;
        locationHook = SetWinEventHook(
            EVENT_OBJECT_LOCATIONCHANGE,
            EVENT_OBJECT_LOCATIONCHANGE,
            nullptr,
            locationChanged,
            0,
            0,
            WINEVENT_OUTOFCONTEXT
        );
    }
};

struct Controller {
    HANDLE                                 wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::jthread                           thread;
    std::mutex                             lock;
    HWND                                   window{};
    com_ptr<ID3D11Texture2D>               frame;
    std::shared_ptr<MenuSurface>           surface;
    std::shared_ptr<std::promise<HRESULT>> completion;
    ~Controller() {
        shutdown();
        if (wake) CloseHandle(wake);
    }
    void shutdown() {
        if (thread.joinable()) {
            thread.request_stop();
            SetEvent(wake);
            thread.join();
        }
    }
    void run(std::stop_token stop) {
        Scene scene;
        while (!stop.stop_requested()) {
            auto rc = MsgWaitForMultipleObjectsEx(1, &wake, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (rc == WAIT_FAILED || stop.stop_requested()) break;
            if (rc == WAIT_OBJECT_0) {
                std::lock_guard guard(lock);
                HRESULT         result = S_OK;
                try {
                    if (window) scene.attach(window, frame.get(), *surface);
                    else scene.clear();
                } catch (...) {
                    result = to_hresult();
                    scene.clear();
                }
                frame = nullptr;
                surface.reset();
                if (completion) completion->set_value(result);
                completion.reset();
            }
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            scene.refresh();
        }
    }
};
Controller controller;
} // namespace
HRESULT showBackdrop(HWND window, ID3D11Texture2D* frame, std::shared_ptr<MenuSurface>& surface) noexcept try {
    if (surface) return surface->copy(frame);
    auto& c = controller;
    if (!c.wake) return E_FAIL;
    if (!c.thread.joinable()) c.thread = std::jthread([](std::stop_token stop) { controller.run(stop); });
    auto result = std::make_shared<std::promise<HRESULT>>();
    auto future = result->get_future();
    auto next   = std::make_shared<MenuSurface>();
    {
        std::lock_guard guard(c.lock);
        c.window = window;
        c.frame.copy_from(frame);
        c.surface    = next;
        c.completion = result;
    }
    SetEvent(c.wake);
    if (future.wait_for(std::chrono::seconds(2)) != std::future_status::ready) return E_PENDING;
    auto hr = future.get();
    if (SUCCEEDED(hr)) surface = std::move(next);
    return hr;
} catch (...) {
    return winrt::to_hresult();
}
void hideBackdrop() noexcept {
    auto& c = controller;
    if (!c.thread.joinable()) return;
    std::lock_guard guard(c.lock);
    c.window = nullptr;
    c.frame  = nullptr;
    c.surface.reset();
    SetEvent(c.wake);
}
void stopBackdrop() noexcept { controller.shutdown(); }
} // namespace blur_effect
#endif
