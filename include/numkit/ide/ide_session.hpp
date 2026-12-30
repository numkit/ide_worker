#pragma once

#include <keel/ipc.h>
#include <keel/smart_ptr.h>
#include <numkit/engine/engine.hpp>
#include <numkit/ide/ide_protocol.hpp>

namespace numkit::ide {

class IdeSession {
public:
    using EngineInitFn = void (*)(Engine&);

    explicit IdeSession(EngineInitFn initFn = nullptr);
    ~IdeSession();

    IdeSession(const IdeSession&) = delete;
    IdeSession& operator=(const IdeSession&) = delete;

    [[nodiscard]] Engine& engine() noexcept;
    [[nodiscard]] const Engine& engine() const noexcept;

    /// Configures an isolated sandbox root for NKIP incremental VFS sync (primarily for tests).
    void setVfsSandboxRoot(keel::StringRef root);

    /// Process a single incoming protocol frame synchronously.
    /// Returns false when `ShutdownReq` was handled and the session should stop.
    bool processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel);

    /// Run a full two-thread blocking session over `channel`:
    /// - IPC reader thread handles `PingReq` / `CancelReq` / `ShutdownReq` immediately
    ///   (so `CancelReq` interrupts long-running `EvalReq`s via `engine().requestCancel()`).
    /// - Worker thread processes `EvalReq` and workspace inspection/mutation frames in order.
    keel::i32 runBlocking(keel::ipc::IpcChannel& channel);

private:
    struct Impl;
    keel::UniquePtr<Impl> impl_;
};

/// @brief Project a `Figure` or `uifigure` subtree into a wire `FigureViewResponse` snapshot.
/// @param engine  Engine owning the `GraphicsScene` and active modal UI state.
/// @param req     Viewport dimensions and optional axes limit overrides.
/// @return        Populated wire figure scene response.
[[nodiscard]] FigureViewResponse buildFigureViewResponse(
    Engine& engine,
    const FigureViewRequest& req
);

} // namespace numkit::ide
