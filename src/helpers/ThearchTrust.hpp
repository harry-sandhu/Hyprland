#pragma once

#include <string>
#include <wayland-server-core.h>

struct libinput_device;

// TheArch: who may show a confirmation dialog, and who may answer one.
namespace Thearch {
    // Whether this client is the installed dialog app, and not something else
    // that would like to be asked for permission.
    bool isDialogHelper(const wl_client* client);

    // Whether clicks and movement from this device can come from the human: it is
    // real hardware, or root has listed it. Null if there is no libinput device,
    // which is the case when Hyprland runs in a window of another compositor.
    bool mayAnswer(libinput_device* device, const std::string& name);

    // The same for a virtual device, which is as trusted as the client that made it.
    bool mayAnswer(const wl_client* client);
}
