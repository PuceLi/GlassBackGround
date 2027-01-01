#pragma once
#include <Unknwn.h>
#include <Windows.h>
#include <memory>

struct ID3D11Texture2D;

namespace blur_effect {
struct MenuSurface;
HRESULT showBackdrop(HWND window, ID3D11Texture2D* frame, std::shared_ptr<MenuSurface>& surface) noexcept;
void    hideBackdrop() noexcept;
void    stopBackdrop() noexcept;
} // namespace blur_effect
