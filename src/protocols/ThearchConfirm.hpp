#pragma once

#include <vector>
#include <functional>
#include <string>
#include <cstdint>
#include "WaylandProtocol.hpp"
#include "thearch-confirm-surface-v1.hpp"
#include "types/SurfaceRole.hpp"
#include "../helpers/defer/Promise.hpp"
#include "../helpers/signal/Signal.hpp"

class CWLSurfaceResource;
class CEventLoopTimer;
class IHID;

// TheArch: the confirmation dialog, see docs/HYPRLAND_PATCH_SPEC.md in the
// TheArch repo. The wire contract is in protocols/thearch-confirm-surface-v1.xml.
//
// Who may show a dialog and whose input counts is in helpers/ThearchTrust.hpp.
// A request nobody answers in time is denied.

class CThearchConfirmRole : public ISurfaceRole {
  public:
    virtual eSurfaceRole role() {
        return SURFACE_ROLE_THEARCH_CONFIRM;
    }
};

// One pending confirmation. It is settled exactly once, and every way of
// settling it other than an explicit approval is a denial.
class CThearchConfirmSurface {
  public:
    CThearchConfirmSurface(SP<CThearchConfirmSurfaceV1> resource_, SP<CPromiseResolver<std::string>> resolver_);
    ~CThearchConfirmSurface();

    bool                       good();
    PHLMONITOR                 monitor();
    SP<CWLSurfaceResource>     surface();
    void                       onClick(); // a real one, that is about to be sent to the dialog

    WP<CThearchConfirmSurface> m_self;

  private:
    SP<CThearchConfirmSurfaceV1>      m_resource;
    const wl_client*                  m_client = nullptr; // only to compare against
    SP<CPromiseResolver<std::string>> m_resolver;
    WP<CWLSurfaceResource>            m_surface;
    PHLMONITORREF                     m_monitor;
    SP<CEventLoopTimer>               m_deadline;

    bool                              m_assigned = false; // has a surface, or had one
    bool                              m_acked    = false;
    bool                              m_shown    = false; // on screen, waiting for the human
    bool                              m_clicked  = false;
    bool                              m_settled  = false;

    struct {
        CHyprSignalListener surfaceCommit;
        CHyprSignalListener surfaceDestroy;
        CHyprSignalListener monitorMode;
        CHyprSignalListener monitorPower;
        CHyprSignalListener monitorDisconnect;
    } m_listeners;

    void assign(SP<CWLSurfaceResource> surface);
    void sendConfigure();
    void onCommit();
    void show();
    void hide();
    void settle(bool approved);
    void restartClock(); // until the request is denied for want of an answer
    void stopClock();
    void close(); // the compositor denies it and tells the helper

    friend class CThearchConfirmProtocol;
};

class CThearchConfirmProtocol : public IWaylandProtocol {
  public:
    CThearchConfirmProtocol(const wl_interface* iface, const int& ver, const std::string& name);

    virtual void bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id);

    // Asks the human. Resolves to exactly "approved" or "denied". abandon is set
    // to what takes the question back, for when whoever asked stops waiting.
    SP<CPromise<std::string>> requestConfirmation(const std::string& summary, std::function<void()>* abandon);

    // The dialog that is on screen right now, if any. Never set while the
    // session is locked. The dialog owns the keyboard, and everything on its
    // monitor that comes from the pointer.
    SP<CThearchConfirmSurface> active();
    SP<CThearchConfirmSurface> active(PHLMONITOR monitor);

    // Whether to drop what this device does. While a dialog is up only the human
    // may click or move the pointer, not a program that pretends to be one.
    bool ignores(SP<IHID> device);

  private:
    void                                      onManagerDestroy(CThearchConfirmManagerV1* manager, const wl_client* client);
    void                                      destroyResource(CThearchConfirmSurface* surface);

    std::vector<UP<CThearchConfirmManagerV1>> m_managers;
    std::vector<SP<CThearchConfirmSurface>>   m_pending;

    struct {
        CHyprSignalListener sessionLock;
    } m_listeners;

    friend class CThearchConfirmSurface;
};

namespace PROTO {
    inline UP<CThearchConfirmProtocol> thearchConfirm;
};
