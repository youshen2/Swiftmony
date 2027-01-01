// SPDX-License-Identifier: AGPL-3.0-only
// Virtual power supply layout adapted from Droidmony drivers/helpers/zone.c.
#include "Display.hpp"
#include "../Filesystem/Scratch.hpp"

namespace {
const std::string root = "/sys/devices/virtual/power_supply";
const std::string battery = root + "/battery", usb = root + "/usb";
} // namespace

void sm_device_battery(SMDevice *device, uint8_t percent, bool charging, bool plugged) {
    std::lock_guard guard(device->lock);
    device->battery = SMDevice::Battery{percent, charging, plugged};
    device->inputReady = true;
    device->inputChanged.notify_one();
}

void Scratch::powerDevices() {
    nodes[root] = makeNode(S_IFDIR | 0755);
    nodes["/sys/class/power_supply"] = makeNode(S_IFDIR | 0755);
    for (auto name : {"battery", "usb"}) {
        auto path = root + "/" + name;
        nodes[path] = makeNode(S_IFDIR | 0755);
        putText(std::string("/sys/class/power_supply/") + name, path, S_IFLNK | 0777);
        putText(path + "/subsystem", "/sys/class/power_supply", S_IFLNK | 0777);
    }
    putText(usb + "/type", "Mains\n");
    putText(battery + "/type", "Battery\n");
    putText(battery + "/present", "1\n");
    putText(battery + "/health", "Good\n");
    putText(battery + "/technology", "Li-ion\n");
    putText(battery + "/voltage_now", "4200000\n");
    putText(battery + "/temp", "250\n");
    putText(battery + "/charge_full", "5000000\n");
    setBattery(100, false, true);
}

void Scratch::setBattery(uint8_t percent, bool charging, bool plugged) {
    const char *status = charging        ? "Charging"
                         : !plugged      ? "Discharging"
                         : percent >= 99 ? "Full"
                                         : "Not charging";
    auto level = std::to_string(percent);
    auto charge = std::to_string(percent * 50000) + "\n";
    std::string online = plugged ? "1\n" : "0\n";
    putText(battery + "/capacity", level + "\n");
    putText(battery + "/status", std::string(status) + "\n");
    putText(battery + "/charge_now", charge);
    putText(battery + "/charge_counter", charge);
    putText(usb + "/online", online);
    putText(battery + "/uevent",
            std::string("POWER_SUPPLY_NAME=battery\nPOWER_SUPPLY_STATUS=") + status +
                "\nPOWER_SUPPLY_PRESENT=1\nPOWER_SUPPLY_CAPACITY=" + level +
                "\nPOWER_SUPPLY_CHARGE_NOW=" + charge,
            S_IFREG | 0644);
    putText(usb + "/uevent", "POWER_SUPPLY_NAME=usb\nPOWER_SUPPLY_ONLINE=" + online, S_IFREG | 0644);
    if (!ueventListeners.empty()) {
        emitUevent(usb + "/uevent", "change");
        emitUevent(battery + "/uevent", "change");
    }
}
