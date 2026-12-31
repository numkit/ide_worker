#pragma once

#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/core.h>
#include <keel/function_ref.h>
#include <keel/ipc.h>
#include <keel/string.h>
#include <keel/sync.h>
#ifndef NUMKIT_IDE_WORKER_WITH_NK_LANG
#define NUMKIT_IDE_WORKER_WITH_NK_LANG 1
#endif

#if NUMKIT_IDE_WORKER_WITH_NK_LANG
#include <numkit/nk_ui/ui_host.hpp>
#endif
#include <numkit/ide/ide_protocol.hpp>

namespace numkit::ide {

#if NUMKIT_IDE_WORKER_WITH_NK_LANG
/// Worker-side `numkit::nk_ui::UiHost` recording `.nk` UI passes into `WireNkUiTree`
/// snapshots pushed over `NKIP` and sleeping at 0% CPU between `NkUiEventReq` events.
class NkUiWorkerHost final : public numkit::nk_ui::UiHost {
public:
    NkUiWorkerHost() = default;
    ~NkUiWorkerHost() noexcept override = default;

    NkUiWorkerHost(const NkUiWorkerHost&) = delete;
    NkUiWorkerHost& operator=(const NkUiWorkerHost&) = delete;

    void setActiveChannel(keel::ipc::IpcChannel* ch, bool hub_mode) noexcept;
    void enqueueEvent(WireNkUiEvent ev);
    void requestCancel() noexcept;
    void resetCancel() noexcept;
    [[nodiscard]] bool isRunning() const noexcept {
        return running_.load(keel::MemoryOrder::Acquire);
    }

    void run(const numkit::nk_ui::UiRunOpts& opts, keel::FunctionRef<void()> viewPass) override;
    void wake() noexcept override;
    void toast(keel::StringRef message, keel::StringRef variant) override;

    void card(keel::u64 siteId, const numkit::nk_ui::UiBoxOpts& opts, keel::FunctionRef<void()> body) override;
    void row(keel::u64 siteId, const numkit::nk_ui::UiBoxOpts& opts, keel::FunctionRef<void()> body) override;
    void column(keel::u64 siteId, const numkit::nk_ui::UiBoxOpts& opts, keel::FunctionRef<void()> body) override;
    void splitView(keel::u64 siteId, keel::f64 ratio, bool vertical, keel::FunctionRef<void()> body) override;
    void tabBar(keel::u64 siteId, keel::FunctionRef<void()> body) override;
    void tab(keel::u64 siteId, keel::StringRef title, keel::FunctionRef<void()> body) override;
    void modal(keel::u64 siteId, keel::StringRef title,
               keel::FunctionRef<void()> onClose, keel::FunctionRef<void()> body) override;
    void scrollArea(keel::u64 siteId, const numkit::nk_ui::UiBoxOpts& opts, keel::FunctionRef<void()> body) override;

    void heading(keel::u64 siteId, keel::StringRef text, keel::i64 level) override;
    void label(keel::u64 siteId, keel::StringRef text) override;
    [[nodiscard]] bool button(keel::u64 siteId, keel::StringRef text,
                              keel::StringRef icon, keel::StringRef variant) override;
    [[nodiscard]] bool slider(keel::u64 siteId, keel::f64& ioVal,
                              keel::f64 minVal, keel::f64 maxVal, keel::StringRef format) override;
    [[nodiscard]] bool stepSlider(keel::u64 siteId, keel::f64& ioVal,
                                  keel::f64 minVal, keel::f64 maxVal,
                                  keel::f64 step, keel::StringRef format) override;
    [[nodiscard]] bool toggleSwitch(keel::u64 siteId, bool& ioVal, keel::StringRef text) override;
    [[nodiscard]] bool checkbox(keel::u64 siteId, bool& ioVal, keel::StringRef text) override;
    [[nodiscard]] bool inputField(keel::u64 siteId, keel::String& ioVal,
                                  keel::StringRef placeholder) override;
    [[nodiscard]] bool select(keel::u64 siteId, keel::i64& ioIndex1,
                              keel::ArrayRef<keel::String> items,
                              keel::StringRef placeholder) override;
    void canvasWidget(keel::u64 siteId, keel::f64 width, keel::f64 height,
                      keel::FunctionRef<void(numkit::nk_ui::UiCanvas&, const numkit::nk_ui::UiRect&)> draw) override;

private:
    struct CanvasSize {
        keel::u64 site_id = 0u;
        keel::f64 w = 640.0;
        keel::f64 h = 180.0;
    };

    void pushBoxCmd(NkUiCmdKind kind, keel::u64 siteId, const numkit::nk_ui::UiBoxOpts& opts);
    void pushScopeEnd();
    void runPassWithSettle(keel::FunctionRef<void()> viewPass);
    void sendTree(const numkit::nk_ui::UiRunOpts& opts, bool active);
    void setCanvasSize(keel::u64 siteId, keel::f64 w, keel::f64 h);
    [[nodiscard]] numkit::nk_ui::UiRect lookupCanvasRect(keel::u64 siteId, keel::f64 defW, keel::f64 defH) const noexcept;
    [[nodiscard]] bool waitNextEvent(WireNkUiEvent& outEv, bool& outWoke);

    keel::ipc::IpcChannel* activeChannel_ = nullptr;
    bool hubMode_ = false;

    mutable keel::Mutex eventMutex_{};
    keel::CondVar eventCv_{};
    keel::Array<WireNkUiEvent> events_{};
    keel::Atomic<bool> running_{false};
    keel::Atomic<bool> wakeFlag_{false};
    keel::Atomic<bool> cancelFlag_{false};

    keel::Array<WireNkUiCmd> cmds_{};
    keel::Array<WireNkUiCmd> pendingToasts_{};
    keel::Array<CanvasSize> canvasSizes_{};
    WireNkUiEvent activeEvent_{};
    bool frameMutated_ = false;
    keel::u64 rev_ = 0u;
};
#else
class NkUiWorkerHost final {
public:
    NkUiWorkerHost() = default;
    ~NkUiWorkerHost() noexcept = default;
    NkUiWorkerHost(const NkUiWorkerHost&) = delete;
    NkUiWorkerHost& operator=(const NkUiWorkerHost&) = delete;

    void setActiveChannel(keel::ipc::IpcChannel*, bool) noexcept {}
    void enqueueEvent(WireNkUiEvent) noexcept {}
    void requestCancel() noexcept {}
    void resetCancel() noexcept {}
    [[nodiscard]] bool isRunning() const noexcept { return false; }
};
#endif

namespace worker_detail {

struct ScopedNkUiChannel {
    NkUiWorkerHost* ui_host;
    keel::ipc::IpcChannel* prev_channel;

    ScopedNkUiChannel(
        NkUiWorkerHost* host,
        keel::ipc::IpcChannel* prev_ch,
        keel::ipc::IpcChannel& ch,
        bool hub_mode
    ) noexcept
        : ui_host(host)
        , prev_channel(prev_ch)
    {
        if (ui_host != nullptr) {
            ui_host->setActiveChannel(&ch, hub_mode);
        }
    }

    ScopedNkUiChannel(const ScopedNkUiChannel&) = delete;
    ScopedNkUiChannel& operator=(const ScopedNkUiChannel&) = delete;

    ~ScopedNkUiChannel() noexcept {
        if (ui_host != nullptr) {
            ui_host->setActiveChannel(prev_channel, false);
        }
    }
};

} // namespace worker_detail

} // namespace numkit::ide
