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

struct Keyboard {
    usb_device_handle_t device = nullptr;
    usb_transfer_t *interrupt = nullptr;
    usb_transfer_t *control = nullptr;
    uint8_t number = 0;
    uint8_t endpoint = 0;
    std::array<uint8_t, 8> previous{};
    bool gone = false, pending = false, configuring = false, ready = false;
};

std::array<Keyboard, 4> keyboards{};
usb_host_client_handle_t client;
std::atomic<unsigned> keyEdges{0};
std::atomic<bool> keyboardPresent{false};

void updatePresence() {
    keyboardPresent.store(std::any_of(keyboards.begin(), keyboards.end(), [](const Keyboard &keyboard) {
        return keyboard.ready && !keyboard.gone;
    }));
}

void queueRead(Keyboard &keyboard) {
    if (keyboard.gone) return;
    if (usb_host_transfer_submit(keyboard.interrupt) == ESP_OK) keyboard.pending = true;
    else keyboard.gone = true;
}

unsigned keyForUsage(uint8_t usage) {
    switch (usage) {
        case 0x28: return Any | Select;
        case 0x29: return Any | Back;
        case 0x4f: return Any | Right;
        case 0x50: return Any | Left;
        case 0x51: return Any | Down;
        case 0x52: return Any | Up;
        default: return Any;
    }
}

void receive(usb_transfer_t *transfer) {
    auto &keyboard = *static_cast<Keyboard *>(transfer->context);
    keyboard.pending = false;
    if (keyboard.gone || transfer->status == USB_TRANSFER_STATUS_NO_DEVICE) {
        keyboard.gone = true;
        return;
    }
    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        if (transfer->actual_num_bytes >= 8) {
            const auto *report = transfer->data_buffer;
            auto &last = keyboard.previous;
            unsigned edges = (report[0] & ~last[0]) ? Any : 0;
            for (int i = 2; i < 8; ++i) {
                if (report[i] > 3 && std::find(last.begin() + 2, last.end(), report[i]) == last.end())
                    edges |= keyForUsage(report[i]);
            }
            std::copy_n(report, 8, last.begin());
            if (edges) keyEdges.fetch_or(edges);
        }
    } else if (usb_host_endpoint_clear(keyboard.device, keyboard.endpoint) != ESP_OK) {
        keyboard.gone = true;
        return;
    }
    queueRead(keyboard);
}

void protocolSet(usb_transfer_t *transfer) {
    auto &keyboard = *static_cast<Keyboard *>(transfer->context);
    keyboard.configuring = false;
    if (keyboard.gone) return;
    if (transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        keyboard.gone = true;
        return;
    }
    keyboard.ready = true;
    updatePresence();
    launcherConsolePrintln("Tab5Launcher USB keyboard ready");
    queueRead(keyboard);
}

bool setBootProtocol(Keyboard &keyboard) {
    if (usb_host_transfer_alloc(USB_SETUP_PACKET_SIZE, 0, &keyboard.control) != ESP_OK) return false;
    auto *t = keyboard.control;
    auto *setup = reinterpret_cast<usb_setup_packet_t *>(t->data_buffer);
    *setup = {};
    setup->bmRequestType = 0x21;
    setup->bRequest = 0x0b;
    setup->wIndex = keyboard.number;
    t->num_bytes = USB_SETUP_PACKET_SIZE;
    t->device_handle = keyboard.device;
    t->bEndpointAddress = 0;
    t->callback = protocolSet;
    t->context = &keyboard;
    if (usb_host_transfer_submit_control(client, t) != ESP_OK) return false;
    keyboard.configuring = true;
    return true;
}

void connect(unsigned address) {
    const auto free =
        std::find_if(keyboards.begin(), keyboards.end(), [](const Keyboard &k) { return !k.device; });
    if (free == keyboards.end()) return;
    usb_device_handle_t device = nullptr;
    if (usb_host_device_open(client, address, &device) != ESP_OK) return;
    const usb_config_desc_t *config = nullptr;
    if (usb_host_get_active_config_descriptor(device, &config) != ESP_OK) {
        usb_host_device_close(client, device);
        return;
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(config);
    bool candidate = false;
    uint8_t iface = 0;
    for (unsigned i = 0; i + 2 <= config->wTotalLength;) {
        const auto *entry = bytes + i;
        const unsigned length = entry[0];
        if (length < 2 || i + length > config->wTotalLength) break;
        if (entry[1] == 4 && length >= 9) {
            iface = entry[2];
            candidate = !entry[3] && entry[5] == 3 && entry[6] == 1 && entry[7] == 1;
        } else if (candidate && entry[1] == 5 && length >= 7 && (entry[2] & 0x80) && (entry[3] & 3) == 3) {
            const unsigned packet = (entry[4] | (unsigned(entry[5]) << 8)) & 0x7ff;
            if (packet >= 8 && packet <= 64 && usb_host_interface_claim(client, device, iface, 0) == ESP_OK) {
                auto &keyboard = *free;
                keyboard.device = device;
                keyboard.number = iface;
                keyboard.endpoint = entry[2];
                if (usb_host_transfer_alloc(packet, 0, &keyboard.interrupt) != ESP_OK) {
                    keyboard.gone = true;
                    return;
                }
                auto *t = keyboard.interrupt;
                t->device_handle = device;
                t->bEndpointAddress = keyboard.endpoint;
                t->num_bytes = packet;
                t->callback = receive;
                t->context = &keyboard;
                if (!setBootProtocol(keyboard)) keyboard.gone = true;
                return;
            }
        }
        i += length;
    }
    usb_host_device_close(client, device);
}

void usbEvent(const usb_host_client_event_msg_t *msg, void *) {
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) return connect(msg->new_dev.address);
    if (msg->event != USB_HOST_CLIENT_EVENT_DEV_GONE) return;
    for (auto &keyboard : keyboards) {
        if (keyboard.device != msg->dev_gone.dev_hdl) continue;
        keyboard.gone = true;
        if (keyboard.pending) {
            usb_host_endpoint_halt(keyboard.device, keyboard.endpoint);
            usb_host_endpoint_flush(keyboard.device, keyboard.endpoint);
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
        for (auto &keyboard : keyboards) {
            if (!keyboard.gone || keyboard.pending || keyboard.configuring) continue;
            if (usb_host_interface_release(client, keyboard.device, keyboard.number) != ESP_OK) continue;
            if (keyboard.interrupt) usb_host_transfer_free(keyboard.interrupt);
            if (keyboard.control) usb_host_transfer_free(keyboard.control);
            usb_host_device_close(client, keyboard.device);
            keyboard = {};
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
    config.async.client_event_callback = usbEvent;
    if (usb_host_client_register(&config, &client) != ESP_OK) return;
    xTaskCreate(events, "tab5usb-host", 4096, nullptr, 5, nullptr);
    xTaskCreate(worker, "tab5usb-input", 4096, nullptr, 4, nullptr);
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

bool tab5UsbKeyboardPresent() { return keyboardPresent.load(); }
