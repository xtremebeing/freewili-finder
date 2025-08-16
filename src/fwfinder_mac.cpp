#ifdef __APPLE__
// NOLINTBEGIN
#include <fwfinder.hpp>
#include <usbdef.hpp>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/usb/USBSpec.h>
#include <IOKit/serial/IOSerialKeys.h>
#include <sys/mount.h>
#include <functional>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <glob.h>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

// Helper to convert CFStringRef to std::string
auto cfstrAsString(CFStringRef string_ref) noexcept -> std::string {
    if (string_ref == nullptr) {
        return {};
    }
    CFIndex length = CFStringGetLength(string_ref);
    if (length == 0) {
        return {};
    }
    auto buffer = std::make_unique<char[]>(length + 1);
    if (!CFStringGetCString(string_ref, buffer.get(), length + 1, kCFStringEncodingUTF8)) {
        return {};
    }
    return buffer.get();
}

// Helper to get a property from an I/O Kit service
template <typename T>
auto getProperty(io_service_t service, CFStringRef prop) -> std::optional<T> {
    CFTypeRef prop_ref =
        IORegistryEntryCreateCFProperty(service, prop, kCFAllocatorDefault, kNilOptions);
    if (!prop_ref) {
        return std::nullopt;
    }

    T value {};
    bool success = false;
    if constexpr (std::is_same_v<T, std::string>) {
        if (CFGetTypeID(prop_ref) == CFStringGetTypeID()) {
            value = cfstrAsString((CFStringRef)prop_ref);
            success = true;
        }
    } else if constexpr (std::is_integral_v<T>) {
        if (CFGetTypeID(prop_ref) == CFNumberGetTypeID()) {
            success = CFNumberGetValue((CFNumberRef)prop_ref, kCFNumberSInt64Type, &value);
        }
    }

    CFRelease(prop_ref);
    if (success) {
        return value;
    }
    return std::nullopt;
}

struct SerialPortInfo {
    std::string path;
    int64_t vid = 0;
    int64_t pid = 0;
    std::string serial;
};

// Finds all serial ports and gathers their USB VID/PID and serial number.
auto getAllSerialPorts() -> std::vector<SerialPortInfo> {
    std::vector<SerialPortInfo> ports;
    glob_t glob_result;
    const char* patterns[] = { "/dev/cu.usb*", "/dev/tty.usb*" };

    for (const char* pattern : patterns) {
        if (glob(pattern, 0, nullptr, &glob_result) == 0) {
            for (size_t i = 0; i < glob_result.gl_pathc; ++i) {
                ports.push_back({ .path = glob_result.gl_pathv[i] });
            }
        }
        globfree(&glob_result);
    }

    CFMutableDictionaryRef matchingDict = IOServiceMatching(kIOSerialBSDServiceValue);
    if (!matchingDict) {
        return ports;
    }

    io_iterator_t iter;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matchingDict, &iter) != KERN_SUCCESS) {
        return ports;
    }

    io_service_t service;
    while ((service = IOIteratorNext(iter))) {
        std::string path;
        if (auto callout = getProperty<std::string>(service, CFSTR(kIOCalloutDeviceKey));
            callout.has_value()) {
            path = callout.value();
        } else if (auto dialin = getProperty<std::string>(service, CFSTR(kIODialinDeviceKey));
                   dialin.has_value()) {
            path = dialin.value();
        }

        for (auto& port : ports) {
            if (port.path == path) {
                io_registry_entry_t parent;
                if (IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent)
                    == KERN_SUCCESS) {
                    io_registry_entry_t usb_device = parent;
                    while (usb_device) {
                        if (IOObjectConformsTo(usb_device, kIOUSBDeviceClassName)) {
                            port.vid = getProperty<int64_t>(usb_device, CFSTR("idVendor")).value_or(0);
                            port.pid = getProperty<int64_t>(usb_device, CFSTR("idProduct")).value_or(0);
                            port.serial =
                                getProperty<std::string>(usb_device, CFSTR("USB Serial Number"))
                                    .value_or("");
                            IOObjectRelease(usb_device);
                            break;
                        }
                        io_registry_entry_t next_parent;
                        IORegistryEntryGetParentEntry(usb_device, kIOServicePlane, &next_parent);
                        IOObjectRelease(usb_device);
                        usb_device = next_parent;
                    }
                }
            }
        }
        IOObjectRelease(service);
    }
    IOObjectRelease(iter);

    return ports;
}

auto Fw::find_all() noexcept -> std::expected<Fw::FreeWiliDevices, std::string> {
    auto serialPorts = getAllSerialPorts();

    CFMutableDictionaryRef matchingDict = IOServiceMatching(kIOUSBDeviceClassName);
    if (!matchingDict) {
        return std::unexpected("IOServiceMatching() Failure");
    }

    io_iterator_t iter;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matchingDict, &iter) != KERN_SUCCESS) {
        std::stringstream ss;
        ss << "IOServiceGetMatchingServices() Failure: " << std::hex << iter;
        return std::unexpected(ss.str());
    }

    std::map<std::string, std::vector<USBDevice>> containerDevices;
    io_service_t usbDevice;
    while ((usbDevice = IOIteratorNext(iter))) {
        auto vid = getProperty<int64_t>(usbDevice, CFSTR("idVendor"));
        auto pid = getProperty<int64_t>(usbDevice, CFSTR("idProduct"));

        if (!vid.has_value() || !pid.has_value() || !Fw::is_vid_pid_whitelisted(vid.value(), pid.value())) {
            IOObjectRelease(usbDevice);
            continue;
        }

        auto serial = getProperty<std::string>(usbDevice, CFSTR("USB Serial Number")).value_or("");
        auto manuName = getProperty<std::string>(usbDevice, CFSTR("USB Vendor Name")).value_or("");
        auto productName = getProperty<std::string>(usbDevice, CFSTR("USB Product Name")).value_or("");
        auto addr = getProperty<int64_t>(usbDevice, CFSTR("locationID")).value_or(0);
        auto containerId = getProperty<std::string>(usbDevice, CFSTR("kUSBContainerID")).value_or("");

        std::optional<std::string> serialPort;
        for (const auto& port : serialPorts) {
            if (port.vid == vid.value() && port.pid == pid.value() && (port.serial.empty() || port.serial == serial)) {
                serialPort = port.path;
                break;
            }
        }

        std::optional<std::vector<std::string>> storagePaths;
        std::vector<std::string> bsdNames;
        std::function<void(io_service_t)> findBsdNamesRecursive =
            [&](io_service_t service) {
            if (IOObjectConformsTo(service, "IOMedia")) {
                CFBooleanRef leafRef = (CFBooleanRef)IORegistryEntryCreateCFProperty(
                    service, CFSTR("Leaf"), kCFAllocatorDefault, 0);
                bool isLeaf = false;
                if (leafRef) {
                    isLeaf = CFBooleanGetValue(leafRef);
                    CFRelease(leafRef);
                }

                if (isLeaf) {
                    if (auto name = getProperty<std::string>(service, CFSTR("BSD Name"))) {
                        bsdNames.push_back(name.value());
                    }
                }
            }

            io_iterator_t childIterator;
            if (IORegistryEntryGetChildIterator(service, kIOServicePlane, &childIterator)
                == KERN_SUCCESS) {
                io_service_t childService;
                while ((childService = IOIteratorNext(childIterator))) {
                    findBsdNamesRecursive(childService);
                    IOObjectRelease(childService);
                }
                IOObjectRelease(childIterator);
            }
        };

        findBsdNamesRecursive(usbDevice);

        if (!bsdNames.empty()) {
            struct statfs *mounts;
            int num_mounts = getmntinfo(&mounts, MNT_NOWAIT);
            if (num_mounts > 0) {
                std::vector<std::string> paths;
                for (const auto &bsdName : bsdNames) {
                    std::string devPath = "/dev/" + bsdName;
                    for (int i = 0; i < num_mounts; i++) {
                        if (strcmp(mounts[i].f_mntfromname, devPath.c_str()) == 0) {
                            paths.push_back(mounts[i].f_mntonname);
                        }
                    }
                }
                if (!paths.empty()) {
                    storagePaths = paths;
                }
            }
        }

        std::string deviceKey = containerId;
        if (Fw::isStandAloneDevice(vid.value(), pid.value())) {
            deviceKey = containerId + "_" + serial + "_" + std::to_string(vid.value()) + "_" + std::to_string(pid.value());
        }

        containerDevices[deviceKey].push_back(USBDevice{
            .kind = Fw::getUSBDeviceTypeFrom(vid.value(), pid.value()),
            .vid = static_cast<uint16_t>(vid.value()),
            .pid = static_cast<uint16_t>(pid.value()),
            .name = manuName + " " + productName,
            .serial = serial,
            .location = static_cast<uint32_t>(addr),
            .paths = storagePaths,
            .port = serialPort,
            ._raw = "" });

        IOObjectRelease(usbDevice);
    }
    IOObjectRelease(iter);

    Fw::FreeWiliDevices fwDevices;
    for (auto&& [key, devices] : containerDevices) {
        if (auto result = Fw::FreeWiliDevice::fromUSBDevices(devices); result.has_value()) {
            fwDevices.push_back(result.value());
        }
    }
    return fwDevices;
}


// NOLINTEND
#endif // __APPLE__