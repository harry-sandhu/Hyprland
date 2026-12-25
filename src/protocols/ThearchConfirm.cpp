#include "ThearchConfirm.hpp"
#include <algorithm>
#include "core/Compositor.hpp"
#include "../Compositor.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../managers/SeatManager.hpp"
#include "../managers/SessionLockManager.hpp"
#include "../managers/eventLoop/EventLoopManager.hpp"
#include "../managers/input/InputManager.hpp"
#include "../output/Monitor.hpp"
#include "../render/Renderer.hpp"

// A Wayland message cannot be longer than 4096 bytes, and one sentence does not
// need more than this. Longer text is refused, not cut: the human has to see
// all of what they approve.
constexpr size_t MAX_SUMMARY_BYTES = 1024;

// How long the human has. Fixed, so that nothing that can change a setting can
// make it forever, or too short to read the question.
constexpr auto ANSWER_TIMEOUT = std::chrono::seconds(120);

CThearchConfirmSurface::CThearchConfirmSurface(SP<CThearchConfirmSurfaceV1> resource_, SP<CPromiseResolver<std::string>> resolver_) : m_resource(resource_), m_resolver(resolver_) {
    if UNLIKELY (!m_resource->resource())
        return;

    m_client = m_resource->client();

    m_resource->setAssignSurface([this](CThearchConfirmSurfaceV1* r, wl_resource* surface) { assign(CWLSurfaceResource::fromResource(surface)); });
    m_resource->setAckConfigure([this](CThearchConfirmSurfaceV1* r, uint32_t serial) { m_acked = true; });

    m_resource->setRespond([this](CThearchConfirmSurfaceV1* r, uint32_t decision) {
        const bool ANSWERED = m_shown;

        // an approval only counts if a human clicked on something they could see
        settle(decision == THEARCH_CONFIRM_SURFACE_V1_DECISION_APPROVE && m_shown && m_clicked && m_monitor && m_monitor->m_dpmsStatus);

        // whoever was waiting behind this one has not had the human's attention yet
        if (ANSWERED) {
            for (const auto& other : PROTO::thearchConfirm->m_pending) {
                if (!other->m_settled)
                    other->restartClock();
            }
        }

        PROTO::thearchConfirm->destroyResource(this);
    });
    m_resource->setDestroy([this](CThearchConfirmSurfaceV1* r) {
        settle(false);
        PROTO::thearchConfirm->destroyResource(this);
    });
    m_resource->setOnDestroy([this](CThearchConfirmSurfaceV1* r) {
        settle(false);
        PROTO::thearchConfirm->destroyResource(this);
    });
}

CThearchConfirmSurface::~CThearchConfirmSurface() {
    // Normally settled long before this. If not, all that is left to do is make
    // sure whoever asked gets an answer.
    stopClock();

    if (!m_settled)
        m_resolver->resolve("denied");
}

void CThearchConfirmSurface::restartClock() {
    if (m_deadline) {
        m_deadline->updateTimeout(ANSWER_TIMEOUT);
        return;
    }

    m_deadline = makeShared<CEventLoopTimer>(
        ANSWER_TIMEOUT,
        [weak = m_self](SP<CEventLoopTimer>, void*) {
            if (const auto SELF = weak.lock()) {
                LOG(Log::WARN, "ThearchConfirm: denied, nobody answered in time");
                SELF->close();
            }
        },
        nullptr);
    g_pEventLoopManager->addTimer(m_deadline);
}

void CThearchConfirmSurface::stopClock() {
    if (m_deadline && g_pEventLoopManager)
        g_pEventLoopManager->removeTimer(m_deadline);
}

bool CThearchConfirmSurface::good() {
    return m_resource->resource();
}

PHLMONITOR CThearchConfirmSurface::monitor() {
    return m_monitor.lock();
}

SP<CWLSurfaceResource> CThearchConfirmSurface::surface() {
    return m_surface.lock();
}

void CThearchConfirmSurface::onClick() {
    m_clicked = true;
}

void CThearchConfirmSurface::assign(SP<CWLSurfaceResource> surface) {
    if (m_settled) // the client has not seen our closed event yet
        return;

    if UNLIKELY (m_assigned) {
        m_resource->error(THEARCH_CONFIRM_SURFACE_V1_ERROR_ALREADY_ASSIGNED, "This confirmation already has a surface");
        return;
    }

    if UNLIKELY (std::ranges::any_of(PROTO::thearchConfirm->m_pending, [](const auto& other) { return other->m_assigned && !other->m_settled; })) {
        m_resource->error(THEARCH_CONFIRM_SURFACE_V1_ERROR_ALREADY_SHOWING, "Another confirmation still has a surface");
        return;
    }

    if UNLIKELY (!surface || surface->m_role->role() != SURFACE_ROLE_UNASSIGNED || surface->m_current.texture || surface->m_pending.buffer) {
        m_resource->error(THEARCH_CONFIRM_SURFACE_V1_ERROR_ROLE, "The surface already has a role or a buffer");
        return;
    }

    const auto MONITOR = Desktop::focusState()->monitor();
    if (!MONITOR) {
        LOG(Log::WARN, "ThearchConfirm: no monitor to show a dialog on");
        close();
        return;
    }

    m_assigned      = true;
    m_surface       = surface;
    m_monitor       = MONITOR;
    surface->m_role = makeShared<CThearchConfirmRole>();

    m_listeners.surfaceCommit  = surface->m_events.commit.listen([this] { onCommit(); });
    m_listeners.surfaceDestroy = surface->m_events.destroy.listen([this] { settle(false); });
    m_listeners.monitorMode    = MONITOR->m_events.modeChanged.listen([this] { sendConfigure(); });

    // The helper starts over when it is configured. Without this, the click that
    // wakes a sleeping screen could land on a button nobody has seen yet.
    m_listeners.monitorPower = MONITOR->m_events.dpmsChanged.listen([this] {
        if (m_monitor && m_monitor->m_dpmsStatus)
            sendConfigure();
    });

    // Later, because this fires halfway through taking the monitor down, when it
    // is too early to give the focus back to anything.
    m_listeners.monitorDisconnect = MONITOR->m_events.disconnect.listen([this] {
        g_pEventLoopManager->doLater([self = m_self] {
            if (self)
                self->close();
        });
    });

    surface->enter(MONITOR);
    sendConfigure();
}

void CThearchConfirmSurface::sendConfigure() {
    if (!m_monitor)
        return;

    m_resource->sendConfigure(wl_display_next_serial(g_pCompositor->m_wlDisplay), sc<uint32_t>(m_monitor->m_size.x), sc<uint32_t>(m_monitor->m_size.y));
}

void CThearchConfirmSurface::onCommit() {
    if (!m_acked) {
        m_resource->error(THEARCH_CONFIRM_SURFACE_V1_ERROR_COMMIT_BEFORE_ACK, "Committed before the first ack_configure");
        return;
    }

    if (!m_surface || !m_surface->m_current.texture) {
        m_resource->error(THEARCH_CONFIRM_SURFACE_V1_ERROR_NULL_BUFFER, "Committed without a buffer");
        return;
    }

    if (!m_shown)
        show();

    if (m_monitor)
        g_pHyprRenderer->damageMonitor(m_monitor.lock());
}

void CThearchConfirmSurface::show() {
    m_shown = true;
    m_surface->map();
    restartClock();

    // Whatever was being clicked, dragged or picked from a menu ends here, so
    // that none of it carries over into the dialog.
    g_pInputManager->releaseAllMouseButtons();
    g_pSeatManager->setGrab(nullptr);

    Desktop::focusState()->rawSurfaceFocus(m_surface.lock());
    g_pInputManager->simulateMouseMovement();
}

void CThearchConfirmSurface::hide() {
    const auto SURFACE  = m_surface.lock();
    const auto MONITOR  = m_monitor.lock();
    const bool WASSHOWN = m_shown;

    m_listeners.surfaceCommit.reset();
    m_listeners.surfaceDestroy.reset();
    m_listeners.monitorMode.reset();
    m_listeners.monitorPower.reset();
    m_listeners.monitorDisconnect.reset();
    m_surface.reset();
    m_shown = false;

    if (SURFACE) {
        SURFACE->unmap();
        SURFACE->resetRole();
    }

    if (!WASSHOWN || g_pCompositor->m_isShuttingDown)
        return;

    if (MONITOR && MONITOR->m_enabled)
        g_pHyprRenderer->damageMonitor(MONITOR);

    // Let go of the input first. The helper can keep its surface alive for as
    // long as it likes, and must not go on receiving keys through it.
    if (SURFACE && g_pSeatManager->m_state.keyboardFocus == SURFACE)
        Desktop::focusState()->rawSurfaceFocus(nullptr);
    if (SURFACE && g_pSeatManager->m_state.pointerFocus == SURFACE)
        g_pSeatManager->setPointerFocus(nullptr, {});

    if (g_pSessionLockManager->isSessionLocked())
        return;

    // Then put the keyboard back where it was: a launcher that was open
    // underneath, or the last window. The pointer goes to whatever is under it.
    const auto LAUNCHER = g_pInputManager->m_exclusiveKeyboardLSes.empty() ? nullptr : g_pInputManager->m_exclusiveKeyboardLSes.back().lock();
    if (LAUNCHER && LAUNCHER->mapped())
        Desktop::focusState()->rawSurfaceFocus(LAUNCHER->wlSurface()->resource());
    else {
        const auto WINDOW = Desktop::focusState()->window();
        g_pInputManager->refocusLastWindow(WINDOW ? WINDOW->m_monitor.lock() : Desktop::focusState()->monitor());
    }

    g_pInputManager->refocusPointer();
}

void CThearchConfirmSurface::settle(bool approved) {
    if (m_settled)
        return;

    m_settled = true;

    stopClock();
    hide();

    // Last, so that by the time whoever asked hears back, the dialog is gone and
    // the focus is where it was. They may act on the answer right away.
    m_resolver->resolve(approved ? "approved" : "denied");
}

void CThearchConfirmSurface::close() {
    if (m_settled)
        return;

    settle(false);
    m_resource->sendClosed();
}

CThearchConfirmProtocol::CThearchConfirmProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    ;
}

void CThearchConfirmProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    const auto RESOURCE = m_managers.emplace_back(makeUnique<CThearchConfirmManagerV1>(client, ver, id)).get();

    if UNLIKELY (!RESOURCE->resource()) {
        wl_client_post_no_memory(client);
        m_managers.pop_back();
        return;
    }

    // The client is passed along because it can't be asked for later: by the time
    // setOnDestroy's callback runs, the resource it is read from is gone.
    RESOURCE->setDestroy([this, client](CThearchConfirmManagerV1* r) { onManagerDestroy(r, client); });
    RESOURCE->setOnDestroy([this, client](CThearchConfirmManagerV1* r) { onManagerDestroy(r, client); });
}

void CThearchConfirmProtocol::onManagerDestroy(CThearchConfirmManagerV1* manager, const wl_client* client) {
    std::erase_if(m_managers, [&](const auto& other) { return other.get() == manager; });

    // a copy, because settling reaches into focus code that could end up back here
    const auto PENDING = m_pending;
    for (const auto& p : PENDING) {
        if (p->m_client == client)
            p->settle(false);
    }
}

void CThearchConfirmProtocol::destroyResource(CThearchConfirmSurface* surface) {
    const auto IT = std::ranges::find_if(m_pending, [&](const auto& other) { return other.get() == surface; });
    if (IT == m_pending.end())
        return;

    // outlives the erase, so its destructor runs with the list intact
    const auto KEEP = *IT;
    m_pending.erase(IT);
}

SP<CThearchConfirmSurface> CThearchConfirmProtocol::active() {
    if (m_pending.empty())
        return nullptr;

    // The lock screen always wins. Pending dialogs are denied when it comes up,
    // this makes sure that nothing depends on the order that happens in.
    if (g_pSessionLockManager->isSessionLocked())
        return nullptr;

    const auto IT = std::ranges::find_if(m_pending, [](const auto& p) { return p->m_shown; });
    if (IT == m_pending.end())
        return nullptr;

    // A dialog whose monitor is going away is closed a moment later. Until then it
    // must not stop Hyprland from moving the pointer to a monitor that is still there.
    return (*IT)->m_monitor && (*IT)->m_monitor->m_enabled ? *IT : nullptr;
}

SP<CThearchConfirmSurface> CThearchConfirmProtocol::active(PHLMONITOR monitor) {
    const auto ACTIVE = active();
    return ACTIVE && monitor && ACTIVE->m_monitor == monitor ? ACTIVE : nullptr;
}

bool CThearchConfirmProtocol::ignores(SP<IHID> device) {
    return (!device || !device->m_mayAnswer) && active();
}

SP<CPromise<std::string>> CThearchConfirmProtocol::requestConfirmation(const std::string& summary, std::function<void()>* abandon) {
    SP<CPromiseResolver<std::string>> resolver;
    const auto                        PROMISE = CPromise<std::string>::make([&resolver](SP<CPromiseResolver<std::string>> r) { resolver = r; });

    const auto                        DENY = [&](const char* reason) {
        LOG(Log::WARN, "ThearchConfirm: denied without asking, {}", reason);
        resolver->resolve("denied");
        return PROMISE;
    };

    if (summary.find_first_not_of(" \t\r\n") == std::string::npos)
        return DENY("there is nothing to show");
    if (summary.size() > MAX_SUMMARY_BYTES)
        return DENY("the text is too long to show in full");
    if (summary.contains('\0'))
        return DENY("the text contains a NUL byte");
    if (g_pSessionLockManager->isSessionLocked())
        return DENY("the session is locked");
    if (m_managers.empty())
        return DENY("no dialog helper is running");

    // Not in the constructor: the lock manager does not exist yet at that point.
    if (!m_listeners.sessionLock) {
        m_listeners.sessionLock = g_pSessionLockManager->m_events.lock.listen([this] {
            const auto PENDING = m_pending;
            for (const auto& p : PENDING) {
                p->close();
            }
        });
    }

    // There should only ever be one. If not, the one that has been there longest.
    const auto& MANAGER  = m_managers.front();
    const auto  RESOURCE = makeShared<CThearchConfirmSurfaceV1>(MANAGER->client(), MANAGER->version(), 0);
    const auto  PENDING  = makeShared<CThearchConfirmSurface>(RESOURCE, resolver);
    PENDING->m_self      = PENDING;

    if UNLIKELY (!PENDING->good()) {
        MANAGER->noMemory();
        return PROMISE; // PENDING's destructor denies it
    }

    m_pending.emplace_back(PENDING);
    PENDING->restartClock();
    *abandon = [weak = PENDING->m_self] {
        if (const auto SELF = weak.lock())
            SELF->close();
    };

    MANAGER->sendRequest(RESOURCE.get(), summary.c_str());

    return PROMISE;
}
