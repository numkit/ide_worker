#include "session/session_state.hpp"
#include "session/nk_ui_worker_host.hpp"

#include "figure/figure_service.hpp"
#include "format/value_format.hpp"
#include "workspace/symbol_definition.hpp"
#include "workspace/var_service.hpp"

#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <keel/process.h>
#include <keel/sysinfo.h>
#include <keel/time.h>
#include <numkit/graphics/library.hpp>
#include <numkit/hdf5.hpp>
#include <numkit/io.hpp>
#include <numkit/m_lang/lang.hpp>
#include <numkit/m_ui.hpp>
#if NUMKIT_IDE_WORKER_WITH_NK_LANG
#include <numkit/nk_lang/lang.hpp>
#include <numkit/nk_ui/ui_host.hpp>
#endif
#include <numkit/pkg.hpp>

namespace numkit::ide {

IdeSession::Impl::Impl(EngineInitFn initFn)
    : debugSession_(engine_)
    , lastSceneGen_(0u)
    , availCores_(keel::max<keel::u32>(1u, keel::sys_available_cpu_count()))
{
    m_lang::installLanguageRuntime(engine_);
#if NUMKIT_IDE_WORKER_WITH_NK_LANG
    nk_lang::install(engine_);
#endif
    io::install(engine_);
    hdf5::install(engine_);
    GraphicsLibrary::install(engine_);
    m_ui::install(engine_);
    if (initFn != nullptr) {
        initFn(engine_);
    }
    lastSyncedPkgGen_ = pkg::PackageManager::mutationGeneration();
#if NUMKIT_IDE_WORKER_WITH_NK_LANG
    nkUiHost_ = keel::make_unique<NkUiWorkerHost>();
    numkit::nk_ui::install(engine_, nkUiHost_.get());
#endif
    lastSceneGen_ = currentSceneGeneration(engine_);
    refreshResolverSnapshot();
    engine_.setDrawnowHook([this](sys::DrawnowMode mode, bool allow_cb) {
        flushLiveFiguresOnDrawnow(mode, allow_cb);
    });
    engine_.setIdleSliceHook([this]() {
        onIdleSliceDuringEval();
    });
    engine_.setCancelPollHook([this]() -> bool {
        if (activeHub_ != nullptr) {
            return false;
        }
        if (activeEvalChannel_ != nullptr && activeEvalChannel_->is_open()) {
            return activeEvalChannel_->poll_interrupt();
        }
        return false;
    });
    m_ui::setUiWaitPump(engine_, [this](Engine&, gfx::NodeId, keel::u64, keel::u64 timeout_ms) -> bool {
        flushLiveFiguresOnDrawnow(sys::DrawnowMode::Full, true);
        if (activeHub_ != nullptr && activeHub_->primary != nullptr) {
            const keel::u64 wait_ms = (timeout_ms > 0u) ? keel::min<keel::u64>(timeout_ms, 12u) : 12u;
            {
                keel::UniqueLock<keel::Mutex> lock(activeHub_->queue_mutex);
                if (activeHub_->queue.empty() && !activeHub_->stopping) {
                    keel::discard(activeHub_->queue_cv.wait_for_ms(lock, wait_ms));
                }
            }
            drainLiveQueueDuringEval(*activeHub_->primary);
            keel::discard(m_lang::pumpDueTimers(engine_));
        } else if (activeEvalChannel_ != nullptr && activeEvalChannel_->is_open()) {
            auto fr = activeEvalChannel_->recv();
            if (fr.is_ok()) {
                keel::discard(processFrame(fr.value(), *activeEvalChannel_));
            }
        } else {
            return false;
        }
        flushLiveFiguresOnDrawnow(sys::DrawnowMode::Full, false);
        return !engine_.isCancelRequested();
    });
    m_ui::setOpenEditorHook(engine_, [this](Engine&, keel::StringRef file_path) -> bool {
        if (file_path.empty()) {
            return false;
        }
        keel::ipc::IpcChannel* ch = (activeHub_ != nullptr && activeHub_->primary != nullptr)
            ? activeHub_->primary
            : (activeEvalChannel_ != nullptr ? activeEvalChannel_ : activeUiChannel_);
        if (ch == nullptr || !ch->is_open()) {
            return false;
        }
        auto f = encode_open_editor_file_evt(file_path);
        if (f.is_err()) {
            return false;
        }
        return ch->send(f.value()).is_ok();
    });
    m_ui::setFileDialogHook(engine_, [this](Engine&, const m_ui::UiFileDialogRequest& req) -> m_ui::UiFileDialogResult {
        m_ui::UiFileDialogResult out{};
        keel::ipc::IpcChannel* ch = (activeUiChannel_ != nullptr && activeUiChannel_->is_open())
            ? activeUiChannel_
            : ((activeHub_ != nullptr && activeHub_->primary != nullptr)
                ? activeHub_->primary
                : activeEvalChannel_);
        if (ch == nullptr || !ch->is_open()) {
            return out;
        }
        const keel::u64 tok = nextFileDlgToken_++;
        activeFileDlgToken_ = tok;
        hasFileDlgResp_ = false;
        activeFileDlgResp_ = {};

        HostFileDialogEvent evt;
        evt.dialog_token = tok;
        evt.mode = keel::to_underlying(req.mode);
        evt.multi_select = req.multiSelect;
        evt.title = req.title.clone();
        evt.default_path = req.defaultPath.clone();
        evt.filter_labels.reserve(req.filters.size());
        evt.filter_patterns.reserve(req.filters.size());
        for (keel::usize i = 0u; i < req.filters.size(); ++i) {
            evt.filter_labels.push_back(req.filters[i].label.clone());
            evt.filter_patterns.push_back(req.filters[i].pattern.clone());
        }
        auto f = encode_host_file_dialog_evt(evt);
        if (f.is_err() || ch->send(f.value()).is_err()) {
            activeFileDlgToken_ = 0u;
            return out;
        }

        while (!hasFileDlgResp_ && !engine_.isCancelRequested()) {
            if (activeHub_ != nullptr && activeHub_->primary != nullptr) {
                bool stopping = false;
                {
                    keel::UniqueLock<keel::Mutex> lock(activeHub_->queue_mutex);
                    if (activeHub_->queue.empty() && !activeHub_->stopping) {
                        keel::discard(activeHub_->queue_cv.wait_for_ms(lock, 16u));
                    }
                    stopping = activeHub_->stopping;
                }
                if (stopping) {
                    break;
                }
                drainLiveQueueDuringEval(*activeHub_->primary);
                keel::discard(m_lang::pumpDueTimers(engine_));
                flushLiveFiguresOnDrawnow(sys::DrawnowMode::LimitRate, false);
            } else if (ch->is_open()) {
                auto fr = ch->recv();
                if (fr.is_err()) {
                    break;
                }
                keel::discard(processFrame(fr.value(), *ch));
            } else {
                break;
            }
        }

        activeFileDlgToken_ = 0u;
        if (hasFileDlgResp_) {
            out.accepted = activeFileDlgResp_.accepted;
            out.filterIndex1 = activeFileDlgResp_.filter_index1;
            out.paths = keel::move(activeFileDlgResp_.paths);
            hasFileDlgResp_ = false;
        }
        return out;
    });
}

IdeSession::Impl::~Impl() {
    if (nkUiHost_) {
        nkUiHost_->requestCancel();
    }
#if NUMKIT_IDE_WORKER_WITH_NK_LANG
    numkit::nk_ui::setUiHost(engine_, nullptr);
#endif
    stopDebugIfActive();
}

void IdeSession::Impl::refreshResolverSnapshot() {
    invalidateMatlabGenpathCache();
    const SymbolResolverSnapshot prev = copyResolverSnapshot();
    SymbolResolverSnapshot next = buildSymbolResolverSnapshot(engine_, &prev);
    keel::LockGuard<keel::Mutex> lock(resolverSnapMutex_);
    resolverSnap_ = keel::move(next);
}

SymbolResolverSnapshot IdeSession::Impl::copyResolverSnapshot() const {
    keel::LockGuard<keel::Mutex> lock(resolverSnapMutex_);
    return resolverSnap_.clone();
}

keel::Array<keel::String> IdeSession::Impl::snapshotEngineSearchPath() const {
    const auto& src = engine_.path();
    keel::Array<keel::String> out;
    out.reserve(src.size());
    for (keel::usize i = 0u; i < src.size(); ++i) {
        out.push_back(src[i].clone());
    }
    return out;
}

void IdeSession::Impl::pushSearchPath(
    keel::u32 req_id,
    bool ok,
    keel::StringRef err_msg,
    keel::ipc::IpcChannel& channel,
    bool broadcast_others
) {
    SearchPathResponse resp;
    resp.ok = ok;
    resp.error_msg = keel::String::from(err_msg);
    resp.paths = snapshotEngineSearchPath();

    if (req_id == 0u) {
        auto f = encode_search_path_resp(0u, resp);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_search_path_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
    if (broadcast_others && activeHub_) {
        auto bf = encode_search_path_resp(0u, resp);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
        }
    }
}

void IdeSession::Impl::pushSearchPathIfChanged(
    keel::ArrayRef<keel::String> prev_paths,
    keel::ipc::IpcChannel& channel
) {
    const auto& cur = engine_.path();
    bool changed = (prev_paths.size() != cur.size());
    if (!changed) {
        for (keel::usize i = 0u; i < cur.size(); ++i) {
            if (prev_paths[i] != cur[i]) {
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        pushSearchPath(0u, true, {}, channel);
    }
}

void IdeSession::Impl::pushCwd(
    keel::u32 req_id,
    bool ok,
    keel::StringRef err_msg,
    keel::ipc::IpcChannel& channel,
    bool broadcast_others
) {
    CwdResponse resp;
    resp.ok = ok;
    resp.path = engine_.cwd().clone();
    resp.error_msg = keel::String::from(err_msg);

    if (req_id == 0u) {
        auto f = encode_cwd_resp(0u, resp);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_cwd_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
    if (broadcast_others && ok && activeHub_) {
        auto bf = encode_cwd_resp(0u, resp);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
        }
    }
}

void IdeSession::Impl::pushCwdIfChanged(
    keel::StringRef prev_cwd,
    keel::ipc::IpcChannel& channel
) {
    if (engine_.cwd().as_ref() != prev_cwd) {
        pushCwd(0u, true, {}, channel);
    }
}

IdeSession::IdeSession(EngineInitFn initFn) : impl_(keel::make_unique<Impl>(initFn)) {}
IdeSession::~IdeSession() = default;

Engine& IdeSession::engine() noexcept { return impl_->engine_; }
const Engine& IdeSession::engine() const noexcept { return impl_->engine_; }

void IdeSession::Impl::pushVfsDeltaIfEnabled(keel::ipc::IpcChannel& channel) {
    if (!vfsSyncEnabled_) {
        return;
    }
    const keel::u64 cur_pkg_gen = pkg::PackageManager::mutationGeneration();
    const bool include_packages = (cur_pkg_gen != lastSyncedPkgGen_);
    lastSyncedPkgGen_ = cur_pkg_gen;
    keel::Array<keel::ipc::Frame> frames;
    if (!vfsTracker_.captureDeltaFrames(IdeMsgType::VfsSyncEvt, 0u, frames, include_packages)) {
        return;
    }
    for (keel::usize i = 0u; i < frames.size(); ++i) {
        keel::discard(channel.send(frames[i]));
    }
}

void IdeSession::setVfsSandboxRoot(keel::StringRef root) {
    impl_->vfsTracker_.setSandboxRoot(root);
    impl_->vfsTracker_.reset();
    impl_->vfsSyncEnabled_ = true;
}

bool IdeSession::processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    return impl_->processFrame(req, channel);
}

keel::i32 IdeSession::runBlocking(keel::ipc::IpcChannel& channel) {
    return impl_->runBlocking(channel);
}


bool IdeSession::Impl::processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    const IdeMsgType mt = static_cast<IdeMsgType>(req.msg_type);
    switch (mt) {
    case IdeMsgType::VfsSyncReq: {
        if (!vfsSyncEnabled_) {
            vfsSyncEnabled_ = true;
            vfsTracker_.seedBaselineFromDisk(true);
        }
        const auto summary = vfsTracker_.applySyncFrame(req.bytes());
        onVfsSyncedPackages(channel);
        if (summary.scripts_changed) {
            refreshResolverSnapshot();
        }
        return true;
    }
    case IdeMsgType::PingReq: {
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return true;
    }
    case IdeMsgType::CancelReq: {
        if (evalRunning_.load(keel::MemoryOrder::Acquire)) {
            engine_.requestCancel();
            if (nkUiHost_) {
                nkUiHost_->requestCancel();
            }
        }
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return true;
    }
    case IdeMsgType::ShutdownReq: {
        engine_.requestCancel();
        if (nkUiHost_) {
            nkUiHost_->requestCancel();
        }
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return false;
    }
    case IdeMsgType::NkUiEventReq: {
        auto dec = decode_nk_ui_event_req(req.bytes());
        if (dec.is_ok() && nkUiHost_) {
            nkUiHost_->enqueueEvent(keel::move(dec.value()));
        }
        return true;
    }
    case IdeMsgType::HostFileDialogRespReq: {
        auto dec = decode_host_file_dialog_resp_req(req.bytes());
        if (dec.is_ok() && activeFileDlgToken_ != 0u && dec.value().dialog_token == activeFileDlgToken_) {
            activeFileDlgResp_ = keel::move(dec.value());
            hasFileDlgResp_ = true;
        }
        return true;
    }
    case IdeMsgType::UiWidgetEventReq: {
        auto dec = decode_ui_widget_event_req(req.bytes());
        if (dec.is_err()) {
            return true;
        }
        const WireUiWidgetEvent& wev = dec.value();
        m_ui::UiInteractionEvent ev;
        ev.kind = keel::from_underlying<m_ui::UiInteractionKind>(wev.kind);
        ev.figId = wev.fig_node_id;
        ev.nodeId = wev.node_id;
        ev.dialogId = wev.dialog_id;
        ev.boolVal = wev.bool_val;
        ev.index1 = wev.index1;
        ev.row1 = wev.row1;
        ev.col1 = wev.col1;
        ev.scalarVal = wev.scalar_val;
        ev.scalarVal2 = wev.scalar_val2;
        ev.textVal = wev.text_val.clone();
        ev.jsonVal = wev.json_val.clone();
        ev.multiIndices.reserve(wev.multi_indices1.size());
        for (keel::usize i = 0u; i < wev.multi_indices1.size(); ++i) {
            ev.multiIndices.push_back(wev.multi_indices1[i]);
        }

        struct ScopedUiChannel {
            keel::ipc::IpcChannel*& slot;
            keel::ipc::IpcChannel* prev;
            ScopedUiChannel(keel::ipc::IpcChannel*& s, keel::ipc::IpcChannel* cur) noexcept : slot(s), prev(s) {
                slot = cur;
            }
            ~ScopedUiChannel() noexcept { slot = prev; }
        } ui_ch_guard(activeUiChannel_, &channel);
        const bool is_idle = !evalRunning_.load(keel::MemoryOrder::Acquire);
        const bool is_html_ev = (ev.kind == m_ui::UiInteractionKind::HtmlEvent ||
                                 ev.kind == m_ui::UiInteractionKind::HtmlDataChanged);
        bool is_rapid_html_stream = false;
        if (is_html_ev) {
            const keel::u64 now_ns = keel::monotonic_ns();
            if (lastUiHtmlEventNs_ != 0u && (now_ns - lastUiHtmlEventNs_) < 180000000ULL) {
                is_rapid_html_stream = true;
            }
            lastUiHtmlEventNs_ = now_ns;
        }
        const bool is_motion = (ev.kind == m_ui::UiInteractionKind::FigureMouseMove ||
                                ev.kind == m_ui::UiInteractionKind::ChangingScalar ||
                                ev.kind == m_ui::UiInteractionKind::ChangingText ||
                                is_rapid_html_stream);
        const keel::u64 gen_before = currentSceneGeneration(engine_);
        const auto prev_paths = is_motion ? keel::Array<keel::String>{} : snapshotEngineSearchPath();
        const keel::String prev_cwd = is_motion ? keel::String{} : engine_.cwd().clone();
        try {
            if (is_idle) {
                worker_detail::ScopedEngineIoHooks io_hooks(
                    engine_,
                    [&channel](keel::StringRef chunk) {
                        StdoutChunkEvent out_evt;
                        out_evt.eval_request_id = 0u;
                        out_evt.text = keel::String::from(chunk);
                        auto sf = encode_stdout_chunk(out_evt);
                        if (sf.is_ok()) {
                            keel::discard(channel.send(sf.value()));
                        }
                    },
                    [&channel]() {
                        worker_detail::sendClearScreenEvent(0u, channel);
                    }
                );
                m_ui::dispatchUiInteraction(engine_, ev);
            } else {
                m_ui::dispatchUiInteraction(engine_, ev);
            }
        } catch (const keel::Exception& e) {
            StdoutChunkEvent err_evt;
            err_evt.eval_request_id = 0u;
            err_evt.text = keel::format("Callback Error: {}\n", e.what());
            auto sf = encode_stdout_chunk(err_evt);
            if (sf.is_ok()) {
                keel::discard(channel.send(sf.value()));
            }
        } catch (...) {
        }

        if (currentSceneGeneration(engine_) != gen_before) {
            pushWatchedFigureViews(channel, is_motion && (activeHub_ != nullptr));
        }
        if (is_idle && !is_motion) {
            pendingUiIdleSidePush_ = false;
            pushWorkspaceSnap(0u, channel, true);
            pushVfsDeltaIfEnabled(channel);
            pushCwdIfChanged(prev_cwd.as_ref(), channel);
            pushSearchPathIfChanged(prev_paths.as_ref(), channel);
        } else if (is_idle && is_rapid_html_stream) {
            pendingUiIdleSidePush_ = true;
        }
        return true;
    }
    case IdeMsgType::GetPackagesCatalogReq: {
        handleGetPackagesCatalog(req, channel);
        return true;
    }
    case IdeMsgType::PackageOpReq: {
        handlePackageOp(req, channel);
        return true;
    }
    case IdeMsgType::GetDataFormatsReq: {
        const DataFormatsResponse resp = dataFileInspector_.supportedFormats();
        auto f = encode_data_formats_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::GetSignalWindowReq: {
        auto dec = decode_get_signal_window_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetSignalWindowReq", channel);
            return true;
        }
        dataFileInspector_.handleGetSignalWindow(engine_, dec.value(), req.request_id, channel);
        return true;
    }
    case IdeMsgType::ImportInspectedNodeReq: {
        auto dec = decode_import_inspected_node_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed ImportInspectedNodeReq", channel);
            return true;
        }
        const ImportInspectedNodeResponse resp = dataFileInspector_.importNode(engine_, dec.value());
        if (resp.ok && !resp.imported_vars.empty()) {
            pushWorkspaceSnap(0u, channel, true);
        }
        auto f = encode_import_inspected_node_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::EvalReq: {
        handleEval(req, channel, false);
        return true;
    }
    case IdeMsgType::ResetWorkspaceReq: {
        stopDebugIfActive();
        figureWatches_.clear();
        const auto prev_paths = snapshotEngineSearchPath();
        keel::discard(engine_.evalSafe("clear all"));
        refreshResolverSnapshot();
        pushWorkspaceSnap(req.request_id, channel, true);
        pushFigureListIfChanged(channel);
        pushSearchPathIfChanged(prev_paths.as_ref(), channel);
        if (hasAnyTelemetrySubscriber()) {
            pendingTelemetryIdleSettle_ = false;
            EngineTelemetryEvent evt;
            evt.cpu_percent = 0.0f;
            evt.ram_bytes = queryProcessRamBytes();
            pushTelemetryToSubscribers(evt, &channel);
        }
        return true;
    }
    case IdeMsgType::GetWorkspaceReq: {
        VarStatsScope req_scope = workspaceStatsScope_;
        if (decode_get_workspace_req(req.bytes(), req_scope)) {
            bool is_secondary_peer = false;
            if (activeHub_) {
                keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
                for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
                    if (&activeHub_->peers[i]->channel == &channel) {
                        is_secondary_peer = true;
                        break;
                    }
                }
            }
            if (!is_secondary_peer) {
                workspaceStatsScope_ = req_scope;
            }
            pushWorkspaceSnap(req.request_id, channel, false, req_scope);
        } else {
            pushWorkspaceSnap(req.request_id, channel);
        }
        return true;
    }
    case IdeMsgType::GetVarShapeReq: {
        handleGetVarShape(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, dataFileInspector_, req, channel);
        return true;
    }
    case IdeMsgType::GetVarStatsReq: {
        handleGetVarStats(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, dataFileInspector_, req, channel);
        return true;
    }
    case IdeMsgType::GetVarTileReq: {
        handleGetVarTile(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, dataFileInspector_, req, channel);
        return true;
    }
    case IdeMsgType::InspectPathReq: {
        handleInspectPath(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, dataFileInspector_, req, channel);
        return true;
    }
    case IdeMsgType::MutateVarReq: {
        auto dec = decode_mutate_var_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed MutateVarReq", channel);
            return true;
        }
        const MutateVarRequest& mreq = dec.value();
        MutateVarResponse resp;

        if (mreq.root.isDataFile()) {
            resp.ok = false;
            resp.error_msg = keel::String::from("External data files are read-only in the inspector");
            auto f = encode_mutate_var_resp(req.request_id, resp);
            if (f.is_ok()) {
                keel::discard(channel.send(f.value()));
            }
            return true;
        }

        const keel::StringRef root_name = mreq.root.target.as_ref();
        if (mreq.kind == MutateKind::DeleteVar) {
            if (!engine_.removeVariable(root_name)) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", root_name);
            }
        } else if (mreq.kind == MutateKind::RenameVar || mreq.kind == MutateKind::DuplicateVar) {
            const Value* src = engine_.getVariable(root_name);
            if (!src || src->isDeleted() || src->isUnset()) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", root_name);
            } else if (!isValidIdentifier(mreq.new_name.as_ref())) {
                resp.ok = false;
                resp.error_msg = keel::String::from("Invalid variable identifier");
            } else if (root_name != mreq.new_name.as_ref()) {
                Value copy = *src;
                engine_.setVariable(mreq.new_name.as_ref(), keel::move(copy));
                if (mreq.kind == MutateKind::RenameVar) {
                    keel::discard(engine_.removeVariable(root_name));
                }
            }
        } else if (mreq.kind == MutateKind::SetCellExpr) {
            keel::Array<Value> owners;
            keel::String err;
            const DebugSession::Snapshot* snap_ptr = debugSession_.isActive() ? &pausedSnap_ : nullptr;
            const Value* leaf = resolveValuePath(engine_, snap_ptr, root_name, mreq.path.as_ref(), owners, err);
            if (!leaf) {
                resp.ok = false;
                resp.error_msg = keel::move(err);
            } else {
                const keel::String stmt = buildAssignStatement(mreq, *leaf, err);
                if (stmt.empty()) {
                    resp.ok = false;
                    resp.error_msg = keel::move(err);
                } else if (debugSession_.isActive()) {
                    const keel::String dbg_out = debugSession_.eval(stmt.as_ref());
                    keel::discard(debugSession_.takeClearScreen());
                    if (dbg_out.as_ref().starts_with("Error:")) {
                        resp.ok = false;
                        resp.error_msg = dbg_out.clone();
                    }
                } else {
                    worker_detail::ScopedEngineIoHooks io_hooks(engine_, [](keel::StringRef) {}, []() {});
                    const Engine::EvalResult er = engine_.evalSafe(stmt.as_ref());
                    if (!er.ok) {
                        resp.ok = false;
                        resp.error_msg = er.errorMessage.clone();
                    }
                }
            }
        } else {
            const Value* root = engine_.getVariable(root_name);
            if (!root || root->isDeleted() || root->isUnset()) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", root_name);
            } else {
                Value root_copy = *root;
                keel::String err;
                if (!mutateStructAtPath(root_copy, mreq.path.as_ref(), 0u, mreq, err)) {
                    resp.ok = false;
                    resp.error_msg = keel::move(err);
                } else {
                    engine_.setVariable(root_name, keel::move(root_copy));
                }
            }
        }

        if (resp.ok) {
            pushWorkspaceSnap(0u, channel);
            if (hasAnyTelemetrySubscriber()) {
                pendingTelemetryIdleSettle_ = false;
                EngineTelemetryEvent evt;
                evt.cpu_percent = 0.0f;
                evt.ram_bytes = queryProcessRamBytes();
                pushTelemetryToSubscribers(evt, &channel);
            }
        }
        auto f = encode_mutate_var_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::GetCwdReq: {
        pushCwd(req.request_id, true, {}, channel, /*broadcast_others=*/false);
        return true;
    }
    case IdeMsgType::SetCwdReq: {
        auto dec = decode_set_cwd_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed SetCwdReq", channel);
            return true;
        }
        bool ok = false;
        keel::String err_msg;
        try {
            engine_.setCwd(dec.value().path.as_ref());
            ok = true;
            refreshResolverSnapshot();
        } catch (const keel::Exception& e) {
            ok = false;
            err_msg = keel::String::from(e.what());
        } catch (...) {
            ok = false;
            err_msg = keel::String::from("Failed to set working directory");
        }
        pushVfsDeltaIfEnabled(channel);
        pushCwd(req.request_id, ok, err_msg.as_ref(), channel, /*broadcast_others=*/ok);
        return true;
    }
    case IdeMsgType::CompleteReq: {
        handleComplete(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::CheckSyntaxReq: {
        handleCheckSyntax(engine_, req, channel);
        return true;
    }
    case IdeMsgType::ResolveDefinitionReq: {
        refreshResolverSnapshot();
        handleResolveDefinition(copyResolverSnapshot(), req, channel);
        return true;
    }
    case IdeMsgType::GetSearchPathReq: {
        pushSearchPath(req.request_id, true, {}, channel, false);
        return true;
    }
    case IdeMsgType::ModifySearchPathReq: {
        auto dec = decode_modify_search_path_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed ModifySearchPathReq", channel);
            return true;
        }
        const ModifySearchPathRequest& mreq = dec.value();
        try {
            switch (mreq.op) {
            case SearchPathOp::ReplaceAll: {
                const auto existing = snapshotEngineSearchPath();
                for (keel::usize i = 0u; i < existing.size(); ++i) {
                    engine_.rmPath(existing[i].as_ref());
                }
                for (keel::usize i = 0u; i < mreq.paths.size(); ++i) {
                    const keel::StringRef p = mreq.paths[i].as_ref();
                    if (!p.empty() && keel::fs_is_dir(p)) {
                        engine_.addPath(keel::path_normalize(p).as_ref());
                    }
                }
                break;
            }
            case SearchPathOp::AddDir: {
                for (keel::usize i = 0u; i < mreq.paths.size(); ++i) {
                    const keel::StringRef p = mreq.paths[i].as_ref();
                    if (!p.empty() && keel::fs_is_dir(p)) {
                        engine_.addPath(keel::path_normalize(p).as_ref());
                    }
                }
                break;
            }
            case SearchPathOp::AddWithSubfolders: {
                invalidateMatlabGenpathCache();
                keel::Array<keel::String> expanded;
                for (keel::usize i = 0u; i < mreq.paths.size(); ++i) {
                    collectMatlabGenpathDirs(mreq.paths[i].as_ref(), expanded);
                }
                for (keel::usize i = 0u; i < expanded.size(); ++i) {
                    engine_.addPath(expanded[i].as_ref());
                }
                break;
            }
            case SearchPathOp::RemoveDir: {
                const auto existing = snapshotEngineSearchPath();
                for (keel::usize i = 0u; i < existing.size(); ++i) {
                    for (keel::usize j = 0u; j < mreq.paths.size(); ++j) {
                        if (isSameOrSubpathNormalized(existing[i].as_ref(), mreq.paths[j].as_ref()) &&
                            isSameOrSubpathNormalized(mreq.paths[j].as_ref(), existing[i].as_ref())) {
                            engine_.rmPath(existing[i].as_ref());
                            break;
                        }
                    }
                }
                break;
            }
            case SearchPathOp::RemoveWithSubfolders: {
                const auto existing = snapshotEngineSearchPath();
                for (keel::usize i = 0u; i < existing.size(); ++i) {
                    for (keel::usize j = 0u; j < mreq.paths.size(); ++j) {
                        if (isSameOrSubpathNormalized(mreq.paths[j].as_ref(), existing[i].as_ref())) {
                            engine_.rmPath(existing[i].as_ref());
                            break;
                        }
                    }
                }
                break;
            }
            }
            refreshResolverSnapshot();
            pushSearchPath(req.request_id, true, {}, channel, /*broadcast_others=*/true);
        } catch (const keel::Exception& e) {
            pushSearchPath(req.request_id, false, e.what(), channel, false);
        } catch (...) {
            pushSearchPath(req.request_id, false, "Failed to update search path", channel, false);
        }
        return true;
    }
    case IdeMsgType::SyncBreakpointsReq: {
        handleSyncBreakpoints(req);
        return true;
    }
    case IdeMsgType::DebugStartReq: {
        handleDebugStart(req, channel, false);
        return true;
    }
    case IdeMsgType::DebugStepReq: {
        handleDebugStep(req, channel, false);
        return true;
    }
    case IdeMsgType::DebugSelectFrameReq: {
        handleDebugSelectFrame(req, channel);
        return true;
    }
    case IdeMsgType::SetTelemetryReq: {
        handleSetTelemetry(req, channel, nullptr);
        return true;
    }
    case IdeMsgType::OpenClientEndpointReq: {
        handleOpenClientEndpoint(req, channel);
        return true;
    }
    case IdeMsgType::FigureFrameAckReq: {
        return true;
    }
    case IdeMsgType::GetFigureListReq: {
        pushFigureList(req.request_id, channel);
        return true;
    }
    case IdeMsgType::QueryFigureViewReq: {
        auto dec = decode_figure_view_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed QueryFigureViewReq", channel);
            return true;
        }
        const FigureViewResponse resp = buildFigureViewResponse(engine_, dec.value());
        recordFigureWatch(resolveClientId(channel), dec.value(), resp.scene_generation);
        auto f = encode_figure_view_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureHitTestReq: {
        auto dec = decode_figure_hit_test_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureHitTestReq", channel);
            return true;
        }
        const FigureHitTestResponse resp = handleFigureHitTest(engine_, dec.value());
        auto f = encode_figure_hit_test_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureInteractReq: {
        auto dec = decode_figure_interact_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureInteractReq", channel);
            return true;
        }
        const FigureInteractRequest& ireq = dec.value();
        const bool clears_ov =
            ireq.kind == FigureInteractKind::ResetView ||
            ireq.kind == FigureInteractKind::ClearFigure ||
            ireq.kind == FigureInteractKind::CloseFigure ||
            (ireq.kind == FigureInteractKind::ApplyStylePatch &&
             (ireq.patch_op == 0u || ireq.patch_op == 1u || ireq.patch_op == 2u ||
              ireq.patch_op == 5u || ireq.patch_op == 6u || ireq.patch_op == 7u));
        if (clears_ov) {
            clearFigureWatchOverrides(ireq.fig_node_id, ireq.axes_node_id);
        }
        const FigureInteractResponse resp = handleFigureInteract(engine_, ireq);
        pushFigureListIfChanged(channel);
        auto f = encode_figure_interact_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureExportReq: {
        auto dec = decode_figure_export_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureExportReq", channel);
            return true;
        }
        const FigureExportResponse resp = handleFigureExport(engine_, dec.value());
        pushVfsDeltaIfEnabled(channel);
        auto f = encode_figure_export_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    default:
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::InvalidData), "Unknown IDE message type", channel);
        return true;
    }
}


} // namespace numkit::ide
