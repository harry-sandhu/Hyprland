#include "ThearchConfirm.hpp"
#include "core/Compositor.hpp"
#include "../managers/SeatManager.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../Compositor.hpp"

CThearchConfirmSurface::CThearchConfirmSurface(SP<CThearchConfirmSurfaceV1> resource_, SP<CPromiseResolver<std::string>> resolver_) :
    m_resource(resource_), m_resolver(resolver_) {
    if UNLIKELY (!m_resource->resource())
        return;

    m_resource->setAssignSurface([this](CThearchConfirmSurfaceV1* r, wl_resource* surfRes) {
        m_surface = CWLSurfaceResource::fromResource(surfRes);
        m_monitor = Desktop::focusState()->monitor();

        if (!m_surface) {
            LOG(Log::ERR, "ThearchConfirm: assign_surface with an invalid wl_surface");
            return;
        }

        m_listeners.surfaceCommit = m_surface->m_events.commit.listen([this] {
            if (!m_surface || !m_surface->m_current.texture) {
                LOG(Log::ERR, "ThearchConfirm committed a null buffer");
                return;
            }

            if (!m_ackdConfigure) {
                m_resource->error(THEARCH_CONFIRM_SURFACE_V1_ERROR_COMMIT_BEFORE_FIRST_ACK, "Committed before first ack_configure");
                return;
            }

            if (!m_committed) {
                m_surface->map();
                if (m_monitor)
                    m_surface->enter(m_monitor.lock());
            }
            m_committed = true;
        });

        m_listeners.surfaceDestroy = m_surface->m_events.destroy.listen([this] {
            m_listeners.surfaceCommit.reset();
            m_listeners.surfaceDestroy.reset();
            m_surface.reset();
            resolveOnce("deny");
        });

        sendConfigureNow();
    });

    m_resource->setAckConfigure([this](CThearchConfirmSurfaceV1* r, uint32_t serial) { m_ackdConfigure = true; });

    m_resource->setRespond([this](CThearchConfirmSurfaceV1* r, uint32_t decision) {
        resolveOnce(decision == THEARCH_CONFIRM_SURFACE_V1_DECISION_APPROVE ? "approved" : "denied");
        PROTO::thearchConfirm->destroyResource(this);
    });

    m_resource->setDestroy([this](CThearchConfirmSurfaceV1* r) {
        // Fail-closed: a surface abandoned without an explicit respond is a deny,
        // never an approval, per SECURITY_MODEL.md.
        resolveOnce("deny");
        PROTO::thearchConfirm->destroyResource(this);
    });
    m_resource->setOnDestroy([this](CThearchConfirmSurfaceV1* r) {
        resolveOnce("deny");
        PROTO::thearchConfirm->destroyResource(this);
    });
}

CThearchConfirmSurface::~CThearchConfirmSurface() {
    if (m_surface && m_surface->m_mapped)
        m_surface->unmap();
    m_listeners.surfaceCommit.reset();
    m_listeners.surfaceDestroy.reset();
    resolveOnce("deny");
}

void CThearchConfirmSurface::resolveOnce(const std::string& decision) {
    if (m_resolved || !m_resolver)
        return;
    m_resolved = true;
    m_resolver->resolve(decision);
}

void CThearchConfirmSurface::sendConfigureNow() {
    if (!m_monitor) {
        LOG(Log::ERR, "ThearchConfirm sendConfigure: no focused monitor to target");
        return;
    }

    const auto SERIAL = g_pSeatManager->nextSerial(g_pSeatManager->seatResourceForClient(m_resource->client()));
    m_resource->sendConfigure(SERIAL, sc<uint32_t>(m_monitor->m_size.x), sc<uint32_t>(m_monitor->m_size.y));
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

bool CThearchConfirmSurface::readyToRender() {
    return m_ackdConfigure && m_committed && m_surface;
}

CThearchConfirmProtocol::CThearchConfirmProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    ;
}

void CThearchConfirmProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    const auto RESOURCE = m_managers.emplace_back(makeUnique<CThearchConfirmManagerV1>(client, ver, id)).get();
    RESOURCE->setOnDestroy([this](CThearchConfirmManagerV1* p) { this->onManagerDestroy(p->resource()); });
    RESOURCE->setDestroy([this](CThearchConfirmManagerV1* p) { this->onManagerDestroy(p->resource()); });
}

void CThearchConfirmProtocol::onManagerDestroy(wl_resource* res) {
    std::erase_if(m_managers, [&](const auto& other) { return other->resource() == res; });
}

void CThearchConfirmProtocol::destroyResource(CThearchConfirmSurface* surf) {
    std::erase_if(m_pending, [&](const auto& other) { return other.get() == surf; });
}

bool CThearchConfirmProtocol::hasHelper() {
    return !m_managers.empty();
}

SP<CThearchConfirmSurface> CThearchConfirmProtocol::activeConfirmSurface(PHLMONITOR mon) {
    for (auto const& p : m_pending) {
        if (p->readyToRender() && p->monitor() == mon)
            return p;
    }
    return nullptr;
}

SP<CPromise<std::string>> CThearchConfirmProtocol::requestConfirmation(const std::string& summary) {
    if (m_managers.empty()) {
        // No resident helper is running to show anything on. Fail closed:
        // never silently approve just because nothing could ask a human.
        return CPromise<std::string>::make([](SP<CPromiseResolver<std::string>> resolver) { resolver->resolve("deny"); });
    }

    const auto MANAGER = m_managers.back().get();

    SP<CPromiseResolver<std::string>> capturedResolver;
    auto                              promise = CPromise<std::string>::make([&capturedResolver](SP<CPromiseResolver<std::string>> resolver) { capturedResolver = resolver; });

    const auto SURFACE_RESOURCE = makeShared<CThearchConfirmSurfaceV1>(MANAGER->client(), MANAGER->version(), 0);
    const auto PENDING          = m_pending.emplace_back(makeShared<CThearchConfirmSurface>(SURFACE_RESOURCE, capturedResolver));

    if UNLIKELY (!PENDING->good()) {
        MANAGER->noMemory();
        m_pending.pop_back();
        capturedResolver->resolve("deny");
        return promise;
    }

    MANAGER->sendRequest(SURFACE_RESOURCE.get(), summary.c_str());

    return promise;
}
