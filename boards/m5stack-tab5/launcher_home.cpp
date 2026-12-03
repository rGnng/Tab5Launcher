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
constexpr int textHeight = 8 * tab5LauncherTextScale, glyphWidth = 6 * tab5LauncherTextScale;
constexpr char settingsNamespace[] = "tab5ui";
constexpr char defaultKey[] = "default_app";

enum class Page { Home, Files, Review, Tools };
enum class Action {
    Tools,
    Sd,
    Back,
    File,
    Install,
    Auto,
    Remove,
    Launch,
    Previous,
    Next,
    DisableAuto,
    Partitions,
    UsbStorage,
    NetworkInstall,
    Settings,
    PowerOff
};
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
bool keyboard = false;
constexpr int appPageSize = 3;
constexpr int filePageSize = 4;

void label(const String &value, int x, int y, uint16_t color, int width = 0) {
    tft->setTextFont(1);
    tft->setTextSize(tab5LauncherTextScale);
    tft->setTextColor(color);
    String fitting = value;
    if (width > 0 && fitting.length() > static_cast<unsigned>(width / glyphWidth)) {
        const int length = width / glyphWidth;
        fitting = fitting.substring(0, std::max(0, length - 3)) + "...";
    }
    tft->drawString(fitting, x, y, 1);
}

String mib(uint32_t bytes) { return String(double(bytes) / 1048576.0, 2) + " MiB"; }

void box(Rect r, uint16_t fill, uint16_t edge = rule) {
    tft->fillRect(r.x, r.y, r.w, r.h, fill);
    tft->drawRect(r.x, r.y, r.w, r.h, edge);
}

void buttonFace(Rect r, const String &name, bool highlighted, bool selected, bool enabled = true) {
    const uint16_t fill = highlighted ? accent : panel;
    box(r, fill, selected ? text : rule);
    if (selected) tft->drawRect(r.x - 3, r.y - 3, r.w + 6, r.h + 6, text);
    tft->setTextFont(1);
    tft->setTextSize(tab5LauncherTextScale);
    tft->setTextColor(highlighted ? black : enabled ? text : gray(94));
    tft->drawCentreString(name, r.x + r.w / 2, r.y + (r.h - textHeight) / 2, 1);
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
        tft->drawRect(915, 32, 45, 29, accent);
        for (int y = 40; y <= 47; y += 7)
            for (int x = 921; x <= 950; x += 6) tft->fillRect(x, y, 4, 3, accent);
        tft->fillRect(928, 54, 19, 2, accent);
    }
    const auto color = sdcardMounted ? accent : off;
    tft->fillRect(982, 28, 21, 39, color);
    tft->fillTriangle(1003, 28, 1014, 39, 1003, 39, color);
    tft->fillRect(1003, 39, 11, 28, color);
    for (int x = 988; x < 1001; x += 5) tft->fillRect(x, 33, 2, 13, black);
    if (!sdcardMounted) label("?", 1026, 33, off);
}

String launchText(const App &app) {
    return countdown && autoApp == app.data.label ? "Launch " + String(shownSeconds) : "Launch >";
}

void header() {
    label("Tab5Launcher", left, 26, text);
    tft->drawFastHLine(0, 94, 1280, rule);
    drawStatus();
    if (page == Page::Tools) button({1068, 10, 148, 73}, "Back", Action::Back);
    else button({1068, 10, 148, 73}, "Tools", Action::Tools);
}

void drawStorage(int y) {
    box({left, y, right - left, 114}, panel);
    label("Internal flash", left + 20, y + 12, text);
    label(mib(flashBytes), right - 242, y + 12, muted, 224);
    constexpr int length = 1108;
    const int systemWidth = flashBytes ? (uint64_t(length) * systemBytes / flashBytes) : 0;
    const int occupied = flashBytes ? (uint64_t(length) * appBytes / flashBytes) : 0;
    tft->fillRect(left + 20, y + 56, length, 10, rule);
    tft->fillRect(left + 20, y + 56, systemWidth, 10, off);
    tft->fillRect(left + 20 + systemWidth, y + 56, occupied, 10, accent);
    const uint32_t free = flashBytes >= systemBytes + appBytes ? flashBytes - systemBytes - appBytes : 0;
    label("System " + mib(systemBytes), left + 20, y + 78, muted, 382);
    label("Apps " + mib(appBytes), left + 406, y + 78, muted, 344);
    label("Free " + mib(free), left + 758, y + 78, muted, 376);
}

void drawHome() {
    label("Installed apps", left, 144, text);
    button({907, 114, 309, 84}, "+ Install SD", Action::Sd, 0, false, sdcardMounted);
    const int start = appPage * appPageSize;
    const int end = std::min(start + appPageSize, int(apps.size()));
    for (int i = start; i < end; ++i) {
        const auto &app = apps[i];
        const int y = 214 + (i - start) * rowHeight;
        const bool active = app.data.label == autoApp;
        box({left, y, right - left, 98}, panel);
        label(app.data.name, 84, y + 15, text, 475);
        label("Slot " + String(app.slot) + "  " + mib(app.size), 86, y + 58, muted, 470);
        button({575, y + 8, 247, 82}, "Auto-boot", Action::Auto, i);
        tft->fillRect(583, y + 46, 6, 6, active ? accent : off);
        button({834, y + 8, 160, 82}, "Remove", Action::Remove, i);
        button({1006, y + 8, 200, 82}, launchText(app), Action::Launch, i, active);
    }
    if (apps.empty()) label("No apps installed", 84, 254, muted);
    if (apps.size() > appPageSize) {
        if (appPage > 0) button({left, 551, 153, 76}, "Prev", Action::Previous);
        if (end < int(apps.size())) button({right - 153, 551, 153, 76}, "Next", Action::Next);
    }
    if (end - start < appPageSize) drawStorage(226 + std::max(1, end - start) * rowHeight);
}

void drawFiles() {
    button({left, 110, 164, 74}, "< Back", Action::Back);
    label("Install from SD", left + 181, 126, text);
    label(directory, left, 200, muted, 1140);
    const int start = filePage * filePageSize;
    const int end = std::min(start + filePageSize, int(files.size()));
    for (int i = start; i < end; ++i) {
        const Rect r{left, 232 + (i - start) * 82, right - left, 74};
        const bool selected = focus == int(buttons.size());
        buttons.push_back({r, Action::File, i});
        box(r, panel, selected ? text : rule);
        label(files[i].label, r.x + 20, r.y + 22, text, r.w - 60);
        label(">", r.x + r.w - 43, r.y + 22, muted);
    }
    if (files.empty()) label("No firmware files in this folder", left, 246, muted, 1152);
    if (filePage > 0) button({left, 564, 153, 78}, "Prev", Action::Previous);
    if (end < int(files.size())) button({right - 153, 564, 153, 78}, "Next", Action::Next);
}

void drawReview() {
    button({left, 110, 164, 74}, "< Back", Action::Back);
    label("Review install", left + 181, 126, text);
    box({left, 213, right - left, 198}, panel);
    label(image.substring(image.lastIndexOf('/') + 1), left + 24, 238, text, 1090);
    auto file = SDM.open(image);
    label(file ? "File size " + mib(file.size()) : "SD file unavailable", left + 24, 310, muted);
    const bool available = bool(file);
    if (available) file.close();
    button({right - 245, 448, 245, 84}, "Install", Action::Install, 0, available, available);
}

void drawTools() {
    label("Tools", left, 132, text);
    button({left, 196, 566, 112}, "USB storage", Action::UsbStorage, 0, false, sdcardMounted);
    button({650, 196, 566, 112}, "Network install", Action::NetworkInstall);
    button({left, 324, 566, 112}, "Partitions", Action::Partitions);
    button({650, 324, 566, 112}, "Settings", Action::Settings);
    button({left, 452, 566, 112}, "Disable auto-boot", Action::DisableAuto, 0, false, !autoApp.isEmpty());
    button({650, 452, 566, 112}, "Power off", Action::PowerOff);
}

void draw() {
    buttons.clear();
    tft->fillScreen(black);
    header();
    if (page == Page::Home) drawHome();
    else if (page == Page::Files) drawFiles();
    else if (page == Page::Tools) drawTools();
    else drawReview();
    tft->drawFastHLine(0, 664, 1280, rule);
    label(
        countdown ? "Touch or press a key to cancel auto-boot" : "Touch or use arrows to navigate",
        left,
        682,
        muted
    );
    tft->display(false);
}

void readFiles() {
    const bool previousOnlyBins = onlyBins, previousNoDotFiles = noDotFiles;
    onlyBins = noDotFiles = true;
    readFs(directory, files);
    onlyBins = previousOnlyBins;
    noDotFiles = previousNoDotFiles;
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
    launcherInputLock();
    resetGlobals();
    returnToMenu = false;
    homeActive.store(false);
    touchEvent.store(0);
    launcherInputUnlock();
}

void returningFromLegacy() {
    launcherInputLock();
    resetGlobals();
    touchEvent.store(0);
    homeActive.store(true);
    launcherInputUnlock();
    dirty = true;
}

void runTool(void (*operation)()) {
    enteringLegacy();
    operation();
    refreshApps();
    go(Page::Tools);
    returningFromLegacy();
}

void invoke(Button pressed) {
    switch (pressed.action) {
        case Action::Tools:
            go(Page::Tools);
            launcherConsolePrintln("Tab5Launcher Tools opened");
            break;
        case Action::DisableAuto:
            if (lnvs::setString(settingsNamespace, defaultKey, "")) autoApp = "";
            else displayError("Could not save auto-boot");
            go(Page::Tools);
            break;
        case Action::Partitions: runTool([] { partList(); }); break;
        case Action::UsbStorage:
            runTool([] {
                if (setupSdCard()) MassStorage();
                else displayError("Insert SD card");
            });
            break;
        case Action::NetworkInstall: runTool([] { ota_function(); }); break;
        case Action::Settings: runTool(settings_menu); break;
        case Action::PowerOff: powerOff(); break;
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

void cancelCountdown(bool touch) {
    countdown = false;
    dirty = true;
    launcherConsolePrintln(
        touch ? "Tab5Launcher auto-boot canceled by touch" : "Tab5Launcher auto-boot canceled by key"
    );
}

} // namespace

bool tab5HomeActive() { return homeActive.load(); }

void tab5HomeTouch(uint16_t x, uint16_t y) { touchEvent.store(0x80000000u | (uint32_t(y) << 16) | x); }

void tab5HomeBegin() {
    if (dimmerSet == 20) dimmerSet = 0; // The old default was not a selectable timeout.
    wakeUpScreen();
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

    const bool canceling = countdown && (input || touch);
    if (canceling) cancelCountdown(touch != 0);
    if (touch) {
        const int x = touch & 0xffff, y = (touch >> 16) & 0x7fff;
        auto found =
            std::find_if(buttons.begin(), buttons.end(), [=](const Button &b) { return b.bounds.has(x, y); });
        if (found != buttons.end() && (!canceling || found->action == Action::Tools)) invoke(*found);
    } else if (!canceling && escape) back();
    else if (!canceling && select && focus >= 0 && focus < int(buttons.size())) invoke(buttons[focus]);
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
        if (keyboard != kb) {
            keyboard = kb;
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
                if (page == Page::Files || page == Page::Review) go(Page::Home);
            }
        } else setupSdCard();
        if (sdcardMounted != wasMounted) {
            focus = -1;
            dirty = true;
        }
    }
    if (dirty) {
        draw();
        dirty = false;
    }
    launcherDelayMs(10);
}
