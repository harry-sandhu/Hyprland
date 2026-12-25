#include "ThearchTrust.hpp"
#include "MiscFunctions.hpp"
#include "../debug/log/Logger.hpp"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <vector>
#include <libinput.h>
#include <sys/stat.h>

// Not a setting. Whatever can change the settings could point this at itself.
constexpr const char* DIALOG_HELPER = "/usr/lib/thearch/thearch-confirm-dialog";

// Input made by programs that may answer a dialog anyway, for people who cannot
// use a mouse. One per line, either the full path of the program that makes a
// Wayland virtual device, or "device:" and the name of a uinput device as
// `hyprctl devices` shows it. Names can be copied, so the second kind trusts
// everything that can write to /dev/uinput.
constexpr const char* ALLOWED_INPUT = "/etc/thearch/confirm-allowed-input";

static bool           onlyRootCanWrite(const char* path) {
    struct stat s = {};
    return stat(path, &s) == 0 && s.st_uid == 0 && !(s.st_mode & (S_IWGRP | S_IWOTH));
}

// Compares the files themselves. The path /proc shows is not proof: any user can
// give a process a private mount in which their own program has a trusted path.
static bool runs(const wl_client* client, const char* path) {
    pid_t pid = 0;
    wl_client_get_credentials(client, &pid, nullptr, nullptr);

    struct stat running = {}, expected = {};
    return pid > 0 && stat(std::format("/proc/{}/exe", pid).c_str(), &running) == 0 && stat(path, &expected) == 0 && running.st_dev == expected.st_dev &&
        running.st_ino == expected.st_ino;
}

static std::vector<std::string> allowedInput() {
    if (!std::filesystem::exists(ALLOWED_INPUT))
        return {};

    if (!onlyRootCanWrite(ALLOWED_INPUT)) {
        LOG(Log::WARN, "ThearchTrust: not using {}, because others than root can write to it", ALLOWED_INPUT);
        return {};
    }

    std::vector<std::string> lines;
    std::ifstream            file(ALLOWED_INPUT);
    for (std::string line; std::getline(file, line);) {
        if (!line.empty() && line[0] != '#')
            lines.emplace_back(line);
    }
    return lines;
}

bool Thearch::isDialogHelper(const wl_client* client) {
    return onlyRootCanWrite(DIALOG_HELPER) && runs(client, DIALOG_HELPER);
}

bool Thearch::mayAnswer(libinput_device* device, const std::string& name) {
    if (!device)
        return true;

    // Devices made through /dev/uinput are the ones directly in here. Bluetooth
    // devices are virtual to the kernel as well, but live elsewhere.
    std::error_code ec;
    const auto      PATH = std::filesystem::canonical(std::format("/sys/class/input/{}", libinput_device_get_sysname(device)), ec).string();
    if (!ec && !PATH.starts_with("/sys/devices/virtual/input/"))
        return true;

    return std::ranges::contains(allowedInput(), "device:" + deviceNameToInternalString(name));
}

bool Thearch::mayAnswer(const wl_client* client) {
    return std::ranges::any_of(allowedInput(), [client](const auto& line) { return line[0] == '/' && runs(client, line.c_str()); });
}
