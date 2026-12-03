#include "../../src/tab5_home.h"

#include "../../src/app_registry.h"
#include "../../src/display.h"
#include "../../src/idf/launcher_platform.h"
#include "../../src/massStorage.h"
#include "../../src/nvs_helpers.h"
#include "../../src/onlineLauncher.h"
#include "../../src/partitioner.h"
#include "../../src/powerSave.h"
#include "../../src/sd_functions.h"
#include "../../src/settings.h"
#include "../../src/utils.h"

#include <algorithm>
#include <atomic>

void launcherInputLock();
void launcherInputUnlock();

namespace {
constexpr uint16_t gray(unsigned v) { return ((v >> 3) << 11) | ((v >> 2) << 5) | (v >> 3); }
constexpr uint16_t black = gray(0), panel = gray(21), rule = gray(52), text = gray(242);
constexpr uint16_t muted = gray(170), accent = gray(218), off = gray(133);
constexpr int left = 64, right = 1216, rowHeight = 107;
constexpr char settingsNamespace[] = "tab5ui";
constexpr char defaultKey[] = "default_app";

enum class Page { Home, Files, Review };
enum class Action { Tools, Sd, Back, File, Install, Auto, Remove, Launch, Previous, Next };
struct Rect {
    int x, y, w, h;
    bool has(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};
struct Button {
    Rect bounds;
    Action action;
    int value;
};
struct App {
    LauncherAppMetadata data;
    int slot;
    uint32_t size;
};
std::atomic<bool> homeActive{false};
std::atomic<uint32_t> touchEvent{0};
bool touchHeld = false; // Input task only.
Page page = Page::Home;
std::vector<App> apps;
std::vector<Button> buttons;
std::vector<Option> files;
String autoApp, directory = "/", image;
uint32_t bootStart = 0, bootDuration = 5000;
uint32_t lastPoll = 0, lastSdPoll = 0;
uint32_t systemBytes = 0, appBytes = 0, flashBytes = 0;
int shownSeconds = 0, appPage = 0, filePage = 0, focus = -1;
bool countdown = false, dirty = true;
bool keyboard = false, pad = false;
constexpr int appPageSize = 3;
constexpr int filePageSize = 4;

void label(const String &value, int x, int y, int size, uint16_t color, int width = 0) {
    tft->setTextFont(1);
    tft->setTextSize(size);
    tft->setTextColor(color);
    String fitting = value;
    if (width > 0 && fitting.length() > static_cast<unsigned>(width / (6 * size))) {
        const int length = width / (6 * size);
        fitting = fitting.substring(0, std::max(0, length - 3)) + "...";
    }
    tft->drawString(fitting, x, y, 1);
}

String mib(uint32_t bytes) { return String(double(bytes) / 1048576.0, 2) + " MiB"; }

void box(Rect r, uint16_t fill, uint16_t edge = rule) {
    tft->fillRoundRect(r.x, r.y, r.w, r.h, 9, fill);
    tft->drawRoundRect(r.x, r.y, r.w, r.h, 9, edge);
}

void buttonFace(Rect r, const String &name, bool highlighted, bool selected, bool enabled = true) {
    const uint16_t fill = highlighted ? accent : panel;
    box(r, fill, selected ? text : rule);
    if (selected) tft->drawRoundRect(r.x - 3, r.y - 3, r.w + 6, r.h + 6, 11, text);
    tft->setTextFont(1);
    const int font = name == "Auto-boot" ? 3 : 4;
    tft->setTextSize(font);
    tft->setTextColor(highlighted ? black : enabled ? text : gray(94));
    tft->drawCentreString(name, r.x + r.w / 2, r.y + (r.h - font * 8) / 2, 1);
}

void button(
    Rect r, const String &name, Action action, int value = 0, bool highlighted = false, bool enabled = true
) {
    const bool selected = enabled && focus == int(buttons.size());
    if (enabled) buttons.push_back({r, action, value});
    buttonFace(r, name, highlighted, selected, enabled);
}

bool refreshApps() {
    LauncherPartitionTable table;
    if (!launcherPartitionReadCurrent(table)) return false;
    apps.clear();
    systemBytes = appBytes = 0;
    flashBytes = table.flashSize;
    for (const auto &entry : table.entries) {
        if (!entry.isOtaApp()) systemBytes += entry.size;
        else appBytes += entry.size;
    }
    uint32_t free = 0;
    for (const auto &range : launcherPartitionFreeRanges(table)) free += range.size;
    if (flashBytes >= free + appBytes) systemBytes = flashBytes - free - appBytes;
    for (auto &app : launcherListInstalledApps()) {
        const auto *entry = launcherPartitionFindByLabel(table, app.label.c_str());
        if (entry) apps.push_back({std::move(app), entry->subtype - 0x10 + 1, entry->size});
    }
    appPage = std::min(appPage, std::max(0, (int(apps.size()) - 1) / appPageSize));
    return true;
}

void drawStatus() {
    if (keyboard) {
        tft->drawRoundRect(880, 32, 45, 29, 4, accent);
        for (int y = 40; y <= 47; y += 7)
            for (int x = 886; x <= 915; x += 6) tft->fillRect(x, y, 4, 3, accent);
        tft->fillRect(893, 54, 19, 2, accent);
    }
    if (pad) {
        tft->fillRoundRect(943, 33, 46, 30, 11, accent);
        tft->fillRect(951, 45, 13, 4, black);
        tft->fillRect(956, 40, 4, 13, black);
        tft->fillCircle(975, 42, 2, black);
        tft->fillCircle(980, 47, 2, black);
        tft->fillCircle(970, 47, 2, black);
        tft->fillCircle(975, 52, 2, black);
    }
    const auto color = sdcardMounted ? accent : off;
    tft->fillRect(1008, 28, 21, 39, color);
    tft->fillTriangle(1029, 28, 1040, 39, 1029, 39, color);
    tft->fillRect(1029, 39, 11, 28, color);
    for (int x = 1014; x < 1027; x += 5) tft->fillRect(x, 33, 2, 13, black);
    if (!sdcardMounted) label("?", 1049, 36, 3, off);
}

String launchText(const App &app) {
    return countdown && autoApp == app.data.label ? "Launch " + String(shownSeconds) : "Launch >";
}

void header() {
    label("Tab5Launcher", left, 26, 5, text);
    tft->drawFastHLine(0, 94, 1280, rule);
    drawStatus();
    button({1094, 10, 122, 73}, "Tools", Action::Tools);
}

void drawStorage(int y) {
    box({left, y, right - left, 114}, panel);
    label("Internal flash", left + 20, y + 12, 4, text);
    label(mib(flashBytes), right - 210, y + 16, 3, muted);
    constexpr int length = 1108;
    const int systemWidth = flashBytes ? (uint64_t(length) * systemBytes / flashBytes) : 0;
    const int occupied = flashBytes ? (uint64_t(length) * appBytes / flashBytes) : 0;
    tft->fillRect(left + 20, y + 56, length, 10, rule);
    tft->fillRect(left + 20, y + 56, systemWidth, 10, off);
    tft->fillRect(left + 20 + systemWidth, y + 56, occupied, 10, accent);
    const uint32_t free = flashBytes >= systemBytes + appBytes ? flashBytes - systemBytes - appBytes : 0;
    label(
        "System " + mib(systemBytes) + "   Apps " + mib(appBytes) + "   Free " + mib(free),
        left + 20,
        y + 78,
        3,
        muted,
        length
    );
}

void drawHome() {
    label("Installed apps", left, 144, 6, text);
    button({907, 114, 309, 84}, "+ Install SD", Action::Sd, 0, false, sdcardMounted);
    const int start = appPage * appPageSize;
    const int end = std::min(start + appPageSize, int(apps.size()));
    for (int i = start; i < end; ++i) {
        const auto &app = apps[i];
        const int y = 214 + (i - start) * rowHeight;
        const bool active = app.data.label == autoApp;
        box({left, y, right - left, 98}, panel);
        label(app.data.name, 84, y + 15, 5, text, 475);
        label("Slot " + String(app.slot) + "  " + mib(app.size), 86, y + 58, 3, muted, 470);
        button({575, y + 8, 247, 82}, "Auto-boot", Action::Auto, i);
        tft->fillCircle(598, y + 49, 6, active ? accent : off);
        button({834, y + 8, 160, 82}, "Remove", Action::Remove, i);
        button({1006, y + 8, 195, 82}, launchText(app), Action::Launch, i, active);
    }
    if (apps.empty()) label("No apps installed", 84, 254, 4, muted);
    if (apps.size() > appPageSize) {
        if (appPage > 0) button({left, 551, 153, 76}, "Prev", Action::Previous);
        if (end < int(apps.size())) button({right - 153, 551, 153, 76}, "Next", Action::Next);
    }
    if (end - start < appPageSize) drawStorage(226 + std::max(1, end - start) * rowHeight);
}

void drawFiles() {
    button({left, 110, 151, 74}, "< Back", Action::Back);
    label("Install from SD", left + 181, 126, 6, text);
    label(directory, left, 200, 3, muted, 1140);
    const int start = filePage * filePageSize;
    const int end = std::min(start + filePageSize, int(files.size()));
    for (int i = start; i < end; ++i) {
        const Rect r{left, 232 + (i - start) * 82, right - left, 74};
        const bool selected = focus == int(buttons.size());
        buttons.push_back({r, Action::File, i});
        box(r, panel, selected ? text : rule);
        label(files[i].label, r.x + 20, r.y + 22, 4, text, r.w - 60);
        label(">", r.x + r.w - 43, r.y + 22, 4, muted);
    }
    if (files.empty()) label("No firmware files in this folder", left, 246, 4, muted, 1152);
    if (filePage > 0) button({left, 564, 153, 78}, "Prev", Action::Previous);
    if (end < int(files.size())) button({right - 153, 564, 153, 78}, "Next", Action::Next);
}

void drawReview() {
    button({left, 110, 151, 74}, "< Back", Action::Back);
    label("Review install", left + 181, 126, 6, text);
    box({left, 213, right - left, 198}, panel);
    label(image.substring(image.lastIndexOf('/') + 1), left + 24, 238, 5, text, 1090);
    auto file = SDM.open(image);
    label(file ? "File size " + mib(file.size()) : "SD file unavailable", left + 24, 310, 4, muted);
    if (file) file.close();
    button({right - 245, 448, 245, 84}, "Install", Action::Install, 0, true, sdcardMounted);
}

void draw() {
    buttons.clear();
    tft->fillScreen(black);
    header();
    if (page == Page::Home) drawHome();
    else if (page == Page::Files) drawFiles();
    else drawReview();
    tft->drawFastHLine(0, 664, 1280, rule);
    label(
        countdown ? "Touch or press a button to cancel auto-boot" : "Touch or use arrows to navigate",
        left,
        682,
        3,
        muted
    );
    tft->display(false);
}

void readFiles() {
    onlyBins = noDotFiles = true;
    readFs(directory, files);
    if (!files.empty() && files.back().label == "> Back") files.pop_back();
    filePage = 0;
}

void go(Page destination) {
    page = destination;
    focus = -1;
    dirty = true;
}

void back() {
    if (page == Page::Review) return go(Page::Files);
    if (page != Page::Files || directory == "/") return go(Page::Home);
    directory = directory.substring(0, directory.lastIndexOf('/'));
    if (directory.isEmpty()) directory = "/";
    readFiles();
    go(Page::Files);
}

void enteringLegacy() {
    homeActive.store(false);
    touchEvent.store(0);
}

void returningFromLegacy() {
    launcherInputLock();
    resetGlobals();
    launcherInputUnlock();
    touchEvent.store(0);
    homeActive.store(true);
    dirty = true;
}

void tools() {
    enteringLegacy();
    std::vector<Option> options = {
        {"Back",              [] {}                  },
        {"Disable auto-boot",
         [] {
             if (lnvs::setString(settingsNamespace, defaultKey, "")) autoApp = "";
             else displayError("Could not save auto-boot");
         }                                           },
        {"Partitions",        [] { partList(); }     },
        {"USB storage",
         [] {
             if (setupSdCard()) MassStorage();
             else displayError("Insert SD card");
         }                                           },
        {"Network install",   [] { ota_function(); } },
        {"Settings",          [] { settings_menu(); }},
        {"Power off",         [] { powerOff(); }     },
    };
    loopOptions(options);
    refreshApps();
    go(Page::Home);
    returningFromLegacy();
}

void invoke(Button pressed) {
    switch (pressed.action) {
        case Action::Tools: tools(); break;
        case Action::Sd:
            directory = "/";
            readFiles();
            go(Page::Files);
            break;
        case Action::Back: back(); break;
        case Action::Previous:
            if (page == Page::Home) --appPage;
            else --filePage;
            go(page);
            break;
        case Action::Next:
            if (page == Page::Home) ++appPage;
            else ++filePage;
            go(page);
            break;
        case Action::File: {
            const String name = files[pressed.value].label;
            const bool folder = name.startsWith("/");
            const String path = (directory == "/" ? "" : directory) + (folder ? name : "/" + name);
            if (folder) {
                directory = path;
                readFiles();
                go(Page::Files);
            } else {
                image = path;
                go(Page::Review);
            }
            break;
        }
        case Action::Install:
            enteringLegacy();
            updateFromSD(image);
            refreshApps();
            returningFromLegacy();
            break;
        case Action::Auto: {
            const auto &app = apps[pressed.value].data;
            if (lnvs::setString(settingsNamespace, defaultKey, app.label.c_str())) {
                autoApp = app.label;
                launcherConsolePrintf("Tab5Launcher auto-boot set to %s\n", autoApp.c_str());
            } else displayError("Could not save auto-boot");
            dirty = true;
            break;
        }
        case Action::Remove:
        case Action::Launch: {
            const String label = apps[pressed.value].data.label;
            enteringLegacy();
            if (pressed.action == Action::Remove) launcherDeleteAppByLabel(label.c_str());
            else launcherBootAppByLabel(label.c_str());
            refreshApps();
            returningFromLegacy();
            break;
        }
    }
}

void cancelCountdown() {
    countdown = false;
    dirty = true;
    launcherConsolePrintln("Tab5Launcher auto-boot canceled");
}

} // namespace

bool tab5HomeActive() { return homeActive.load(); }

void tab5HomeTouch(bool pressed, uint16_t x, uint16_t y) {
    if (pressed && !touchHeld) touchEvent.store(0x80000000u | (uint32_t(y) << 16) | x);
    touchHeld = pressed;
}

void tab5HomeBegin() {
    BGCOLOR = black;
    FGCOLOR = text;
    ALCOLOR = gray(58);
    refreshApps();
    autoApp = lnvs::getString(settingsNamespace, defaultKey, 15);
    auto active =
        std::find_if(apps.begin(), apps.end(), [](const App &app) { return app.data.label == autoApp; });
    countdown = active != apps.end();
    shownSeconds = std::min<int>(4, bootTimer) + 1;
    bootDuration = shownSeconds * 1000;
    if (countdown) {
        appPage = std::distance(apps.begin(), active) / appPageSize;
        launcherConsolePrintf("Tab5Launcher auto-boot in %d seconds: %s\n", shownSeconds, autoApp.c_str());
    }
    homeActive.store(true);
    draw();
    dirty = false;
    bootStart = launcherMillis();
    launcherConsolePrintln("Tab5Launcher home ready (1280x720)");
}

void tab5HomeLoop() {
    launcherInputLock();
    const bool input = AnyKeyPress || SelPress || EscPress || NextPress || PrevPress || UpPress || DownPress;
    const bool select = SelPress, escape = EscPress;
    const int direction = (NextPress || DownPress) - (PrevPress || UpPress);
    if (input) resetGlobals();
    launcherInputUnlock();
    const uint32_t touch = touchEvent.exchange(0);

    if (countdown && (input || touch)) cancelCountdown();
    else if (touch) {
        const int x = touch & 0xffff, y = (touch >> 16) & 0x7fff;
        auto found =
            std::find_if(buttons.begin(), buttons.end(), [=](const Button &b) { return b.bounds.has(x, y); });
        if (found != buttons.end()) invoke(*found);
    } else if (escape) back();
    else if (select && focus >= 0 && focus < int(buttons.size())) invoke(buttons[focus]);
    else if (direction && !buttons.empty()) {
        const int size = buttons.size();
        focus = focus < 0 ? (direction > 0 ? 0 : size - 1) : (focus + direction + size) % size;
        dirty = true;
    }

    const uint32_t now = launcherMillis();
    if (countdown) {
        const uint32_t elapsed = now - bootStart;
        if (elapsed >= bootDuration) {
            countdown = false;
            enteringLegacy();
            launcherBootAppByLabel(autoApp.c_str());
            returningFromLegacy();
        } else {
            const int seconds = (bootDuration - elapsed + 999) / 1000;
            if (shownSeconds != seconds) {
                shownSeconds = seconds;
                const auto b = std::find_if(buttons.begin(), buttons.end(), [](const Button &button) {
                    return button.action == Action::Launch && apps[button.value].data.label == autoApp;
                });
                if (b != buttons.end()) {
                    buttonFace(b->bounds, launchText(apps[b->value]), true, false);
                    tft->display(false);
                }
            }
        }
    }
    if (now - lastPoll >= 250) {
        lastPoll = now;
        const bool kb = tab5BoardKeyboardPresent() || tab5UsbKeyboardPresent();
        const bool controller = tab5ControllerPresent();
        if (keyboard != kb || pad != controller) {
            keyboard = kb;
            pad = controller;
            dirty = true;
        }
    }
    if (!countdown && now - lastSdPoll >= 2500) {
        lastSdPoll = now;
        const bool wasMounted = sdcardMounted;
        if (wasMounted) {
            uint8_t sector[512];
            if (!SDM.readRAW(sector, 0)) {
                SDM.end();
                sdcardMounted = false;
                if (page != Page::Home) go(Page::Home);
            }
        } else setupSdCard();
        if (sdcardMounted != wasMounted) dirty = true;
    }
    if (dirty) {
        draw();
        dirty = false;
    }
    launcherDelayMs(10);
}
