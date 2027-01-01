#ifdef LL_PLAT_C
#include "Main.h"
#include "MenuPlate.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/IClientInstance.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/client/gui/controls/UIRenderContext.h"
#include "mc/client/gui/GuiData.h"
#include "mc/client/gui/oreui/Scene.h"
#include "mc/client/gui/screens/CubemapBackgroundScreen.h"
#include "mc/client/gui/screens/ScreenContext.h"
#include "mc/client/gui/screens/ScreenView.h"
#include "mc/client/renderer/RenderMaterialGroup.h"
#include "mc/client/renderer/Tessellator.h"
#include "mc/client/renderer/screen/MinecraftUIRenderContext.h"
#include "mc/common/client/renderer/helpers/MeshHelpers.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/core_graphics/enums/PrimitiveMode.h"
#include "mc/deps/minecraft_renderer/renderer/MaterialPtr.h"
#include "mc/deps/minecraft_renderer/resources/OffscreenCaptureDescription.h"

namespace blur_effect {
int bindGraphics(void* ptr, void* call, void** saved) {
    return ll::memory::hook(ptr, call, saved, ll::memory::HookPriority::Normal);
}
bool releaseGraphics(void* ptr, void* call) { return ll::memory::unhook(ptr, call); }
void logGraphics(std::string const& text) {
    auto& logger = BlurEffect::getInstance().getSelf().getLogger();
    logger.info("{}", text);
    if (text.starts_with("OreUI") || text.starts_with("Layered acrylic")
        || text.starts_with("Native composition unavailable"))
        logger.flush();
}
bool startGraphics();
bool stopGraphics();
bool nativeFrame(bool home);
void enterWorldFrame();
void markOrePlate();
bool canPaintMenu();
namespace {
// ScreenView runs while UI commands are built. DXGI Present can run on another thread, several UI passes later, so it must not decide which view paints.
thread_local bool        painted{};
thread_local bool        progress{};
thread_local bool        oreNow{}, orePrevious{}, skippedPanorama{};
thread_local std::string firstView;

// A single oversized triangle has no shared edge across the client area.
void drawPlate(ScreenContext& screen, float w, float h) {
    mce::MaterialPtr material(mce::RenderMaterialGroup::common(), HashedString("ui_fill_gradient"));
    auto&            mesh = screen.tessellator;
    mesh.begin({}, mce::PrimitiveMode::TriangleList, 3, false);
    auto vertex = [&](float x, float y) {
        mesh.color(plateR / 255.f, plateG / 255.f, plateB / 255.f, 1.f);
        mesh.vertex(x, y, 0.f);
    };
    vertex(-2.f, 2 * h + 6.f);
    vertex(2 * w + 6.f, -2.f);
    vertex(-2.f, -2.f);
    MeshHelpers::renderMeshImmediately(screen, mesh, material, OffscreenCaptureDescription{});
}

bool isProgress(std::string_view name) {
    return name.starts_with("world_loading_progress_screen") || name.starts_with("world_saving_progress_screen")
        || name == "loading_screen" || name == "progress_screen" || name.starts_with("start_loading_screen");
}

bool isOverlay(std::string_view name) {
    return name.empty() || name == "debug_screen" || name == "toast_screen" || name == "chat_screen"
        || name == "overlay_screen" || name == "cursor_screen";
}

// The cubemap can be queued before the first ScreenView, including on startup.
LL_TYPE_INSTANCE_HOOK(
    OrePanorama,
    ll::memory::HookPriority::Normal,
    CubemapBackgroundScreen,
    &CubemapBackgroundScreen::$render,
    void,
    ScreenContext&           screen,
    FrameRenderObject const& frame
) {
    if (!screen.isCapturingPanorama && canPaintMenu()) {
        auto& client = *mClient.get();
        if (!client.getLevel() && !client.getLocalPlayer()) {
            if (orePrevious || oreNow) {
                if (!skippedPanorama) {
                    skippedPanorama = true;
                    logGraphics("OreUI: suppressed vanilla cubemap");
                }
                return;
            }
            if (client.getTopScreenName() == "start_screen" && nativeFrame(true)) return;
        }
    }
    origin(screen, frame);
}

LL_TYPE_INSTANCE_HOOK(
    OreScene,
    ll::memory::HookPriority::Normal,
    OreUI::Scene,
    &OreUI::Scene::$render,
    void,
    ScreenContext&           screen,
    FrameRenderObject const& frame
) {
    if (!painted && !screen.isCapturingPanorama) {
        auto& gui    = *screen.guiData.get();
        auto& client = gui.mClient;
        if (client.getLevel() || client.getLocalPlayer()) {
            enterWorldFrame();
        } else if (gui.mScreenSizeDataValid && canPaintMenu()) {
            auto const& data = gui.mScreenSizeData.get();
            auto const  ui   = data.clientUIScreenSize.get();
            auto const  px   = data.clientScreenSize.get();
            // Gameface can set up a physical-pixel viewport instead of the scaled JSON UI viewport. Overscan is clipped by the render target.
            float w = std::max(ui.x, px.x), h = std::max(ui.y, px.y);
            if (w > 0 && h > 0) {
                bool drawingUI     = screen.isDrawingUI;
                screen.isDrawingUI = true;
                drawPlate(screen, w, h);
                screen.isDrawingUI = drawingUI;
                painted            = true;
                oreNow             = true;
                markOrePlate();
                if (firstView != "OreUI") {
                    firstView = "OreUI";
                    logGraphics(
                        std::format(
                            "OreUI background: UI {}x{}, client {}x{}, UI pass {}",
                            ui.x,
                            ui.y,
                            px.x,
                            px.y,
                            drawingUI
                        )
                    );
                }
            }
        }
    }
    origin(screen, frame);
}

LL_TYPE_INSTANCE_HOOK(EndMenuFrame, ll::memory::HookPriority::Normal, MinecraftGame, &MinecraftGame::endFrame, void) {
    origin();
    orePrevious = oreNow;
    if (!oreNow) skippedPanorama = false;
    oreNow   = false;
    painted  = false;
    progress = false;
}

LL_TYPE_INSTANCE_HOOK(
    GlassMenu,
    ll::memory::HookPriority::Normal,
    ScreenView,
    &ScreenView::render,
    void,
    UIRenderContext& context
) {
    auto&      ui   = static_cast<MinecraftUIRenderContext&>(context);
    auto const name = getScreenName();
    if (isOverlay(name) || ui.mScreenContext.isCapturingPanorama) return origin(context);
    bool transition = isProgress(name);
    if (!transition
        && (name == "hud_screen" || name == "pause_screen" || name == "in_game_play_screen" || ui.mClient.getLevel()
            || ui.mClient.getLocalPlayer())) {
        if (!progress) enterWorldFrame();
        return origin(context);
    }
    auto const size = mSize.get();
    if (size.x > 0 && size.y > 0 && (!painted || firstView == name)) {
        painted  = true;
        progress = transition;
        if (firstView != name) {
            firstView = name;
            logGraphics("Menu background: " + name);
        }
        if (nativeFrame(name == "start_screen")) drawPlate(ui.mScreenContext, size.x, size.y);
    }
    origin(context);
}
} // namespace
bool enableGlass() {
    if (GlassMenu::hook() < 0) return false;
    if (EndMenuFrame::hook() < 0) {
        GlassMenu::unhook();
        return false;
    }
    if (OreScene::hook() < 0) {
        EndMenuFrame::unhook();
        GlassMenu::unhook();
        return false;
    }
    if (OrePanorama::hook() < 0) {
        OreScene::unhook();
        EndMenuFrame::unhook();
        GlassMenu::unhook();
        return false;
    }
    if (startGraphics()) return true;
    OrePanorama::unhook();
    OreScene::unhook();
    EndMenuFrame::unhook();
    GlassMenu::unhook();
    return false;
}
bool disableGlass() {
    bool ok = OrePanorama::unhook();
    ok      = OreScene::unhook() && ok;
    ok      = EndMenuFrame::unhook() && ok;
    ok      = GlassMenu::unhook() && ok;
    return stopGraphics() && ok;
}
} // namespace blur_effect
#endif
