#include "ShareRedirector.hpp"
#include "CaptureSessions.hpp"
#include "ChangeEvent.hpp"

#include <src/Compositor.hpp>
#include <src/config/shared/actions/ConfigActions.hpp>
#include <src/desktop/state/FocusState.hpp>
#include <src/desktop/state/ViewQuery.hpp>
#include <src/desktop/state/ViewState.hpp>
#include <src/desktop/state/WindowState.hpp>
#include <src/desktop/view/window/Window.hpp>
#include <src/helpers/Format.hpp>
#include <src/helpers/cm/ColorManagement.hpp>
#include <src/managers/eventLoop/EventLoopManager.hpp>
#include <src/managers/eventLoop/EventLoopTimer.hpp>
#include <src/managers/screenshare/ScreenshareManager.hpp>
#include <src/protocols/types/Buffer.hpp>
#include <src/render/Context.hpp>
#include <src/render/Renderer.hpp>
#include <src/render/pass/ClearPassElement.hpp>
#include <src/state/MonitorState.hpp>
#include <src/workspace/HLWorkspace.hpp>

#include <hyprgraphics/egl/Egl.hpp>
#include <hyprland-toplevel-export-v1.hpp>

#include <algorithm>
#include <format>
#include <tuple>

using namespace HyprShare;
using namespace Hyprgraphics::Egl;

// A capture is "active" if it asked for a frame this recently, or still holds a frame object (a
// static window, or a placeholder waiting on a throttled copy, keeps one alive).
static constexpr auto ACTIVE_TIMEOUT = std::chrono::milliseconds(1000);
// Inactive captures are forgotten after this long; a share that resumes just starts a new record.
static constexpr auto FORGET_TIMEOUT = std::chrono::seconds(10);
// Tag/prune/release cadence while anything is tracked. Disarmed when idle: no wakeups otherwise.
static constexpr auto TICK_INTERVAL = std::chrono::milliseconds(250);
// Placeholder frame pacing: ~10 fps of black is plenty and keeps the copy path cheap.
static constexpr auto PLACEHOLDER_THROTTLE = std::chrono::milliseconds(100);

static uintptr_t      addressOf(const PHLWINDOW& window) {
    return rc<uintptr_t>(window.get());
}

static std::string addressString(uintptr_t address) {
    return std::format("0x{:x}", address);
}

static std::string jsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (const char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (sc<unsigned char>(c) < 0x20)
                    out += std::format("\\u{:04x}", sc<unsigned>(c));
                else
                    out += c;
        }
    }
    return out;
}

// `{"address": ..., "alive": ..., "class": ..., "title": ...}` for a possibly-dead window.
static std::string windowJSON(const PHLWINDOWREF& ref, uintptr_t addressIfDead) {
    const auto WINDOW = ref.lock();
    if (!WINDOW)
        return std::format(R"({{"address": "{}", "alive": false}})", addressString(addressIfDead));

    return std::format(R"({{"address": "{}", "alive": true, "mapped": {}, "class": "{}", "title": "{}"}})", addressString(addressOf(WINDOW)), WINDOW->mapped(),
                       jsonEscape(WINDOW->metadata().appID()), jsonEscape(WINDOW->metadata().title()));
}

// Tag on every window while any share is active, so styling (border rules, ...) can differ in share mode.
static constexpr const char* MODE_TAG = "screenshare-mode";

static void                  setModeTag(const PHLWINDOW& window, bool on) {
    if (!window || !window->mapped())
        return;

    std::ignore = Config::Actions::tag(std::format("{}{}", on ? "+" : "-", MODE_TAG), window);
}

static void setSharedTag(const PHLWINDOW& window, bool shared) {
    // Same path as the `tagwindow` dispatcher: applies the tag, re-evaluates rules, refreshes decorations.
    if (!window || !window->mapped())
        return;

    std::ignore = Config::Actions::tag(std::format("{}{}", shared ? "+" : "-", SHARED_TAG), window);
}

CShareRedirector::CShareRedirector() {
    m_timer = makeShared<CEventLoopTimer>(std::nullopt, [this](SP<CEventLoopTimer> self, void* data) { onTick(); }, nullptr);
    g_pEventLoopManager->addTimer(m_timer);
}

CShareRedirector::~CShareRedirector() {
    // Leave nothing behind on unload: no listeners pointing into unmapped plugin code, no timer, no tags.
    for (auto& watch : m_frameWatches) {
        wl_list_remove(&watch->listener.link);
    }
    m_frameWatches.clear();
    for (auto& watch : m_clientWatches) {
        wl_list_remove(&watch->listener.link);
    }
    m_clientWatches.clear();

    // Placeholder frames: answer any still open (so the client doesn't hang), then DISOWN the
    // resources rather than destroy them. These are CLIENT-created objects; destroying one from the
    // server (which the wrapper destructor would do) leaves the client with a stale proxy, and its
    // next request on that id posts wl_display error 0 (invalid object) — the very crash we're
    // avoiding. Clearing the resource's user_data makes the wrapper destructor leave the wl_resource
    // alive; with user_data null its copy/destroy stubs become no-ops, so no freed lambda is ever
    // called, and the client destroys the object itself in the normal way.
    for (auto& ph : m_placeholders) {
        if (ph->copyTimer) {
            ph->copyTimer->cancel();
            g_pEventLoopManager->removeTimer(ph->copyTimer);
        }
        if ((ph->copyAsked || ph->failPending) && !ph->answered && ph->resource && ph->resource->resource())
            ph->resource->sendFailed();
        if (ph->resource && ph->resource->resource())
            wl_resource_set_user_data(ph->resource->resource(), nullptr);
    }
    m_placeholders.clear();

    if (m_timer) {
        m_timer->cancel();
        g_pEventLoopManager->removeTimer(m_timer);
    }

    // At compositor shutdown the windows are about to go anyway; don't re-run their rules.
    if (g_pCompositor && g_pCompositor->m_isShuttingDown)
        return;

    for (const auto& ref : m_tagged) {
        setSharedTag(ref.lock(), false);
    }
    for (const auto& ref : m_modeTagged) {
        setModeTag(ref.lock(), false);
    }
}

CShareRedirector::SCapture* CShareRedirector::captureByID(uint64_t id) {
    const auto IT = std::ranges::find_if(m_captures, [id](const auto& c) { return c.id == id; });
    return IT == m_captures.end() ? nullptr : &*IT;
}

CShareRedirector::SCapture* CShareRedirector::findCapture(wl_client* client, const PHLWINDOW& requested) {
    if (requested) {
        const auto IT = std::ranges::find_if(m_captures, [&](const auto& c) { return c.client == client && c.origin.lock() == requested; });
        return IT == m_captures.end() ? nullptr : &*IT;
    }

    // The portal's handle resolves to no window (the picked window closed, but XDPH keeps the handle).
    // All we know is the client. Pick one of its captures whose origin is dead — preferring a
    // FOLLOW_TARGET one, whose live target we can keep serving. Captures of one client are otherwise
    // indistinguishable here, but they share a mode after any share/clear, so it doesn't matter which.
    const auto DEAD = [&](const auto& c) { return c.client == client && c.origin.expired(); };
    auto       it   = std::ranges::find_if(m_captures, [&](const auto& c) { return DEAD(c) && c.mode == SCapture::FOLLOW_TARGET && !c.nothing; });
    if (it == m_captures.end())
        it = std::ranges::find_if(m_captures, DEAD);
    return it == m_captures.end() ? nullptr : &*it;
}

bool CShareRedirector::isActive(const SCapture& capture, Time::steady_tp now) const {
    return capture.outstandingFrames > 0 || now - capture.lastSeen < ACTIVE_TIMEOUT;
}

PHLWINDOW CShareRedirector::validTarget() const {
    const auto TARGET = m_target.lock();
    return TARGET && TARGET->mapped() ? TARGET : nullptr;
}

PHLMONITOR CShareRedirector::placeholderMonitor(const SCapture& capture) const {
    if (const auto M = capture.monitor.lock(); M && State::monitorState()->contains(M))
        return M;
    // The recorded monitor is gone; any live monitor will do as the off-screen render target.
    const auto& MONS = State::monitorState()->monitors();
    return MONS.empty() ? nullptr : MONS.front();
}

void CShareRedirector::recordConstraints(SCapture& capture, const PHLWINDOW& window) {
    // Read the EXACT size/format the compositor will advertise for (client, window): its managed
    // session already exists (the portal is actively capturing it), and the original will reuse it.
    // The session is owned by a CUniquePointer, so we must NOT .lock() the weak ref (that asserts in
    // hyprutils) — reach through operator-> instead.
    const auto SESSION = Screenshare::mgr()->getManagedSession(capture.client, window);
    if (SESSION.expired())
        return;

    capture.size            = SESSION->bufferSize();
    const auto& FORMATS     = SESSION->allowedFormats();
    capture.format          = FORMATS.empty() ? 0 : FORMATS.front();
    capture.monitor         = SESSION->monitor();
    capture.haveConstraints = capture.size.x >= 1 && capture.size.y >= 1;
}

// Decide what to serve, mutating the capture's mode / nothing / served state. Null => placeholder.
PHLWINDOW CShareRedirector::serveWindow(SCapture& capture) {
    PHLWINDOW wanted;
    if (!capture.nothing) {
        if (capture.mode == SCapture::FOLLOW_TARGET)
            wanted = validTarget();
        else if (const auto O = capture.origin.lock(); O && O->mapped())
            wanted = O;
    }

    if (wanted) {
        recordConstraints(capture, wanted);
        capture.served = wanted;
        return wanted;
    }

    // Nothing live to serve. Enter the sticky NOTHING state: from here only an explicit share/clear
    // (never a window reappearing, never a recycled address) leaves it.
    if (!capture.nothing) {
        capture.nothing      = true;
        capture.pausedByUser = false;
        LOG(Log::DEBUG, "[hyprshare] capture {} entered NOTHING (served window gone); serving placeholder", capture.id);
    }
    capture.served = {};
    return nullptr;
}

size_t CShareRedirector::placeholderCount(uint64_t captureID) const {
    return std::ranges::count_if(m_placeholders, [captureID](const auto& p) { return p->captureID == captureID; });
}

CShareRedirector::SServeDecision CShareRedirector::onCaptureRequest(wl_client* client, PHLWINDOW requested) {
    // Right after sharestop the clients it stopped are refused for a grace window, so a portal's
    // immediate retry cannot restart the share. No capture record is created for them.
    if (captureSessions() && captureSessions()->refused(client))
        return {.action = ACT_FAIL_LATER};

    const auto NOW     = Time::steadyNow();
    auto*      capture = findCapture(client, requested);

    if (!capture) {
        if (!requested) {
            // Untracked client asking for a dead/unknown handle: we have no size to serve a
            // placeholder, and the original would drop the request without a resource (the crash).
            // Create the resource ourselves and send `failed` — the portal re-requests, never hangs.
            return {.action = ACT_FAIL};
        }

        pid_t pid = -1;
        wl_client_get_credentials(client, &pid, nullptr, nullptr); // client is live: we are inside its request
        watchClient(client);

        capture = &m_captures.emplace_back(SCapture{
            .id           = m_nextCaptureID++,
            .client       = client,
            .pid          = pid,
            .origin       = requested,
            .originAddr   = addressOf(requested),
            .lastSeen     = NOW,
            .lastRetarget = NOW,
        });
    }

    capture->lastSeen = NOW;

    const auto SERVED = serveWindow(*capture);
    updateTags();
    armTimer();

    if (SERVED)
        return {.action = ACT_SERVE, .window = SERVED, .captureID = capture->id};

    // NOTHING: placeholder if we know a size, else fail (never reached once a capture served once).
    return {.action = capture->haveConstraints ? ACT_PLACEHOLDER : ACT_FAIL, .captureID = capture->id};
}

void CShareRedirector::watchFrame(wl_client* client, uint32_t frameID, uint64_t captureID) {
    auto* const RESOURCE = wl_client_get_object(client, frameID);
    auto* const CAPTURE  = captureByID(captureID);
    if (!RESOURCE || !CAPTURE)
        return;

    auto& watch            = m_frameWatches.emplace_back(makeUnique<SFrameWatch>());
    watch->captureID       = captureID;
    watch->owner           = this;
    watch->listener.notify = &CShareRedirector::onFrameDestroyedThunk;
    wl_resource_add_destroy_listener(RESOURCE, &watch->listener);

    CAPTURE->outstandingFrames++;
}

void CShareRedirector::watchClient(wl_client* client) {
    if (std::ranges::any_of(m_clientWatches, [client](const auto& w) { return w->client == client; }))
        return;

    auto& watch            = m_clientWatches.emplace_back(makeUnique<SClientWatch>());
    watch->client          = client;
    watch->owner           = this;
    watch->listener.notify = &CShareRedirector::onClientDestroyedThunk;
    wl_client_add_destroy_listener(client, &watch->listener);
}

void CShareRedirector::onClientDestroyedThunk(wl_listener* listener, void* data) {
    SClientWatch* watch = wl_container_of(listener, watch, listener);
    watch->owner->onClientDestroyed(watch);
}

void CShareRedirector::onClientDestroyed(SClientWatch* watch) {
    // Fires before the client's resources are torn down; their frame/placeholder callbacks then find
    // no capture and do nothing. libwayland's final emit already unlinked the listener.
    const auto CLIENT = watch->client;
    std::erase_if(m_captures, [CLIENT](const auto& c) { return c.client == CLIENT; });
    std::erase_if(m_clientWatches, [watch](const auto& w) { return w.get() == watch; });
    updateTags();
    armTimer();
}

void CShareRedirector::onFrameDestroyedThunk(wl_listener* listener, void* data) {
    SFrameWatch* watch = wl_container_of(listener, watch, listener);
    watch->owner->onFrameDestroyed(watch);
}

void CShareRedirector::onFrameDestroyed(SFrameWatch* watch) {
    if (auto* const CAPTURE = captureByID(watch->captureID); CAPTURE && CAPTURE->outstandingFrames > 0)
        CAPTURE->outstandingFrames--;

    std::erase_if(m_frameWatches, [watch](const auto& w) { return w.get() == watch; });
    armTimer();
}

void CShareRedirector::placeholderFrame(wl_client* client, uint32_t version, uint32_t frameID, uint64_t captureID) {
    auto* const CAPTURE = captureByID(captureID);
    if (!CAPTURE || !CAPTURE->haveConstraints) {
        failFrame(client, version, frameID);
        return;
    }

    auto resource = makeShared<CHyprlandToplevelExportFrameV1>(client, version, frameID);
    if (!resource->resource()) {
        wl_client_post_no_memory(client);
        return;
    }

    auto& ph      = m_placeholders.emplace_back(makeUnique<SPlaceholderFrame>());
    ph->resource  = resource;
    ph->captureID = captureID;
    ph->size      = CAPTURE->size;
    ph->format    = CAPTURE->format;
    ph->monitor   = placeholderMonitor(*CAPTURE);
    ph->owner     = this;

    auto* const RAW = ph.get();
    resource->setDestroy([this](CHyprlandToplevelExportFrameV1* r) { dropPlaceholder(r); });
    resource->setOnDestroy([this](CHyprlandToplevelExportFrameV1* r) { dropPlaceholder(r); });
    resource->setCopy([this, RAW](CHyprlandToplevelExportFrameV1* r, wl_resource* buffer, int32_t ignoreDamage) {
        if (RAW->copyAsked || RAW->answered)
            return;
        RAW->copyAsked = true;

        const auto PBUFFERRES = CWLBufferResource::fromResource(buffer);
        if (!PBUFFERRES || !PBUFFERRES->m_buffer) {
            r->sendFailed();
            RAW->answered = true;
            return;
        }

        RAW->copyBuffer = PBUFFERRES->m_buffer.lock();
        RAW->timestamp  = Time::steadyNow();

        // Throttle: render+ready ~100ms later (≈10 fps), from the event loop — not synchronously in
        // the client's request.
        RAW->copyTimer = makeShared<CEventLoopTimer>(PLACEHOLDER_THROTTLE, [this, RAW](SP<CEventLoopTimer> self, void*) { doPlaceholderCopy(RAW); }, nullptr);
        g_pEventLoopManager->addTimer(RAW->copyTimer);
    });

    CAPTURE->outstandingFrames++;

    const auto PSHMINFO = getPixelFormatFromDRM(ph->format);
    if (!PSHMINFO) {
        resource->sendFailed();
        RAW->answered = true;
        return;
    }

    const auto STRIDE = minStride(PSHMINFO, ph->size.x);
    resource->sendBuffer(NFormatUtils::drmToShm(ph->format), ph->size.x, ph->size.y, STRIDE);
    if (ph->format != DRM_FORMAT_INVALID)
        resource->sendLinuxDmabuf(ph->format, ph->size.x, ph->size.y);
    resource->sendBufferDone();
}

void CShareRedirector::failFrame(wl_client* client, uint32_t version, uint32_t frameID, bool delayed) {
    // Create the resource for the new_id (so libwayland never leaves it NULL) and fail it — at once,
    // or (delayed) from a timer. Either way the client destroys it itself; we never do.
    auto resource = makeShared<CHyprlandToplevelExportFrameV1>(client, version, frameID);
    if (!resource->resource()) {
        wl_client_post_no_memory(client);
        return;
    }

    auto& ph      = m_placeholders.emplace_back(makeUnique<SPlaceholderFrame>());
    ph->resource  = resource;
    ph->captureID = 0;
    ph->answered  = !delayed;
    ph->owner     = this;

    auto* const RAW = ph.get();
    resource->setDestroy([this](CHyprlandToplevelExportFrameV1* r) { dropPlaceholder(r); });
    resource->setOnDestroy([this](CHyprlandToplevelExportFrameV1* r) { dropPlaceholder(r); });
    resource->setCopy([this, RAW](CHyprlandToplevelExportFrameV1* r, wl_resource*, int32_t) {
        // No buffer was ever offered, so a copy is a client error; answer it like any failed frame.
        if (RAW->answered)
            return;
        answerFailed(RAW);
    });

    if (!delayed) {
        resource->sendFailed();
        return;
    }

    RAW->failPending = true;
    RAW->copyTimer   = makeShared<CEventLoopTimer>(PLACEHOLDER_THROTTLE, [this, RAW](SP<CEventLoopTimer>, void*) { answerFailed(RAW); }, nullptr);
    g_pEventLoopManager->addTimer(RAW->copyTimer);
}

void CShareRedirector::answerFailed(SPlaceholderFrame* frame) {
    if (frame->copyTimer) {
        frame->copyTimer->cancel();
        g_pEventLoopManager->removeTimer(frame->copyTimer);
        frame->copyTimer.reset();
    }
    frame->failPending = false;
    if (frame->answered)
        return;
    frame->answered = true;
    if (frame->resource && frame->resource->resource())
        frame->resource->sendFailed();
}

void CShareRedirector::doPlaceholderCopy(SPlaceholderFrame* frame) {
    if (frame->copyTimer) {
        frame->copyTimer->cancel();
        g_pEventLoopManager->removeTimer(frame->copyTimer);
        frame->copyTimer.reset();
    }

    if (frame->answered || !frame->resource)
        return;

    const auto BUFFER  = std::move(frame->copyBuffer);
    auto*      CAPTURE = captureByID(frame->captureID);
    const auto MONITOR = CAPTURE ? placeholderMonitor(*CAPTURE) : frame->monitor.lock(); // fresh: the recorded one may have gone
    frame->answered    = true;

    if (!BUFFER || !MONITOR || !renderPlaceholder(BUFFER, frame->size, MONITOR)) {
        frame->resource->sendFailed();
        return;
    }

    frame->resource->sendFlags(sc<hyprlandToplevelExportFrameV1Flags>(0));
    frame->resource->sendDamage(0, 0, frame->size.x, frame->size.y);
    const auto [sec, nsec] = Time::secNsec(frame->timestamp);
    frame->resource->sendReady((sizeof(sec) > 4) ? sec >> 32 : 0, sec & 0xFFFFFFFF, nsec);
}

// Render a solid black frame into the client's buffer. Mirrors CScreenshareFrame::beginCopy /
// copyShm / copyDmabuf, drawing only a black clear. Rendering begins on the renderer's single render
// context (which makes the EGL context current itself), so this is safe to call from the throttle
// timer, but not while another render is in progress: then the frame is failed (the portal re-requests).
bool CShareRedirector::renderPlaceholder(const SP<IHLBuffer>& buffer, const Vector2D& size, PHLMONITOR monitor) {
    if (!g_pHyprRenderer || g_pHyprRenderer->context().active())
        return false;

    CRegion    damage = {0, 0, size.x, size.y};

    const auto CLEAR = [&]() {
        auto& ctx = g_pHyprRenderer->context();
        ctx.m_data.outFB->setImageDescription(NColorManagement::DEFAULT_SRGB_IMAGE_DESCRIPTION);
        ctx.m_data.blockScreenShader = true;
        g_pHyprRenderer->draw(ctx, CClearPassElement::SClearData{Colors::BLACK}, damage);
    };

    if (buffer->shm().success) {
        auto outFB = g_pHyprRenderer->createFB();
        if (!outFB || !outFB->alloc(size.x, size.y, buffer->shm().format))
            return false;
        outFB->setImageDescription(NColorManagement::DEFAULT_SRGB_IMAGE_DESCRIPTION);

        if (!g_pHyprRenderer->beginFullFakeRender(monitor, damage, outFB))
            return false;
        CLEAR();
        g_pHyprRenderer->endRender();

        bool ok = true;
        damage.forEachRect([&](const auto& rect) {
            if (ok && !outFB->readPixels(CHLBufferReference(buffer), rect.x1, rect.y1, rect.x2 - rect.x1, rect.y2 - rect.y1))
                ok = false;
        });
        return ok;
    }

    if (buffer->dmabuf().success) {
        if (!g_pHyprRenderer->beginRenderToBuffer(monitor, damage, buffer, true))
            return false;
        CLEAR();
        g_pHyprRenderer->endRender(); // a solid clear has nothing async to wait on
        return true;
    }

    return false;
}

void CShareRedirector::finishPlaceholders(uint64_t captureID) {
    // A pending placeholder whose capture just became servable again is answered now (failed, which
    // patched XDPH requeues at once), so the next request reaches the new target and renegotiates.
    for (auto& ph : m_placeholders) {
        if (ph->captureID != captureID || ph->answered)
            continue;

        if (ph->copyTimer) {
            ph->copyTimer->cancel();
            g_pEventLoopManager->removeTimer(ph->copyTimer);
            ph->copyTimer.reset();
        }
        if (ph->resource)
            ph->resource->sendFailed();
        ph->answered = true;
    }
}

void CShareRedirector::dropPlaceholder(CHyprlandToplevelExportFrameV1* resource) {
    for (auto& ph : m_placeholders) {
        if (ph->resource.get() != resource)
            continue;
        if (ph->copyTimer) {
            ph->copyTimer->cancel();
            g_pEventLoopManager->removeTimer(ph->copyTimer);
            ph->copyTimer.reset();
        }
        if (auto* const CAPTURE = captureByID(ph->captureID); CAPTURE && CAPTURE->outstandingFrames > 0)
            CAPTURE->outstandingFrames--;
    }
    std::erase_if(m_placeholders, [resource](const auto& p) { return p->resource.get() == resource; });
    armTimer();
}

void CShareRedirector::armTimer() {
    if (m_timer && !m_timer->armed())
        m_timer->updateTimeout(TICK_INTERVAL);
}

void CShareRedirector::onTick() {
    prune(Time::steadyNow());
    updateTags();

    if (!m_captures.empty() || !m_tagged.empty() || !m_placeholders.empty())
        armTimer();
}

void CShareRedirector::prune(Time::steady_tp now) {
    std::erase_if(m_captures, [&](const auto& c) { return c.outstandingFrames == 0 && now - c.lastSeen > FORGET_TIMEOUT && placeholderCount(c.id) == 0; });

    // The target closed. We do NOT fall back to the picked windows (privacy): FOLLOW_TARGET captures
    // enter NOTHING on their next request. Just forget the dangling target ref.
    if (!m_target.expired() && !validTarget())
        m_target.reset();

    // A paused window that closed has nothing to resume to; its captures just stay in NOTHING.
    if (!m_paused.expired() && !m_paused->mapped())
        m_paused.reset();
}

void CShareRedirector::updateTags() {
    const auto             NOW = Time::steadyNow();

    std::vector<PHLWINDOW> desired;
    for (const auto& c : m_captures) {
        if (!isActive(c, NOW))
            continue;

        const auto SERVED = c.served.lock();
        if (!SERVED || !SERVED->mapped() || std::ranges::contains(desired, SERVED))
            continue;

        desired.emplace_back(SERVED);
    }

    std::erase_if(m_tagged, [&](const auto& ref) {
        const auto WINDOW = ref.lock();
        if (!WINDOW)
            return true;
        if (std::ranges::contains(desired, WINDOW))
            return false;

        setSharedTag(WINDOW, false);
        return true;
    });

    for (const auto& w : desired) {
        if (std::ranges::any_of(m_tagged, [&](const auto& ref) { return ref.lock() == w; }))
            continue;

        setSharedTag(w, true);
        m_tagged.emplace_back(w);
    }

    syncModeTags(false);
    refreshGlyphs();
    notifyChanged();
}

bool CShareRedirector::shareModeActive() const {
    const auto NOW = Time::steadyNow();
    return std::ranges::any_of(m_captures, [&](const auto& c) { return isActive(c, NOW); });
}

eGlyphState CShareRedirector::glyphStateFor(const PHLWINDOW& window) const {
    if (!window || !shareModeActive())
        return GLYPH_NONE;

    const auto NOW = Time::steadyNow();
    if (window == m_paused.lock() && std::ranges::any_of(m_captures, [&](const auto& c) { return isActive(c, NOW) && c.nothing && c.pausedByUser; }))
        return GLYPH_PAUSED;

    if (std::ranges::any_of(m_captures, [&](const auto& c) { return isActive(c, NOW) && !c.nothing && c.served.lock() == window; }))
        return GLYPH_LIVE;

    return GLYPH_IDLE;
}

void CShareRedirector::syncModeTags(bool force) {
    // Cheap path: the full window sweep only runs when share mode flips (or on the tick / an open).
    const bool ACTIVE = shareModeActive();
    if (ACTIVE == m_modeActive && !force)
        return;
    m_modeActive = ACTIVE;

    if (!ACTIVE) {
        for (const auto& ref : m_modeTagged) {
            setModeTag(ref.lock(), false);
        }
        m_modeTagged.clear();
        return;
    }

    std::erase_if(m_modeTagged, [](const auto& ref) { return ref.expired(); });
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w->mapped() || std::ranges::any_of(m_modeTagged, [&](const auto& ref) { return ref.lock() == w; }))
            continue;
        setModeTag(w, true);
        m_modeTagged.emplace_back(w);
    }
}

void CShareRedirector::onWindowOpened(const PHLWINDOW& window) {
    if (!m_modeActive || !window || std::ranges::any_of(m_modeTagged, [&](const auto& ref) { return ref.lock() == window; }))
        return;
    setModeTag(window, true);
    m_modeTagged.emplace_back(window);
}

void CShareRedirector::refreshGlyphs() {
    if (!glyphs())
        return;

    // Fingerprint of everything a glyph's look depends on; damage all glyphs when it changes so they
    // update without waiting for unrelated damage.
    std::string fp = shareModeActive() ? "A" : "-";
    fp += std::format("|p{:x}", rc<uintptr_t>(m_paused.get()));
    std::vector<uintptr_t> served;
    const auto             NOW = Time::steadyNow();
    for (const auto& c : m_captures) {
        if (isActive(c, NOW))
            served.emplace_back(c.nothing ? (c.pausedByUser ? 1 : 2) : rc<uintptr_t>(c.served.get()));
    }
    std::ranges::sort(served);
    for (const auto S : served) {
        fp += std::format("|{:x}", S);
    }

    if (fp == m_glyphFingerprint)
        return;
    m_glyphFingerprint = fp;
    glyphs()->damageAll();
}

void CShareRedirector::onShareChanged() {
    for (auto& c : m_captures) {
        c.served = serveWindow(c);
        finishPlaceholders(c.id); // a capture now servable: fail its pending placeholder so XDPH requeues
    }
    updateTags();
    armTimer();
}

SDispatchResult CShareRedirector::shareWindow(const std::string& selector) {
    const auto TARGET = selector.empty() ? Desktop::focusState()->window() : Desktop::viewState()->query().selector(selector).runWindow();
    if (!TARGET || !TARGET->mapped())
        return {.success = false, .error = selector.empty() ? "sharewindow: no focused window" : std::format("sharewindow: no window matches \"{}\"", selector)};

    return shareWindowTarget(TARGET);
}

SDispatchResult CShareRedirector::shareWindowTarget(const PHLWINDOW& TARGET) {
    if (!TARGET || !TARGET->mapped())
        return {.success = false, .error = "sharewindow: target window is gone"};

    const auto NOW = Time::steadyNow();

    // Every active capture follows the new target — including ones currently in NOTHING (that is the
    // whole point: after closing the shared window, this is how you resume). Shares that go idle stay
    // untouched until their next request, then follow too (mode is sticky).
    size_t affected = 0;
    for (auto& c : m_captures) {
        if (!isActive(c, NOW))
            continue;

        c.mode         = SCapture::FOLLOW_TARGET;
        c.nothing      = false;
        c.pausedByUser = false;
        c.lastRetarget = NOW;
        affected++;
    }

    if (affected == 0)
        return {.success = false, .error = "sharewindow: no active window share to redirect"};

    m_target = TARGET;
    m_paused.reset();
    onShareChanged();

    LOG(Log::DEBUG, "[hyprshare] serving {} ({}) to {} share(s)", addressString(addressOf(TARGET)), TARGET->metadata().appID(), affected);
    return {};
}

SDispatchResult CShareRedirector::clear() {
    // Back to each portal's own pick (the user's mental model of "clear"). A capture whose pick is
    // gone simply re-enters NOTHING on its next request.
    const auto NOW = Time::steadyNow();
    for (auto& c : m_captures) {
        c.mode         = SCapture::FOLLOW_ORIGIN;
        c.nothing      = false;
        c.pausedByUser = false;
        c.lastRetarget = NOW;
    }
    m_target.reset();
    m_paused.reset();
    onShareChanged();

    LOG(Log::DEBUG, "[hyprshare] redirects cleared");
    return {};
}

SDispatchResult CShareRedirector::pause() {
    const auto NOW = Time::steadyNow();

    // Remember what was showing (first live window) so its glyph can resume it.
    PHLWINDOW was;
    size_t    affected = 0;
    for (auto& c : m_captures) {
        if (!isActive(c, NOW))
            continue;
        affected++;
        if (c.nothing)
            continue; // already showing the placeholder; keep its reason
        if (!was)
            was = c.served.lock();
        c.nothing      = true;
        c.pausedByUser = true;
        c.served       = {};
    }

    if (affected == 0)
        return {.success = false, .error = "sharepause: no active window share"};

    if (was)
        m_paused = was;

    // Exactly the closed-window state from here: placeholder frames, no `screenshared` tag on anyone,
    // no auto-resume. The compositor may still complete a real frame it already had in flight.
    updateTags();
    armTimer();

    LOG(Log::DEBUG, "[hyprshare] paused {} share(s){}", affected, was ? std::format(" (was {})", addressString(addressOf(was))) : "");
    return {};
}

CShareRedirector::SSharedWindow CShareRedirector::sharedWindow() const {
    const auto      NOW  = Time::steadyNow();
    const SCapture* best = nullptr;
    for (const auto& c : m_captures) {
        if (!isActive(c, NOW))
            continue;
        if (!best || c.lastRetarget > best->lastRetarget)
            best = &c;
    }

    if (!best)
        return {};

    const auto MAPPED = [](PHLWINDOW w) { return w && w->mapped() ? w : nullptr; };
    if (!best->nothing) {
        // `served` is what the last request was answered with; a capture that has not been asked since
        // a retarget still resolves to what its next request will get.
        PHLWINDOW w = best->served.lock();
        if (!w)
            w = best->mode == SCapture::FOLLOW_TARGET ? validTarget() : best->origin.lock();
        w = MAPPED(w);
        return {.state = w ? "live" : "closed", .window = w};
    }

    if (best->pausedByUser)
        return {.state = "paused", .window = MAPPED(m_paused.lock())};

    return {.state = "closed"};
}

SDispatchResult CShareRedirector::focusShared() {
    const auto SHARED = sharedWindow();
    if (!SHARED.state)
        return {.success = false, .error = "no window share"};
    if (!SHARED.window)
        return {.success = false, .error = "shared window is gone"};

    // Exactly the focuswindow dispatcher: switches to the window's workspace (or shows its special
    // workspace) unless it is already visible, focuses it, and warps the cursor as that would.
    const auto RES = Config::Actions::focus(SHARED.window);
    if (!RES)
        return {.success = false, .error = std::format("sharefocus: {}", RES.error().message)};
    return {};
}

std::vector<wl_client*> CShareRedirector::forgetAll() {
    std::vector<wl_client*> clients;
    for (const auto& c : m_captures) {
        if (!std::ranges::contains(clients, c.client))
            clients.emplace_back(c.client);
        finishPlaceholders(c.id); // a pending placeholder is answered `failed` now, never left hanging
    }

    // Frame watches and placeholders keep their capture IDs; with no capture behind them they only
    // wait for the client to destroy them.
    m_captures.clear();
    m_target.reset();
    m_paused.reset();
    updateTags(); // nobody is served: removes `screenshared`, `screenshare-mode`, damages glyphs
    armTimer();

    LOG(Log::DEBUG, "[hyprshare] forgot every capture ({} client(s))", clients.size());
    return clients;
}

std::string CShareRedirector::fingerprint() const {
    const auto  NOW = Time::steadyNow();
    std::string fp  = std::format("m{}|t{:x}{}|p{:x}", shareModeActive(), rc<uintptr_t>(m_target.get()), validTarget() ? "+" : "-", rc<uintptr_t>(m_paused.get()));
    for (const auto& c : m_captures) {
        fp += std::format("|c{}:{}{}{}{}:{:x}", c.id, isActive(c, NOW), sc<int>(c.mode), c.nothing, c.pausedByUser, rc<uintptr_t>(c.served.get()));
    }

    const auto SHARED = sharedWindow();
    if (SHARED.state) {
        fp += std::format("|s{}:{:x}", SHARED.state, rc<uintptr_t>(SHARED.window.get()));
        if (SHARED.window)
            fp += std::format(":{}:{}", SHARED.window->metadata().appID(), SHARED.window->metadata().title());
    }
    return fp;
}

static std::string sharedWindowJSON(const CShareRedirector::SSharedWindow& shared) {
    if (!shared.state)
        return "null";

    const auto& W = shared.window;
    return std::format(R"({{"state": "{}", "address": "{}", "alive": {}, "class": "{}", "title": "{}", "workspace": "{}"}})", shared.state, W ? addressString(addressOf(W)) : "",
                       !!W, W ? jsonEscape(W->metadata().appID()) : "", W ? jsonEscape(W->metadata().title()) : "",
                       W && W->m_workspace ? jsonEscape(W->m_workspace->displayName()) : "");
}

std::string CShareRedirector::statusJSON() const {
    const auto  NOW = Time::steadyNow();

    std::string captures;
    for (const auto& c : m_captures) {
        if (!captures.empty())
            captures += ",\n";

        const char* STATE  = c.nothing ? "nothing" : (c.mode == SCapture::FOLLOW_TARGET ? "target" : "origin");
        const char* REASON = !c.nothing ? "" : (c.pausedByUser ? "paused" : "closed");
        const auto  AGO    = std::chrono::duration_cast<std::chrono::milliseconds>(NOW - c.lastSeen).count();
        captures += std::format(
            R"(    {{"pid": {}, "active": {}, "state": "{}", "nothingReason": "{}", "lastSeenMsAgo": {}, "outstandingFrames": {}, "placeholderFrames": {}, "origin": {}, "served": {}}})",
            c.pid, isActive(c, NOW), STATE, REASON, AGO, c.outstandingFrames, placeholderCount(c.id), windowJSON(c.origin, c.originAddr), windowJSON(c.served, 0));
    }

    const auto  TARGET    = m_target.lock();
    const auto  PAUSED    = m_paused.lock();
    const auto& SESSIONS  = captureSessions();
    const bool  CAPTURING = SESSIONS && SESSIONS->capturing();
    return std::format("{{\n  \"shareMode\": {},\n  \"capturing\": {},\n  \"anyShare\": {},\n  \"sharedWindow\": {},\n  \"target\": {},\n  \"paused\": {},\n"
                       "  \"captures\": [\n{}\n  ],\n  \"sessions\": {},\n  \"stopGrace\": {},\n  \"glyph\": {}\n}}\n",
                       shareModeActive(), CAPTURING, CAPTURING || shareModeActive(), sharedWindowJSON(sharedWindow()), TARGET ? windowJSON(m_target, 0) : "null",
                       PAUSED ? windowJSON(m_paused, 0) : "null", captures, SESSIONS ? SESSIONS->sessionsJSON() : "[]", SESSIONS ? SESSIONS->stopGraceJSON() : "null",
                       glyphs() ? glyphs()->statusJSON() : "null");
}

UP<CShareRedirector>& HyprShare::redirector() {
    static UP<CShareRedirector> instance;
    return instance;
}
