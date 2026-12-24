#pragma once

#include <vector>
#include <string>
#include <cstdint>
#include "../defines.hpp"
#include "WaylandProtocol.hpp"
#include "thearch-confirm-surface-v1.hpp"
#include "../helpers/defer/Promise.hpp"
#include "../helpers/memory/Memory.hpp"
#include "../helpers/signal/Signal.hpp"

class CWLSurfaceResource;

// TheArch: docs/HYPRLAND_PATCH_SPEC.md, stage 3. See the protocol XML
// (protocols/thearch-confirm-surface-v1.xml) for the actual wire contract
// and the reasoning behind it. This is deliberately NOT modeled on
// CSessionLockProtocol's full lock/unlock state machine or its per-monitor
// broadcast — this patch shows one dialog on one (the focused) monitor at a
// time, which is all "a minimal real dialog" needs to prove the surface
// protocol and the IPC round-trip work together.
//
// Known, deliberate, temporary gaps at this stage (see
// HYPRLAND_PATCH_SPEC.md's staged order):
//  - No peer-credential trust check yet on who may bind this global or
//    receive pushed requests — stage 4.
//  - No virtual-input filtering — a synthetic click could still reach this
//    surface's buttons. Input delivery itself (so a *human* click can reach
//    it at all) is handled by the resident helper using the existing,
//    general-purpose hyprland-focus-grab-v1 protocol, not by anything new
//    in this patch.
//  - No fail-closed timeout timer yet — stage 5.
class CThearchConfirmSurface {
  public:
    CThearchConfirmSurface(SP<CThearchConfirmSurfaceV1> resource_, SP<CPromiseResolver<std::string>> resolver_);
    ~CThearchConfirmSurface();

    bool                    good();
    PHLMONITOR              monitor();
    SP<CWLSurfaceResource>  surface();
    bool                    readyToRender(); // ackd configure + committed a buffer

  private:
    SP<CThearchConfirmSurfaceV1>      m_resource;
    SP<CPromiseResolver<std::string>> m_resolver;
    WP<CWLSurfaceResource>            m_surface;
    PHLMONITORREF                     m_monitor;

    bool                              m_ackdConfigure = false;
    bool                              m_committed     = false;
    bool                              m_resolved      = false;

    void                              resolveOnce(const std::string& decision);
    void                              sendConfigureNow();

    struct {
        CHyprSignalListener surfaceCommit;
        CHyprSignalListener surfaceDestroy;
    } m_listeners;

    friend class CThearchConfirmProtocol;
};

class CThearchConfirmProtocol : public IWaylandProtocol {
  public:
    CThearchConfirmProtocol(const wl_interface* iface, const int& ver, const std::string& name);

    virtual void bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id);

    // Called from the thearch-confirm socket1 handler (Commands.cpp). Pushes
    // a new request to the (currently: most recently) bound helper client
    // and returns a promise that resolves once the helper responds, the
    // surface is abandoned (treated as deny), or a future stage's timeout
    // fires.
    SP<CPromise<std::string>> requestConfirmation(const std::string& summary);

    bool                       hasHelper();

    // For the renderer: the one confirm surface (if any) ready to draw on
    // this monitor. Stage 3 shows at most one dialog at a time, on the
    // monitor that was focused when the request came in.
    SP<CThearchConfirmSurface> activeConfirmSurface(PHLMONITOR mon);

  private:
    void onManagerDestroy(wl_resource* res);
    void destroyResource(CThearchConfirmSurface* surf);

    std::vector<UP<CThearchConfirmManagerV1>>   m_managers;
    std::vector<SP<CThearchConfirmSurface>>     m_pending;

    friend class CThearchConfirmSurface;
};

namespace PROTO {
    inline UP<CThearchConfirmProtocol> thearchConfirm;
};
