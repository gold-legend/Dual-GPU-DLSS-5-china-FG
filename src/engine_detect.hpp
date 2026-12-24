// Engine recognition for the injected add-on.
//
// Read-only identification of the game engine from signals that are already
// present on the real game swapchain (executable name, game window class,
// game module, and which swap-chain DLL ReShade was loaded from). No file
// is read, no configuration is changed, and no render path depends on the
// answer yet.
#pragma once

namespace mgpu::engine
{
    // Runs once on the game's swapchain thread after the real HWND exists.
    // Repeated calls are ignored. `hwnd` may be null; in that case the
    // UnrealWindow class is looked up with FindWindowW.
    void detect_once(void *hwnd);

    bool is_unreal();
    const char *name();        // "UnrealEngine" or "Unknown"
    const char *confidence();  // "high", "medium" or "none"
    const char *proxy();       // "d3d12.dll", "dxgi.dll" or "none"
    const char *window_class();
}