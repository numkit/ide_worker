#include "session/nk_ui_worker_host.hpp"

#include <keel/math.h>

namespace numkit::ide {

namespace {

class WireCanvasRecorder final : public numkit::nk_lang::UiCanvas {
public:
    explicit WireCanvasRecorder(keel::Array<WireNkUiCmd>& cmds) noexcept : cmds_(cmds) {}

    void fillRect(const numkit::nk_lang::UiRect& rect, keel::u32 rgba) override {
        WireNkUiCmd c;
        c.kind = NkUiCmdKind::CanvasFillRect;
        c.f0 = rect.x;
        c.f1 = rect.y;
        c.f2 = rect.w;
        c.f3 = rect.h;
        c.rgba = rgba;
        cmds_.push_back(keel::move(c));
    }

    void fillRoundedRect(const numkit::nk_lang::UiRect& rect, keel::f64 radius, keel::u32 rgba) override {
        WireNkUiCmd c;
        c.kind = NkUiCmdKind::CanvasFillRoundedRect;
        c.f0 = rect.x;
        c.f1 = rect.y;
        c.f2 = rect.w;
        c.f3 = rect.h;
        c.f4 = radius;
        c.rgba = rgba;
        cmds_.push_back(keel::move(c));
    }

    void strokePolyline(const numkit::nk_lang::UiRect& rect, keel::ArrayRef<keel::f64> samples,
                        keel::i64 gridDivs, keel::f64 minY, keel::f64 maxY,
                        keel::u32 rgba, keel::f64 lineWidth) override {
        WireNkUiCmd c;
        c.kind = NkUiCmdKind::CanvasStrokePolyline;
        c.f0 = rect.x;
        c.f1 = rect.y;
        c.f2 = rect.w;
        c.f3 = rect.h;
        c.f4 = minY;
        c.f5 = maxY;
        c.i0 = gridDivs;
        c.rgba = rgba;
        c.s0 = keel::String{};
        if (lineWidth != 1.5) {
            c.i1 = keel::as<keel::i64>(keel::round_i64(lineWidth * 1000.0));
        }
        if (!samples.empty()) {
            const keel::usize count = keel::min<keel::usize>(samples.size(), 65536u);
            c.samples.resize(count, 0.0);
            keel::mem_copy(c.samples.data(), samples.data(), count * sizeof(keel::f64));
        }
        cmds_.push_back(keel::move(c));
    }

    void drawText(const numkit::nk_lang::UiRect& rect, keel::StringRef text, keel::u32 rgba,
                  keel::f64 fontSize, keel::StringRef align) override {
        WireNkUiCmd c;
        c.kind = NkUiCmdKind::CanvasDrawText;
        c.f0 = rect.x;
        c.f1 = rect.y;
        c.f2 = rect.w;
        c.f3 = rect.h;
        c.f4 = fontSize;
        c.rgba = rgba;
        c.s0 = keel::String::from(text);
        c.s1 = keel::String::from(align);
        cmds_.push_back(keel::move(c));
    }

private:
    keel::Array<WireNkUiCmd>& cmds_;
};

} // namespace

void NkUiWorkerHost::setActiveChannel(keel::ipc::IpcChannel* ch, bool hub_mode) noexcept {
    keel::LockGuard<keel::Mutex> lock(eventMutex_);
    activeChannel_ = ch;
    hubMode_ = hub_mode;
}

void NkUiWorkerHost::enqueueEvent(WireNkUiEvent ev) {
    {
        keel::LockGuard<keel::Mutex> lock(eventMutex_);
        if (ev.kind == NkUiEventKind::SetF64) {
            for (keel::usize i = 0u; i < events_.size(); ++i) {
                if (events_[i].kind == NkUiEventKind::SetF64 && events_[i].site_id == ev.site_id) {
                    events_[i].f_val = ev.f_val;
                    eventCv_.notify_one();
                    return;
                }
            }
        }
        events_.push_back(keel::move(ev));
    }
    eventCv_.notify_one();
}

void NkUiWorkerHost::requestCancel() noexcept {
    cancelFlag_.store(true, keel::MemoryOrder::Release);
    eventCv_.notify_all();
}

void NkUiWorkerHost::resetCancel() noexcept {
    cancelFlag_.store(false, keel::MemoryOrder::Release);
}

void NkUiWorkerHost::wake() noexcept {
    wakeFlag_.store(true, keel::MemoryOrder::Release);
    eventCv_.notify_all();
}

void NkUiWorkerHost::toast(keel::StringRef message, keel::StringRef variant) {
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::Toast;
    c.s0 = keel::String::from(message);
    c.s1 = keel::String::from(variant);
    pendingToasts_.push_back(keel::move(c));
}

void NkUiWorkerHost::pushBoxCmd(NkUiCmdKind kind, keel::u64 siteId, const numkit::nk_lang::UiBoxOpts& opts) {
    WireNkUiCmd c;
    c.kind = kind;
    c.site_id = siteId;
    c.f0 = opts.gap;
    c.f1 = opts.padding;
    c.f2 = opts.width;
    c.f3 = opts.height;
    c.f4 = opts.maxHeight;
    c.f5 = opts.border.width;
    c.b0 = opts.border.set;
    if (opts.border.set) {
        c.i0 = keel::as<keel::i64>(keel::round_i64(opts.border.radius * 100.0));
    }
    cmds_.push_back(keel::move(c));
}

void NkUiWorkerHost::pushScopeEnd() {
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::ScopeEnd;
    cmds_.push_back(keel::move(c));
}

void NkUiWorkerHost::card(keel::u64 siteId, const numkit::nk_lang::UiBoxOpts& opts, keel::FunctionRef<void()> body) {
    pushBoxCmd(NkUiCmdKind::CardBegin, siteId, opts);
    body();
    pushScopeEnd();
}

void NkUiWorkerHost::row(keel::u64 siteId, const numkit::nk_lang::UiBoxOpts& opts, keel::FunctionRef<void()> body) {
    pushBoxCmd(NkUiCmdKind::RowBegin, siteId, opts);
    body();
    pushScopeEnd();
}

void NkUiWorkerHost::column(keel::u64 siteId, const numkit::nk_lang::UiBoxOpts& opts, keel::FunctionRef<void()> body) {
    pushBoxCmd(NkUiCmdKind::ColumnBegin, siteId, opts);
    body();
    pushScopeEnd();
}

void NkUiWorkerHost::splitView(keel::u64 siteId, keel::f64 ratio, bool vertical, keel::FunctionRef<void()> body) {
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::SplitViewBegin;
    c.site_id = siteId;
    c.f0 = ratio;
    c.b0 = vertical;
    cmds_.push_back(keel::move(c));
    body();
    pushScopeEnd();
}

void NkUiWorkerHost::tabBar(keel::u64 siteId, keel::FunctionRef<void()> body) {
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::TabBarBegin;
    c.site_id = siteId;
    cmds_.push_back(keel::move(c));
    body();
    pushScopeEnd();
}

void NkUiWorkerHost::tab(keel::u64 siteId, keel::StringRef title, keel::FunctionRef<void()> body) {
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::TabBegin;
    c.site_id = siteId;
    c.s0 = keel::String::from(title);
    cmds_.push_back(keel::move(c));
    body();
    pushScopeEnd();
}

void NkUiWorkerHost::modal(keel::u64 siteId, keel::StringRef title,
                           keel::FunctionRef<void()> onClose, keel::FunctionRef<void()> body) {
    if (activeEvent_.kind == NkUiEventKind::ModalClose && activeEvent_.site_id == siteId) {
        activeEvent_.kind = NkUiEventKind::None;
        frameMutated_ = true;
        if (onClose) {
            onClose();
        }
    }
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::ModalBegin;
    c.site_id = siteId;
    c.s0 = keel::String::from(title);
    cmds_.push_back(keel::move(c));
    body();
    pushScopeEnd();
}

void NkUiWorkerHost::scrollArea(keel::u64 siteId, const numkit::nk_lang::UiBoxOpts& opts, keel::FunctionRef<void()> body) {
    pushBoxCmd(NkUiCmdKind::ScrollAreaBegin, siteId, opts);
    body();
    pushScopeEnd();
}

void NkUiWorkerHost::heading(keel::u64 siteId, keel::StringRef text, keel::i64 level) {
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::Heading;
    c.site_id = siteId;
    c.s0 = keel::String::from(text);
    c.i0 = level;
    cmds_.push_back(keel::move(c));
}

void NkUiWorkerHost::label(keel::u64 siteId, keel::StringRef text) {
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::Label;
    c.site_id = siteId;
    c.s0 = keel::String::from(text);
    cmds_.push_back(keel::move(c));
}

bool NkUiWorkerHost::button(keel::u64 siteId, keel::StringRef text,
                            keel::StringRef icon, keel::StringRef variant) {
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::Button;
    c.site_id = siteId;
    c.s0 = keel::String::from(text);
    c.s1 = keel::String::from(icon);
    c.s2 = keel::String::from(variant);
    cmds_.push_back(keel::move(c));
    if (activeEvent_.kind == NkUiEventKind::Click && activeEvent_.site_id == siteId) {
        activeEvent_.kind = NkUiEventKind::None;
        frameMutated_ = true;
        return true;
    }
    return false;
}

bool NkUiWorkerHost::slider(keel::u64 siteId, keel::f64& ioVal,
                            keel::f64 minVal, keel::f64 maxVal, keel::StringRef format) {
    bool changed = false;
    if (activeEvent_.kind == NkUiEventKind::SetF64 && activeEvent_.site_id == siteId) {
        activeEvent_.kind = NkUiEventKind::None;
        const keel::f64 clamped = keel::clamp(activeEvent_.f_val, minVal, maxVal);
        if (clamped != ioVal) {
            ioVal = clamped;
            changed = true;
            frameMutated_ = true;
        }
    }
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::Slider;
    c.site_id = siteId;
    c.f0 = ioVal;
    c.f1 = minVal;
    c.f2 = maxVal;
    c.s0 = keel::String::from(format);
    cmds_.push_back(keel::move(c));
    return changed;
}

bool NkUiWorkerHost::stepSlider(keel::u64 siteId, keel::f64& ioVal,
                                keel::f64 minVal, keel::f64 maxVal,
                                keel::f64 step, keel::StringRef format) {
    bool changed = false;
    if (activeEvent_.kind == NkUiEventKind::SetF64 && activeEvent_.site_id == siteId) {
        activeEvent_.kind = NkUiEventKind::None;
        keel::f64 v = keel::clamp(activeEvent_.f_val, minVal, maxVal);
        if (step > 0.0) {
            v = keel::clamp(minVal + keel::round((v - minVal) / step) * step, minVal, maxVal);
        }
        if (v != ioVal) {
            ioVal = v;
            changed = true;
            frameMutated_ = true;
        }
    }
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::StepSlider;
    c.site_id = siteId;
    c.f0 = ioVal;
    c.f1 = minVal;
    c.f2 = maxVal;
    c.f3 = step;
    c.s0 = keel::String::from(format);
    cmds_.push_back(keel::move(c));
    return changed;
}

bool NkUiWorkerHost::toggleSwitch(keel::u64 siteId, bool& ioVal, keel::StringRef text) {
    bool changed = false;
    if (activeEvent_.kind == NkUiEventKind::SetBool && activeEvent_.site_id == siteId) {
        activeEvent_.kind = NkUiEventKind::None;
        if (activeEvent_.b_val != ioVal) {
            ioVal = activeEvent_.b_val;
            changed = true;
            frameMutated_ = true;
        }
    }
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::ToggleSwitch;
    c.site_id = siteId;
    c.b0 = ioVal;
    c.s0 = keel::String::from(text);
    cmds_.push_back(keel::move(c));
    return changed;
}

bool NkUiWorkerHost::checkbox(keel::u64 siteId, bool& ioVal, keel::StringRef text) {
    bool changed = false;
    if (activeEvent_.kind == NkUiEventKind::SetBool && activeEvent_.site_id == siteId) {
        activeEvent_.kind = NkUiEventKind::None;
        if (activeEvent_.b_val != ioVal) {
            ioVal = activeEvent_.b_val;
            changed = true;
            frameMutated_ = true;
        }
    }
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::Checkbox;
    c.site_id = siteId;
    c.b0 = ioVal;
    c.s0 = keel::String::from(text);
    cmds_.push_back(keel::move(c));
    return changed;
}

bool NkUiWorkerHost::inputField(keel::u64 siteId, keel::String& ioVal, keel::StringRef placeholder) {
    bool changed = false;
    if (activeEvent_.kind == NkUiEventKind::SetString && activeEvent_.site_id == siteId) {
        activeEvent_.kind = NkUiEventKind::None;
        if (activeEvent_.s_val != ioVal) {
            ioVal = keel::move(activeEvent_.s_val);
            changed = true;
            frameMutated_ = true;
        }
    }
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::InputField;
    c.site_id = siteId;
    c.s0 = ioVal.clone();
    c.s1 = keel::String::from(placeholder);
    cmds_.push_back(keel::move(c));
    return changed;
}

bool NkUiWorkerHost::select(keel::u64 siteId, keel::i64& ioIndex1,
                            keel::ArrayRef<keel::String> items, keel::StringRef placeholder) {
    bool changed = false;
    if (activeEvent_.kind == NkUiEventKind::SetIndex && activeEvent_.site_id == siteId) {
        activeEvent_.kind = NkUiEventKind::None;
        const keel::i64 maxIdx = keel::as<keel::i64>(items.size());
        const keel::i64 idx = (maxIdx > 0) ? keel::clamp<keel::i64>(activeEvent_.i_val, 1, maxIdx) : 0;
        if (idx != ioIndex1) {
            ioIndex1 = idx;
            changed = true;
            frameMutated_ = true;
        }
    }
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::Select;
    c.site_id = siteId;
    c.i0 = ioIndex1;
    c.s0 = keel::String::from(placeholder);
    c.items.reserve(items.size());
    for (keel::usize i = 0u; i < items.size(); ++i) {
        c.items.push_back(items[i].clone());
    }
    cmds_.push_back(keel::move(c));
    return changed;
}

void NkUiWorkerHost::setCanvasSize(keel::u64 siteId, keel::f64 w, keel::f64 h) {
    const keel::f64 cw = keel::max(32.0, w);
    const keel::f64 ch = keel::max(32.0, h);
    for (keel::usize i = 0u; i < canvasSizes_.size(); ++i) {
        if (canvasSizes_[i].site_id == siteId) {
            canvasSizes_[i].w = cw;
            canvasSizes_[i].h = ch;
            return;
        }
    }
    canvasSizes_.push_back(CanvasSize{siteId, cw, ch});
}

numkit::nk_lang::UiRect NkUiWorkerHost::lookupCanvasRect(keel::u64 siteId, keel::f64 defW, keel::f64 defH) const noexcept {
    for (keel::usize i = 0u; i < canvasSizes_.size(); ++i) {
        if (canvasSizes_[i].site_id == siteId) {
            return numkit::nk_lang::UiRect{0.0, 0.0, canvasSizes_[i].w, canvasSizes_[i].h};
        }
    }
    return numkit::nk_lang::UiRect{0.0, 0.0, (defW > 0.0) ? defW : 640.0, (defH > 0.0) ? defH : 180.0};
}

void NkUiWorkerHost::canvasWidget(
    keel::u64 siteId, keel::f64 width, keel::f64 height,
    keel::FunctionRef<void(numkit::nk_lang::UiCanvas&, const numkit::nk_lang::UiRect&)> draw
) {
    const numkit::nk_lang::UiRect rect = lookupCanvasRect(siteId, width, height);
    WireNkUiCmd c;
    c.kind = NkUiCmdKind::CanvasWidget;
    c.site_id = siteId;
    c.f0 = width;
    c.f1 = height;
    c.f2 = rect.w;
    c.f3 = rect.h;
    cmds_.push_back(keel::move(c));

    if (draw) {
        WireCanvasRecorder rec(cmds_);
        draw(rec, rect);
    }
    pushScopeEnd();
}

void NkUiWorkerHost::runPassWithSettle(keel::FunctionRef<void()> viewPass) {
    for (keel::u32 pass = 0u; pass < 4u; ++pass) {
        cmds_.clear();
        if (!pendingToasts_.empty()) {
            for (keel::usize i = 0u; i < pendingToasts_.size(); ++i) {
                cmds_.push_back(keel::move(pendingToasts_[i]));
            }
            pendingToasts_.clear();
        }
        frameMutated_ = false;
        viewPass();
        activeEvent_ = WireNkUiEvent{};
        if (!frameMutated_) {
            break;
        }
    }
}

void NkUiWorkerHost::sendTree(const numkit::nk_lang::UiRunOpts& opts, bool active) {
    keel::ipc::IpcChannel* ch = nullptr;
    {
        keel::LockGuard<keel::Mutex> lock(eventMutex_);
        ch = activeChannel_;
    }
    if (ch == nullptr || !ch->is_open()) {
        return;
    }
    WireNkUiTree tree;
    tree.active = active;
    tree.title = opts.title.clone();
    tree.width = opts.width;
    tree.height = opts.height;
    tree.revision = ++rev_;
    if (active) {
        tree.cmds.reserve(cmds_.size());
        for (keel::usize i = 0u; i < cmds_.size(); ++i) {
            tree.cmds.push_back(cmds_[i].clone());
        }
    }
    auto f = encode_nk_ui_tree_evt(tree);
    if (f.is_ok()) {
        keel::discard(ch->send(f.value()));
    }
}

bool NkUiWorkerHost::waitNextEvent(WireNkUiEvent& outEv, bool& outWoke) {
    outWoke = false;
    for (;;) {
        if (cancelFlag_.load(keel::MemoryOrder::Acquire)) {
            return false;
        }
        keel::ipc::IpcChannel* singleCh = nullptr;
        {
            keel::UniqueLock<keel::Mutex> lock(eventMutex_);
            if (!events_.empty()) {
                outEv = keel::move(events_[0u]);
                events_.remove_at(0u);
                return true;
            }
            if (wakeFlag_.exchange(false, keel::MemoryOrder::AcqRel)) {
                outWoke = true;
                return true;
            }
            if (hubMode_) {
                eventCv_.wait(lock, [&]() {
                    return !events_.empty()
                        || wakeFlag_.load(keel::MemoryOrder::Acquire)
                        || cancelFlag_.load(keel::MemoryOrder::Acquire);
                });
                continue;
            }
            singleCh = activeChannel_;
        }

        if (singleCh == nullptr || !singleCh->is_open()) {
            return false;
        }
        auto rx = singleCh->recv_timeout(100ULL);
        if (rx.is_ok()) {
            const keel::ipc::Frame& fr = rx.value();
            const IdeMsgType mt = static_cast<IdeMsgType>(fr.msg_type);
            if (mt == IdeMsgType::NkUiEventReq) {
                auto dec = decode_nk_ui_event_req(fr.bytes());
                if (dec.is_ok()) {
                    outEv = keel::move(dec.value());
                    return true;
                }
            } else if (mt == IdeMsgType::CancelReq || mt == IdeMsgType::ShutdownReq) {
                keel::discard(singleCh->send(keel::to_underlying(IdeMsgType::PongResp), fr.request_id));
                cancelFlag_.store(true, keel::MemoryOrder::Release);
                return false;
            } else if (mt == IdeMsgType::PingReq) {
                keel::discard(singleCh->send(keel::to_underlying(IdeMsgType::PongResp), fr.request_id));
            }
        }
    }
}

void NkUiWorkerHost::run(const numkit::nk_lang::UiRunOpts& opts, keel::FunctionRef<void()> viewPass) {
    {
        keel::LockGuard<keel::Mutex> lock(eventMutex_);
        events_.clear();
        canvasSizes_.clear();
        pendingToasts_.clear();
        cmds_.clear();
    }
    activeEvent_ = WireNkUiEvent{};
    wakeFlag_.store(false, keel::MemoryOrder::Release);
    cancelFlag_.store(false, keel::MemoryOrder::Release);
    running_.store(true, keel::MemoryOrder::Release);

    struct RunGuard {
        NkUiWorkerHost& self;
        const numkit::nk_lang::UiRunOpts& opts;
        ~RunGuard() noexcept {
            self.running_.store(false, keel::MemoryOrder::Release);
            self.cmds_.clear();
            self.sendTree(opts, false);
        }
    } guard{*this, opts};

    keel::i32 frames = 0;
    runPassWithSettle(viewPass);
    sendTree(opts, true);
    ++frames;

    if (opts.maxFrames > 0 && frames >= opts.maxFrames) {
        return;
    }

    for (;;) {
        WireNkUiEvent ev;
        bool woke = false;
        if (!waitNextEvent(ev, woke)) {
            break;
        }
        if (woke) {
            activeEvent_ = WireNkUiEvent{};
        } else if (ev.kind == NkUiEventKind::StopApp) {
            break;
        } else if (ev.kind == NkUiEventKind::CanvasResize) {
            setCanvasSize(ev.site_id, ev.w, ev.h);
            activeEvent_ = WireNkUiEvent{};
        } else {
            activeEvent_ = keel::move(ev);
        }

        runPassWithSettle(viewPass);
        sendTree(opts, true);
        ++frames;
        if (opts.maxFrames > 0 && frames >= opts.maxFrames) {
            break;
        }
    }
}

} // namespace numkit::ide
