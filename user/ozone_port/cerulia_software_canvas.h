#ifndef UI_OZONE_PLATFORM_HEADLESS_CERULIA_SOFTWARE_CANVAS_H_
#define UI_OZONE_PLATFORM_HEADLESS_CERULIA_SOFTWARE_CANVAS_H_

#include <memory>

#include "base/memory/weak_ptr.h"
#include "ui/gfx/native_ui_types.h"

namespace gfx {
class Size;
}

namespace ui {
class HeadlessWindow;
class SurfaceOzoneCanvas;

// Require a native kernel in InitializeUI; bind the task runner when the
// first platform window is created, after the UI executor is installed.
bool HasCeruliaSoftwareOutput();
gfx::Size GetCeruliaWorkAreaSize();
bool BindCeruliaSoftwareOutputToUI();
void RegisterCeruliaWindow(gfx::AcceleratedWidget widget, base::WeakPtr<HeadlessWindow> window);
void ForgetCeruliaWindow(gfx::AcceleratedWidget widget);
std::unique_ptr<SurfaceOzoneCanvas> CreateCeruliaSoftwareCanvas(gfx::AcceleratedWidget widget);
}  // namespace ui
#endif
