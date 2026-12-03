#include "../../src/idf/launcher_platform.h"
#include "../../src/powerSave.h"
#include "../../src/tab5_home.h"

#include <M5Unified.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <globals.h>
#include <usb/usb_host.h>

namespace {

enum Key : unsigned { Left = 1, Right = 2, Up = 4, Down = 8, Select = 16, Back = 32, Any = 64 };
enum class Kind { Keyboard, Xbox, Switch, Hid };
enum class Control { BootProtocol, Descriptor, None };

struct Field {
    uint16_t offset = 0;
    uint8_t width = 0;
};
struct Profile {
    uint8_t report = 0;
    uint8_t buttonCount = 0;
    std::array<Field, 32> buttons{};
    Field hat{};
};
struct Port {
    usb_device_handle_t device = nullptr;
    usb_transfer_t *interrupt = nullptr;
    usb_transfer_t *control = nullptr;
    Kind kind = Kind::Hid;
    Control request = Control::None;
    uint8_t number = 0;
    uint8_t endpoint = 0;
    unsigned previous = 0;
    uint32_t lastButtons = 0;
    std::array<Profile, 4> reports{};
    unsigned profiles = 0;
    bool gone = false, pending = false, ready = false;
};

std::array<Port, 6> ports{};
usb_host_client_handle_t client;
std::atomic<unsigned> keyEdges{0};
std::atomic<bool> controllerPresent{false}, keyboardPresent{false};

unsigned little16(const uint8_t *p) { return p[0] | (unsigned(p[1]) << 8); }

unsigned bits(const uint8_t *p, size_t size, Field field) {
    if (!field.width || field.offset + field.width > size * 8) return 0;
    unsigned value = 0;
    for (unsigned i = 0; i < field.width; ++i) {
        const unsigned bit = field.offset + i;
        value |= ((p[bit / 8] >> (bit % 8)) & 1u) << i;
    }
    return value;
}

unsigned hat(unsigned value) {
    constexpr unsigned directions[] = {
        Up, Up | Right, Right, Right | Down, Down, Down | Left, Left, Left | Up
    };
    return value < std::size(directions) ? directions[value] : 0;
}

unsigned keyboard(const uint8_t *p, size_t size) {
    if (size < 8) return 0;
    unsigned keys = p[0] ? Any : 0;
    for (size_t i = 2; i < 8; ++i) {
        if (!p[i]) continue;
        keys |= Any;
        switch (p[i]) {
            case 0x28: keys |= Select; break;
            case 0x29: keys |= Back; break;
            case 0x4f: keys |= Right; break;
            case 0x50: keys |= Left; break;
            case 0x51: keys |= Down; break;
            case 0x52: keys |= Up; break;
        }
    }
    return keys;
}

unsigned xbox(const uint8_t *p, size_t size, uint32_t &buttons) {
    if (size < 14 || p[0] != 0 || p[1] != 0x14) return 0;
    buttons = little16(p + 2);
    if (p[4] > 24) buttons |= 1u << 16;
    if (p[5] > 24) buttons |= 1u << 17;
    unsigned keys = 0;
    if (buttons & 1) keys |= Up;
    if (buttons & 2) keys |= Down;
    if (buttons & 4) keys |= Left;
    if (buttons & 8) keys |= Right;
    if (buttons & 0x1000) keys |= Select;
    if (buttons & 0x2000) keys |= Back;
    const auto horizontal = static_cast<int16_t>(little16(p + 6));
    const auto vertical = static_cast<int16_t>(little16(p + 8));
    if (horizontal < -16000) keys |= Left;
    if (horizontal > 16000) keys |= Right;
    if (vertical < -16000) keys |= Down;
    if (vertical > 16000) keys |= Up;
    return keys;
}

unsigned switchPad(const uint8_t *p, size_t size, uint32_t &buttons) {
    if (size < 4) return 0;
    if (p[0] == 0x3f) {
        buttons = little16(p + 1);
        return (buttons & 4 ? Select : 0) | (buttons & 2 ? Back : 0) | hat(p[3] & 15);
    }
    if ((p[0] != 0x30 && p[0] != 0x21) || size < 6) return 0;
    buttons = unsigned(p[3]) | unsigned(p[4]) << 8 | unsigned(p[5]) << 16;
    unsigned keys = 0;
    if (p[3] & 8) keys |= Select;
    if (p[3] & 4) keys |= Back;
    if (p[5] & 1) keys |= Down;
    if (p[5] & 2) keys |= Up;
    if (p[5] & 4) keys |= Right;
    if (p[5] & 8) keys |= Left;
    return keys;
}

unsigned generic(const Port &port, const uint8_t *p, size_t size, uint32_t &buttons) {
    for (unsigned i = 0; i < port.profiles; ++i) {
        const auto &report = port.reports[i];
        if (report.report && (!size || report.report != p[0])) continue;
        if (report.report) {
            ++p;
            --size;
        }
        for (unsigned j = 0; j < report.buttonCount; ++j) {
            if (bits(p, size, report.buttons[j])) buttons |= 1u << j;
        }
        unsigned keys = report.hat.width ? hat(bits(p, size, report.hat)) : 0;
        return keys | (buttons & 1 ? Select : 0) | (buttons & 2 ? Back : 0);
    }
    return 0;
}

bool parseReport(Port &port, const uint8_t *data, size_t size) {
    // Parse absolute button fields and the hat switch inside gamepad/joystick collections.
    std::array<unsigned, 256> offsets{};
    unsigned usagePage = 0, count = 0, width = 0, report = 0, usageCount = 0;
    unsigned usageMin = 0, depth = 0, gameDepth = 0;
    std::array<unsigned, 24> usages{};
    for (size_t pos = 0; pos < size;) {
        const uint8_t item = data[pos++];
        if (item == 0xfe) {
            if (pos + 2 > size || pos + 2 + data[pos] > size) return false;
            pos += 2 + data[pos];
            continue;
        }
        unsigned n = item & 3;
        if (n == 3) n = 4;
        if (pos + n > size) return false;
        unsigned value = 0;
        for (unsigned i = 0; i < n; ++i) value |= unsigned(data[pos++]) << (i * 8);
        switch (item & 0xfc) {
            case 0x04: usagePage = value; break;
            case 0x08:
                if (usageCount < usages.size()) usages[usageCount++] = value;
                break;
            case 0x18: usageMin = value; break;
            case 0x74: width = value; break;
            case 0x84: report = value & 255; break;
            case 0x94: count = value; break;
            case 0xa0:
                ++depth;
                if (!gameDepth && value == 1 && usagePage == 1 && usageCount &&
                    (usages[0] == 4 || usages[0] == 5))
                    gameDepth = depth;
                break;
            case 0xc0:
                if (depth == gameDepth) gameDepth = 0;
                if (depth) --depth;
                break;
            case 0x80: {
                if (width > 32 || count > 512 || offsets[report] + width * count > 8192) return false;
                if (gameDepth && !(value & 1) && (value & 2) && width && (usagePage == 9 || usagePage == 1)) {
                    Profile *profile = nullptr;
                    for (unsigned j = 0; j < port.profiles; ++j)
                        if (port.reports[j].report == report) profile = &port.reports[j];
                    if (!profile && port.profiles < port.reports.size()) {
                        profile = &port.reports[port.profiles++];
                        profile->report = report;
                    }
                    if (profile) {
                        for (unsigned j = 0; j < count; ++j) {
                            const Field field{uint16_t(offsets[report] + j * width), uint8_t(width)};
                            if (usagePage == 9 && profile->buttonCount < profile->buttons.size())
                                profile->buttons[profile->buttonCount++] = field;
                            const unsigned usage = j < usageCount ? usages[j] : usageMin + j;
                            if (usagePage == 1 && usage == 0x39) profile->hat = field;
                        }
                    }
                }
                offsets[report] += width * count;
                break;
            }
        }
        if (!(item & 0x0c)) {
            usageCount = 0;
            usageMin = 0;
        }
    }
    return std::any_of(port.reports.begin(), port.reports.begin() + port.profiles, [](const Profile &r) {
        return r.buttonCount || r.hat.width;
    });
}

void updatePresence() {
    bool pad = false, kb = false;
    for (const auto &port : ports) {
        if (!port.ready || port.gone) continue;
        if (port.kind == Kind::Keyboard) kb = true;
        else pad = true;
    }
    controllerPresent.store(pad);
    keyboardPresent.store(kb);
}

void queueRead(Port &port) {
    if (port.gone) return;
    if (usb_host_transfer_submit(port.interrupt) == ESP_OK) port.pending = true;
    else port.gone = true;
}

void receive(usb_transfer_t *transfer) {
    auto &port = *static_cast<Port *>(transfer->context);
    port.pending = false;
    if (port.gone || transfer->status == USB_TRANSFER_STATUS_NO_DEVICE) {
        port.gone = true;
        return;
    }
    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        const uint8_t *p = transfer->data_buffer;
        const size_t size = transfer->actual_num_bytes;
        uint32_t buttons = 0;
        unsigned keys = 0;
        switch (port.kind) {
            case Kind::Keyboard: keys = keyboard(p, size); break;
            case Kind::Xbox:
                if (size < 14 || p[0] != 0 || p[1] != 0x14) {
                    queueRead(port);
                    return;
                }
                keys = xbox(p, size, buttons);
                break;
            case Kind::Switch:
                if (size < 4 || (p[0] != 0x3f && p[0] != 0x30 && p[0] != 0x21)) {
                    queueRead(port);
                    return;
                }
                keys = switchPad(p, size, buttons);
                break;
            case Kind::Hid: keys = generic(port, p, size, buttons); break;
        }
        const bool pressed = (buttons & ~port.lastButtons) != 0;
        const unsigned edges = (keys & ~port.previous) | (pressed ? Any : 0);
        port.lastButtons = buttons;
        port.previous = keys;
        if (edges) {
            keyEdges.fetch_or(edges);
            if (port.kind != Kind::Keyboard) launcherConsolePrintln("Tab5Launcher controller input");
        }
    } else if (usb_host_endpoint_clear(port.device, port.endpoint) != ESP_OK) {
        port.gone = true;
        return;
    }
    queueRead(port);
}

void controlComplete(usb_transfer_t *transfer) {
    auto &port = *static_cast<Port *>(transfer->context);
    const Control request = port.request;
    port.request = Control::None;
    if (port.gone) return;
    if (request == Control::Descriptor && (transfer->status != USB_TRANSFER_STATUS_COMPLETED ||
                                           transfer->actual_num_bytes < USB_SETUP_PACKET_SIZE ||
                                           !parseReport(
                                               port,
                                               transfer->data_buffer + USB_SETUP_PACKET_SIZE,
                                               transfer->actual_num_bytes - USB_SETUP_PACKET_SIZE
                                           ))) {
        port.gone = true;
        return;
    }
    port.ready = true;
    updatePresence();
    launcherConsolePrintln(
        port.kind == Kind::Keyboard ? "Tab5Launcher USB keyboard ready" : "Tab5Launcher USB controller ready"
    );
    queueRead(port);
}

bool requestReport(Port &port, Control request, size_t length) {
    if (usb_host_transfer_alloc(USB_SETUP_PACKET_SIZE + length, 0, &port.control) != ESP_OK) return false;
    auto *t = port.control;
    auto *setup = reinterpret_cast<usb_setup_packet_t *>(t->data_buffer);
    *setup = {};
    setup->bmRequestType = request == Control::Descriptor ? 0x81 : 0x21;
    setup->bRequest = request == Control::Descriptor ? 6 : 0x0b;
    setup->wValue = request == Control::Descriptor ? 0x2200 : 0;
    setup->wIndex = port.number;
    setup->wLength = length;
    t->num_bytes = USB_SETUP_PACKET_SIZE + length;
    t->device_handle = port.device;
    t->bEndpointAddress = 0;
    t->callback = controlComplete;
    t->context = &port;
    if (usb_host_transfer_submit_control(client, t) != ESP_OK) return false;
    port.request = request;
    return true;
}

void connect(unsigned address) {
    const auto free = std::find_if(ports.begin(), ports.end(), [](const Port &p) { return !p.device; });
    if (free == ports.end()) return;
    usb_device_handle_t device = nullptr;
    if (usb_host_device_open(client, address, &device) != ESP_OK) return;
    const usb_config_desc_t *config = nullptr;
    const usb_device_desc_t *descriptor = nullptr;
    if (usb_host_get_active_config_descriptor(device, &config) != ESP_OK ||
        usb_host_get_device_descriptor(device, &descriptor) != ESP_OK) {
        usb_host_device_close(client, device);
        return;
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(config);
    const bool switchDevice = descriptor->idVendor == 0x057e && descriptor->idProduct == 0x2009;
    bool candidate = false;
    uint8_t iface = 0;
    size_t reportSize = 0;
    Kind kind = Kind::Hid;
    for (unsigned i = 0; i + 2 <= config->wTotalLength;) {
        const auto *entry = bytes + i;
        const unsigned length = entry[0];
        if (length < 2 || i + length > config->wTotalLength) break;
        if (entry[1] == 4 && length >= 9) {
            candidate = false;
            reportSize = 0;
            iface = entry[2];
            if (!entry[3]) {
                if (entry[5] == 0xff && entry[6] == 0x5d && entry[7] == 1)
                    kind = Kind::Xbox, candidate = true;
                else if (entry[5] == 3) {
                    candidate = true;
                    kind = entry[6] == 1 && entry[7] == 1 ? Kind::Keyboard
                           : switchDevice                 ? Kind::Switch
                                                          : Kind::Hid;
                }
            }
        } else if (candidate && entry[1] == 0x21 && length >= 9 && entry[6] == 0x22) {
            reportSize = little16(entry + 7);
        } else if (candidate && entry[1] == 5 && length >= 7 && (entry[2] & 0x80) && (entry[3] & 3) == 3) {
            const auto packet = little16(entry + 4) & 0x7ff;
            if (packet && packet <= 512 && (kind != Kind::Hid || (reportSize && reportSize <= 1024)) &&
                usb_host_interface_claim(client, device, iface, 0) == ESP_OK) {
                auto &port = *free;
                port.device = device;
                port.number = iface;
                port.kind = kind;
                port.endpoint = entry[2];
                if (usb_host_transfer_alloc(packet, 0, &port.interrupt) != ESP_OK) {
                    port.gone = true;
                    return;
                }
                auto *t = port.interrupt;
                t->device_handle = device;
                t->bEndpointAddress = port.endpoint;
                t->num_bytes = packet;
                t->callback = receive;
                t->context = &port;
                if (kind == Kind::Hid || kind == Kind::Keyboard) {
                    const bool ok = kind == Kind::Hid ? requestReport(port, Control::Descriptor, reportSize)
                                                      : requestReport(port, Control::BootProtocol, 0);
                    if (!ok) port.gone = true;
                } else {
                    port.ready = true;
                    updatePresence();
                    launcherConsolePrintln("Tab5Launcher USB controller ready");
                    queueRead(port);
                }
                return;
            }
        }
        i += length;
    }
    usb_host_device_close(client, device);
}

void USBEvent(const usb_host_client_event_msg_t *msg, void *) {
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) connect(msg->new_dev.address);
    if (msg->event != USB_HOST_CLIENT_EVENT_DEV_GONE) return;
    for (auto &port : ports) {
        if (port.device != msg->dev_gone.dev_hdl) continue;
        port.gone = true;
        if (port.pending) {
            usb_host_endpoint_halt(port.device, port.endpoint);
            usb_host_endpoint_flush(port.device, port.endpoint);
        }
    }
    updatePresence();
}

void events(void *) {
    while (true) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

void worker(void *) {
    while (true) {
        usb_host_client_handle_events(client, pdMS_TO_TICKS(30));
        for (auto &port : ports) {
            if (!port.gone || port.pending || port.request != Control::None) continue;
            if (usb_host_interface_release(client, port.device, port.number) != ESP_OK) continue;
            if (port.interrupt) usb_host_transfer_free(port.interrupt);
            if (port.control) usb_host_transfer_free(port.control);
            usb_host_device_close(client, port.device);
            port = {};
            updatePresence();
        }
    }
}
} // namespace

void tab5UsbStart() {
    usb_host_config_t host{};
    host.peripheral_map = 1;
    host.root_port_unpowered = true;
    if (usb_host_install(&host) != ESP_OK) {
        launcherConsolePrintln("Tab5Launcher USB host unavailable");
        return;
    }
    usb_host_client_config_t config{};
    config.max_num_event_msg = 8;
    config.async.client_event_callback = USBEvent;
    if (usb_host_client_register(&config, &client) != ESP_OK) return;
    xTaskCreate(events, "tab5usb-host", 4096, nullptr, 5, nullptr);
    xTaskCreate(worker, "tab5usb-input", 6144, nullptr, 4, nullptr);
    M5.Power.setExtOutput(true, m5::ext_USB);
    usb_host_lib_set_root_port_power(true);
}

void tab5UsbPoll() {
    const unsigned keys = keyEdges.exchange(0);
    if (!keys || wakeUpScreen()) return;
    AnyKeyPress = true;
    if (keys & Left) PrevPress = true;
    if (keys & Right) NextPress = true;
    if (keys & Up) UpPress = true;
    if (keys & Down) DownPress = true;
    if (keys & Select) SelPress = true;
    if (keys & Back) EscPress = true;
}

bool tab5ControllerPresent() { return controllerPresent.load(); }
bool tab5UsbKeyboardPresent() { return keyboardPresent.load(); }
