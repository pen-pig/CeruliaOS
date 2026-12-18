// Out-of-tree, one-window software bring-up for a native Cerulia/i686 target.
#if !defined(__cerulia__) || !defined(__i386__)
#error "Cerulia desktop calls require the native Cerulia/i686 ABI"
#endif

#include "ui/ozone/platform/headless/cerulia_software_canvas.h"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "base/auto_reset.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/logging.h"
#include "base/memory/ref_counted.h"
#include "base/no_destructor.h"
#include "base/synchronization/lock.h"
#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "third_party/skia/include/core/SkImageInfo.h"
#include "third_party/skia/include/core/SkPixmap.h"
#include "third_party/skia/include/core/SkSurface.h"
#include "ui/events/event.h"
#include "ui/events/keycodes/dom/dom_code.h"
#include "ui/events/keycodes/dom/dom_key.h"
#include "ui/events/keycodes/keyboard_code_conversion.h"
#include "ui/events/keycodes/keyboard_codes.h"
#include "ui/gfx/geometry/point_f.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/geometry/size.h"
#include "ui/gfx/geometry/vector2d.h"
#include "ui/gfx/vsync_provider.h"
#include "ui/ozone/platform/headless/cerulia_runtime/desktop_surface.h"
#include "ui/ozone/platform/headless/cerulia_runtime/input_values.h"
#include "ui/ozone/platform/headless/cerulia_runtime/pack_bgra.h"
#include "ui/ozone/platform/headless/headless_window.h"
#include "ui/ozone/public/surface_ozone_canvas.h"

namespace ui {
namespace {

struct SoftwareFrame {
    gfx::AcceleratedWidget widget = {};
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;
};

DomKey KeyMeaning(const cerulia_ozone::KeyValue& key) {
    if (key.character) return DomKey::FromCharacter(key.character);
    switch (key.vkey) {
        case VKEY_RETURN: return DomKey::ENTER;
        case VKEY_TAB: return DomKey::TAB;
        case VKEY_BACK: return DomKey::BACKSPACE;
        case VKEY_ESCAPE: return DomKey::ESCAPE;
        case VKEY_DELETE: return DomKey::DEL;
        case VKEY_UP: return DomKey::ARROW_UP;
        case VKEY_DOWN: return DomKey::ARROW_DOWN;
        case VKEY_LEFT: return DomKey::ARROW_LEFT;
        case VKEY_RIGHT: return DomKey::ARROW_RIGHT;
        case VKEY_HOME: return DomKey::HOME;
        case VKEY_END: return DomKey::END;
        case VKEY_PRIOR: return DomKey::PAGE_UP;
        case VKEY_NEXT: return DomKey::PAGE_DOWN;
        case VKEY_F1: return DomKey::F1;
        case VKEY_F2: return DomKey::F2;
        case VKEY_F3: return DomKey::F3;
        case VKEY_F4: return DomKey::F4;
        case VKEY_F5: return DomKey::F5;
        case VKEY_F6: return DomKey::F6;
        case VKEY_F7: return DomKey::F7;
        case VKEY_F8: return DomKey::F8;
        case VKEY_F9: return DomKey::F9;
        case VKEY_F10: return DomKey::F10;
        case VKEY_F11: return DomKey::F11;
        case VKEY_F12: return DomKey::F12;
        default: return DomKey::NONE;
    }
}

void ForwardInput(const base::WeakPtr<HeadlessWindow>& window,
                  const cerulia_desktop_event_t& message) {
    if (!window || !window->IsVisible()) return;
    // Cerulia delivers these events only to the focused native window.
    window->Activate();
    if (!window || !window->IsVisible()) return;
    const auto now = base::TimeTicks::Now();
    auto send = [&window](Event* event) {
        if (window && window->IsVisible())
            window->GetCeruliaDelegate()->DispatchEvent(event);
    };
    if (message.kind == CERULIA_DESK_KEY) {
        const auto key = cerulia_ozone::DecodeKey(message.value);
        const DomKey meaning = KeyMeaning(key);
        if (meaning == DomKey::NONE) return;
        const int flags = key.shift ? EF_SHIFT_DOWN : EF_NONE;
        const auto code = static_cast<KeyboardCode>(key.vkey);
        // The desktop ABI supplies a translated key, not the USB usage.
        // Use the same US layout fallback for both halves of the event.
        const DomCode physical = UsLayoutKeyboardCodeToDomCode(code);
        KeyEvent down(EventType::kKeyPressed, code, physical, flags, meaning, now);
        send(&down);
        KeyEvent up(EventType::kKeyReleased, code, physical, flags, meaning, now);
        send(&up);
        return;
    }
    const gfx::Point where(message.x, message.y);
    const gfx::PointF point(where);
    switch (message.kind) {
        case CERULIA_DESK_MOVE: {
            MouseEvent event(EventType::kMouseMoved, point, point, now, EF_NONE, 0);
            send(&event);
            break;
        }
        case CERULIA_DESK_CLICK: {
            const int button = EF_LEFT_MOUSE_BUTTON;
            MouseEvent down(EventType::kMousePressed, point, point, now, button, button);
            send(&down);
            MouseEvent up(EventType::kMouseReleased, point, point, now, button, button);
            send(&up);
            break;
        }
        case CERULIA_DESK_WHEEL: {
            const int dy = cerulia_ozone::WheelOffset(message.value, MouseWheelEvent::kWheelDelta);
            if (!dy) break;
            MouseWheelEvent event(gfx::Vector2d(0, dy), where, where, now, EF_NONE, 0);
            send(&event);
            break;
        }
    }
}

// Only the desktop-launched process leader owns the kernel surface. Viz may
// paint on a different sequence: keep one pending frame and post to UI.
class Presenter : public base::RefCountedThreadSafe<Presenter> {
  public:
    Presenter(scoped_refptr<base::SingleThreadTaskRunner> ui_runner, gfx::Size limit)
        : ui_(std::move(ui_runner)), limit_(limit) {}

    gfx::Size limit() const { return limit_; }

    // Window registration, dispatch and native syscalls all run on the UI leader.
    void Register(gfx::AcceleratedWidget widget, base::WeakPtr<HeadlessWindow> window) {
        windows_[widget] = std::move(window);
    }

    void Forget(gfx::AcceleratedWidget widget) {
        windows_.erase(widget);
        if (opened_ && widget_ == widget) Close();
    }

    bool Claim() {
        base::AutoLock lock(lock_);
        if (claimed_) return false;
        claimed_ = true;
        return true;
    }

    void Submit(SoftwareFrame frame) {
        bool post = false;
        {
            base::AutoLock lock(lock_);
            if (shutdown_) return;
            pending_ = std::move(frame);
            if (!scheduled_) post = scheduled_ = true;
        }
        if (post && !ui_->PostTask(FROM_HERE, base::BindOnce(&Presenter::Drain,
                                                           base::WrapRefCounted(this)))) {
            base::AutoLock lock(lock_);
            scheduled_ = false;
            pending_ = {};
        }
    }

    void Shutdown() {
        {
            base::AutoLock lock(lock_);
            shutdown_ = true;
            pending_ = {};
        }
        if (ui_->RunsTasksInCurrentSequence()) {
            Close();
        } else {
            (void)ui_->PostTask(FROM_HERE, base::BindOnce(&Presenter::Close,
                                                         base::WrapRefCounted(this)));
        }
    }

  private:
    friend class base::RefCountedThreadSafe<Presenter>;
    ~Presenter() = default;

    base::WeakPtr<HeadlessWindow> Window(gfx::AcceleratedWidget widget) {
        const auto it = windows_.find(widget);
        return it == windows_.end() ? base::WeakPtr<HeadlessWindow>() : it->second;
    }

    void LostWindow() {
        auto window = Window(widget_);
        failed_ = true;
        Close();
        if (window) window->GetCeruliaDelegate()->OnCloseRequest();
    }

    void PollInput() {
        if (!opened_ || polling_) return;
        base::AutoReset<bool> reset(&polling_, true);
        // This must never block the Chromium UI pump or spin on an empty queue.
        for (unsigned i = 0; i < 32 && opened_; ++i) {
            auto window = Window(widget_);
            if (!window) { Close(); return; }
            cerulia_desktop_event_t event{};
            const int result = cerulia_desktop_event(&event, 0);
            if (result < 0) { LostWindow(); return; }
            if (result == 0) return;
            ForwardInput(window, event);
        }
    }

    void Drain() {
        SoftwareFrame frame;
        {
            base::AutoLock lock(lock_);
            scheduled_ = false;
            if (shutdown_) return;
            frame = std::move(pending_);
        }
        if (frame.pixels.empty() || failed_ || !Window(frame.widget)) return;
        if (!opened_) {
            if (cerulia_desktop_open(frame.width, frame.height) != 0) {
                LOG(ERROR) << "Cerulia desktop surface unavailable";
                failed_ = true;
                return;
            }
            opened_ = true;
            widget_ = frame.widget;
            width_ = frame.width;
            height_ = frame.height;
            timer_.Start(FROM_HERE, base::Milliseconds(16), this, &Presenter::PollInput);
        } else if (width_ != frame.width || height_ != frame.height) {
            if (cerulia_desktop_resize(frame.width, frame.height) != 0) {
                // PMM pressure or a smaller desktop. Preserve the last frame.
                return;
            }
            width_ = frame.width;
            height_ = frame.height;
        }
        size_t bytes;
        if (!cerulia_ozone::FrameBytes(frame.width, frame.height, &bytes) ||
            cerulia_desktop_present(frame.pixels.data(), bytes) != 0) {
            LOG(ERROR) << "Cerulia desktop frame was rejected";
            LostWindow();
        }
    }

    void Close() {
        timer_.Stop();
        if (!opened_) return;
        cerulia_desktop_close();
        opened_ = false;
    }

    scoped_refptr<base::SingleThreadTaskRunner> ui_;
    const gfx::Size limit_;
    base::Lock lock_;
    SoftwareFrame pending_;
    bool claimed_ = false, scheduled_ = false, shutdown_ = false;
    // Only touched by UI-sequence callbacks.
    bool opened_ = false, failed_ = false;
    bool polling_ = false;
    int width_ = 0, height_ = 0;
    gfx::AcceleratedWidget widget_ = {};
    std::map<gfx::AcceleratedWidget, base::WeakPtr<HeadlessWindow>> windows_;
    base::RepeatingTimer timer_;
};

base::Lock& PresenterLock() {
    static base::NoDestructor<base::Lock> lock;
    return *lock;
}

scoped_refptr<Presenter>& PresenterSlot() {
    static base::NoDestructor<scoped_refptr<Presenter>> slot;
    return *slot;
}

class CeruliaSoftwareCanvas final : public SurfaceOzoneCanvas {
  public:
    CeruliaSoftwareCanvas(scoped_refptr<Presenter> presenter, gfx::AcceleratedWidget widget)
        : presenter_(std::move(presenter)), widget_(widget) {}
    ~CeruliaSoftwareCanvas() override { presenter_->Shutdown(); }

    void ResizeCanvas(const gfx::Size& size, float /*scale*/) override {
        const gfx::Size limit = presenter_->limit();
        const int width = std::min(size.width(), limit.width());
        const int height = std::min(size.height(), limit.height());
        if (width <= 0 || height <= 0) {
            surface_.reset();
            return;
        }
        if (surface_ && surface_->width() == width && surface_->height() == height)
            return;
        size_t bytes;
        if (!cerulia_ozone::FrameBytes(width, height, &bytes) ||
            bytes > RUNTIME_VM_END - RUNTIME_VM_BASE) return;
        surface_ = SkSurfaces::Raster(
            SkImageInfo::Make(width, height,
                              kBGRA_8888_SkColorType, kOpaque_SkAlphaType));
    }

    SkCanvas* GetCanvas() override { return surface_ ? surface_->getCanvas() : nullptr; }

    bool SupportsOverridePlatformSize() const override { return true; }

    void PresentCanvas(const gfx::Rect& damage) override {
        if (damage.IsEmpty() || !surface_) return;
        SkPixmap pixmap;
        if (!surface_->peekPixels(&pixmap)) return;
        SoftwareFrame frame;
        frame.widget = widget_;
        frame.width = pixmap.width();
        frame.height = pixmap.height();
        size_t bytes;
        if (!cerulia_ozone::FrameBytes(frame.width, frame.height, &bytes)) return;
        frame.pixels.resize(bytes / 4u);
        if (cerulia_ozone::PackBgra(pixmap.addr(), pixmap.computeByteSize(), pixmap.rowBytes(),
                                   frame.width, frame.height, frame.pixels.data(), bytes))
            presenter_->Submit(std::move(frame));
    }

    std::unique_ptr<gfx::VSyncProvider> CreateVSyncProvider() override { return {}; }

  private:
    scoped_refptr<Presenter> presenter_;
    const gfx::AcceleratedWidget widget_;
    sk_sp<SkSurface> surface_;
};
}  // namespace

bool HasCeruliaSoftwareOutput() {
    constexpr uint32_t kGetPid = 45;  // kernel/syscall.h, native getpid
    const int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    const int pid = cerulia_call3(kGetPid, 0, 0, 0);
    return caps >= 0 && (caps & RUNTIME_CAP_DESKTOP_SURFACE) && pid > 0 &&
           pid == cerulia_call3(SYS_GETTID, 0, 0, 0) &&
           !GetCeruliaWorkAreaSize().IsEmpty();
}

gfx::Size GetCeruliaWorkAreaSize() {
    cerulia_desktop_limits_t limits{};
    if (cerulia_desktop_limits(&limits) != 0)
        return {};
    return gfx::Size(limits.width, limits.height);
}

bool BindCeruliaSoftwareOutputToUI() {
    if (!HasCeruliaSoftwareOutput() ||
        !base::SingleThreadTaskRunner::HasCurrentDefault())
        return false;
    base::AutoLock lock(PresenterLock());
    if (!PresenterSlot()) {
        const gfx::Size limit = GetCeruliaWorkAreaSize();
        if (limit.IsEmpty()) return false;
        PresenterSlot() = base::MakeRefCounted<Presenter>(
            base::SingleThreadTaskRunner::GetCurrentDefault(), limit);
    }
    return true;
}

void RegisterCeruliaWindow(gfx::AcceleratedWidget widget, base::WeakPtr<HeadlessWindow> window) {
    base::AutoLock lock(PresenterLock());
    if (PresenterSlot()) PresenterSlot()->Register(widget, std::move(window));
}

void ForgetCeruliaWindow(gfx::AcceleratedWidget widget) {
    base::AutoLock lock(PresenterLock());
    if (PresenterSlot()) PresenterSlot()->Forget(widget);
}

std::unique_ptr<SurfaceOzoneCanvas> CreateCeruliaSoftwareCanvas(gfx::AcceleratedWidget widget) {
    base::AutoLock lock(PresenterLock());
    if (!PresenterSlot() || !PresenterSlot()->Claim()) return nullptr;
    return std::make_unique<CeruliaSoftwareCanvas>(PresenterSlot(), widget);
}
}  // namespace ui
