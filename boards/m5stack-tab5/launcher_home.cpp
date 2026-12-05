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
constexpr uint16_t black = gray(0), panel = gray(24), panelHi = gray(48), text = gray(242);
constexpr uint16_t muted = gray(168), accent = gray(224), off = gray(115), barBg = gray(44);
constexpr int left = 12, right = 1268, contentW = right - left;
constexpr int textHeight = 8 * tab5LauncherTextScale, glyphWidth = 6 * tab5LauncherTextScale;
constexpr char settingsNamespace[] = "tab5ui";
constexpr char defaultKey[] = "default_app";
constexpr int defaultCountdownSeconds = 5;

enum class Page { Home, Files, Review, Tools };
enum class Action {
    Tools,
    Sd,
    Back,
    File,
    Install,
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
struct SdFileEntry {
    String name;
    size_t size;
};

std::atomic<bool> homeActive{false};
std::atomic<bool> countdownFlag{false};
std::atomic<bool> pauseRequested{false};
std::atomic<uint32_t> touchEvent{0};

Page page = Page::Home;
std::vector<App> apps;
std::vector<Button> buttons;
std::vector<SdFileEntry> files;
String autoApp, image, lastNetText, pendingInstallPath;
uint32_t bootStart = 0, bootDuration = defaultCountdownSeconds * 1000;
uint32_t lastPoll = 0, lastSdPoll = 0;
uint32_t systemBytes = 0, appBytes = 0, flashBytes = 0;
int shownSeconds = defaultCountdownSeconds, appPage = 0, filePage = 0, focus = -1;
bool countdown = false, dirty = true;
bool keyboard = false;

constexpr int appPageSize = 5;
constexpr int filePageSize = 7;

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

String mib(uint32_t bytes) { return String(double(bytes) / 1048576.0, 2) + "M"; }

void surface(Rect r, uint16_t fill) { tft->fillRect(r.x, r.y, r.w, r.h, fill); }

void buttonFace(Rect r, const String &name, bool highlighted, bool selected, bool enabled = true) {
    const uint16_t fill = highlighted ? accent : selected ? panelHi : panel;
    surface(r, fill);
    if (selected && highlighted) tft->fillRect(r.x, r.y + r.h - 6, r.w, 6, black);
    else if (selected) tft->fillRect(r.x, r.y + r.h - 6, r.w, 6, accent);
    tft->setTextFont(1);
    tft->setTextSize(tab5LauncherTextScale);
    tft->setTextColor(highlighted ? black : enabled ? text : off);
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

String launchText(const App &app) {
    return countdown && autoApp == app.data.label ? "Launch " + String(shownSeconds) : "Launch >";
}

void drawHeader() {
    const String netText = tab5NetStatusText();
    lastNetText = netText;

    if (page == Page::Home) {
        label("Tab5Launcher", left, 22, text);
        label(netText, 332, 22, tab5NetConnected() ? accent : muted, 360);
        if (keyboard) label("KB", 706, 22, accent);
        label(sdcardMounted ? "SD" : "!SD", 772, 22, sdcardMounted ? accent : off);
        button({868, 8, 192, 60}, "+ SD", Action::Sd, 0, false, sdcardMounted);
        button({1072, 8, 196, 60}, "Tools", Action::Tools);
    } else if (page == Page::Files) {
        button({left, 8, 184, 60}, "< Back", Action::Back);
        label(tab5AppDir, 212, 22, text, 260);
        label(netText, 484, 22, tab5NetConnected() ? accent : muted, 560);
        button({1072, 8, 196, 60}, "Tools", Action::Tools);
    } else if (page == Page::Review) {
        button({left, 8, 184, 60}, "< Back", Action::Back);
        label("Install", 212, 22, text);
        label(netText, 484, 22, tab5NetConnected() ? accent : muted, 560);
        button({1072, 8, 196, 60}, "Tools", Action::Tools);
    } else {
        button({left, 8, 184, 60}, "< Back", Action::Back);
        label("Tools", 212, 22, text);
        label(netText, 484, 22, tab5NetConnected() ? accent : muted, 780);
    }
}

void drawStorage(int x, int y, int w) {
    surface({x, y, w, 92}, panel);
    const int barX = x + 16;
    const int barW = w - 32;
    const int systemWidth = flashBytes ? (uint64_t(barW) * systemBytes / flashBytes) : 0;
    const int occupied = flashBytes ? (uint64_t(barW) * appBytes / flashBytes) : 0;
    tft->fillRect(barX, y + 16, barW, 14, barBg);
    tft->fillRect(barX, y + 16, systemWidth, 14, off);
    tft->fillRect(barX + systemWidth, y + 16, occupied, 14, accent);
    const uint32_t free = flashBytes >= systemBytes + appBytes ? flashBytes - systemBytes - appBytes : 0;
    const String info = "Sys " + mib(systemBytes) + "  App " + mib(appBytes) + "  Free " + mib(free);
    label(info, barX, y + 46, muted, barW);
}

void drawHome() {
    const int start = appPage * appPageSize;
    const int end = std::min(start + appPageSize, int(apps.size()));
    for (int i = start; i < end; ++i) {
        const auto &app = apps[i];
        const int y = 78 + (i - start) * 108;
        const bool active = app.data.label == autoApp;
        surface({left, y, contentW, 98}, panel);
        label(app.data.name, left + 18, y + 14, text, 740);
        String meta = "Slot " + String(app.slot) + "  " + mib(app.size);
        if (active) meta += "  Default";
        label(meta, left + 18, y + 56, muted, 740);
        button({788, y + 8, 184, 82}, "Remove", Action::Remove, i);
        button({984, y + 8, 272, 82}, launchText(app), Action::Launch, i, active);
    }
    if (apps.empty()) label("No apps installed", left + 18, 120, muted);

    if (apps.size() > appPageSize) {
        if (appPage > 0) button({left, 620, 160, 92}, "Prev", Action::Previous);
        drawStorage(184, 620, 912);
        if (end < int(apps.size())) button({right - 160, 620, 160, 92}, "Next", Action::Next);
    } else {
        drawStorage(left, 620, contentW);
    }
}

void drawFiles() {
    const int start = filePage * filePageSize;
    const int end = std::min(start + filePageSize, int(files.size()));
    for (int i = start; i < end; ++i) {
        const Rect r{left, 78 + (i - start) * 80, contentW, 72};
        const bool selected = focus == int(buttons.size());
        buttons.push_back({r, Action::File, i});
        surface(r, selected ? panelHi : panel);
        if (selected) tft->fillRect(r.x, r.y + r.h - 6, r.w, 6, accent);
        label(files[i].name, r.x + 18, r.y + 20, text, 940);
        label(mib(files[i].size), r.x + 972, r.y + 20, muted, 230);
        label(">", r.x + r.w - 38, r.y + 20, muted);
    }
    if (files.empty()) label("No .bin files in /tab5app", left + 18, 110, muted, contentW - 36);
    if (filePage > 0) button({left, 642, 180, 68}, "Prev", Action::Previous);
    if (end < int(files.size())) button({right - 180, 642, 180, 68}, "Next", Action::Next);
}

void drawReview() {
    surface({left, 84, contentW, 232}, panel);
    label(image.substring(image.lastIndexOf('/') + 1), left + 24, 110, text, contentW - 48);
    label(image, left + 24, 174, muted, contentW - 48);
    tab5SdLock();
    auto file = SDM.open(image);
    const bool available = bool(file);
    const size_t sz = available ? file.size() : 0;
    if (available) file.close();
    tab5SdUnlock();
    label(available ? "Size " + mib(sz) : "SD file unavailable", left + 24, 238, muted);
    button({right - 280, 336, 280, 96}, "Install", Action::Install, 0, available, available);
}

void drawTools() {
    constexpr int colW = 622;
    constexpr int col2 = left + colW + 12;
    constexpr int rowH = 196;
    button({left, 84, colW, rowH}, "USB storage", Action::UsbStorage, 0, false, sdcardMounted);
    button({col2, 84, colW, rowH}, "Network install", Action::NetworkInstall);
    button({left, 292, colW, rowH}, "Partitions", Action::Partitions);
    button({col2, 292, colW, rowH}, "Settings", Action::Settings);
    button({left, 500, colW, rowH}, "Disable auto-boot", Action::DisableAuto, 0, false, !autoApp.isEmpty());
    button({col2, 500, colW, rowH}, "Power off", Action::PowerOff);
}

void draw() {
    buttons.clear();
    tft->fillScreen(black);
    drawHeader();
    if (page == Page::Home) drawHome();
    else if (page == Page::Files) drawFiles();
    else if (page == Page::Tools) drawTools();
    else drawReview();
    tft->display(false);
}

void readFiles() {
    files.clear();
    if (sdcardMounted) {
        tab5SdLock();
        if (tab5EnsureAppDir()) {
            File dir = SDM.open(tab5AppDir);
            if (dir && dir.isDirectory()) {
                File f = dir.openNextFile();
                while (f) {
                    if (!f.isDirectory()) {
                        String name = String(f.name());
                        const int slash = name.lastIndexOf('/');
                        if (slash >= 0) name = name.substring(slash + 1);
                        String lower = name;
                        lower.toLowerCase();
                        if (!name.isEmpty() && !name.startsWith(".") && lower.endsWith(".bin")) {
                            files.push_back({name, static_cast<size_t>(f.size())});
                        }
                    }
                    f.close();
                    f = dir.openNextFile();
                }
                dir.close();
            }
        }
        tab5SdUnlock();
    }
    std::sort(files.begin(), files.end(), [](const SdFileEntry &a, const SdFileEntry &b) {
        return a.name.compareTo(b.name) < 0;
    });
    filePage = 0;
}

void go(Page destination) {
    page = destination;
    focus = -1;
    dirty = true;
}

void back() {
    if (page == Page::Review) return go(Page::Files);
    go(Page::Home);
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

void setCountdownState(bool active) {
    countdown = active;
    countdownFlag.store(active);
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
        case Action::File:
            image = String(tab5AppDir) + "/" + files[pressed.value].name;
            go(Page::Review);
            break;
        case Action::Install:
            enteringLegacy();
            tab5SdLock();
            updateFromSD(image);
            tab5SdUnlock();
            refreshApps();
            returningFromLegacy();
            break;
        case Action::Remove:
        case Action::Launch: {
            const String appLabel = apps[pressed.value].data.label;
            enteringLegacy();
            if (pressed.action == Action::Remove) {
                launcherDeleteAppByLabel(appLabel.c_str());
                if (autoApp == appLabel) {
                    lnvs::setString(settingsNamespace, defaultKey, "");
                    autoApp = "";
                }
            } else {
                tab5HomeSetDefaultApp(appLabel.c_str());
                launcherBootAppByLabel(appLabel.c_str());
            }
            refreshApps();
            returningFromLegacy();
            break;
        }
    }
}

void cancelCountdown(const char *reason) {
    if (!countdown) return;
    setCountdownState(false);
    dirty = true;
    launcherConsolePrintf("Tab5Launcher auto-boot canceled (%s)\n", reason);
}

} // namespace

bool tab5HomeActive() { return homeActive.load(); }

void tab5HomeTouch(uint16_t x, uint16_t y) { touchEvent.store(0x80000000u | (uint32_t(y) << 16) | x); }

void tab5HomePauseBoot() { pauseRequested.store(true); }

bool tab5HomeCountdownActive() { return countdownFlag.load(); }

String tab5HomeDefaultApp() { return lnvs::getString(settingsNamespace, defaultKey, 15); }

void tab5HomeSetDefaultApp(const char *label) {
    if (!label) return;
    if (lnvs::setString(settingsNamespace, defaultKey, label)) { autoApp = String(label); }
}

bool tab5HomeRequestInstall(const String &filename) {
    if (!tab5ValidAppFilename(filename)) return false;
    tab5HomePauseBoot();
    launcherInputLock();
    pendingInstallPath = String(tab5AppDir) + "/" + filename;
    launcherInputUnlock();
    return true;
}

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
    setCountdownState(active != apps.end());
    shownSeconds = defaultCountdownSeconds;
    bootDuration = defaultCountdownSeconds * 1000;
    if (countdown) {
        appPage = std::distance(apps.begin(), active) / appPageSize;
        launcherConsolePrintf("Tab5Launcher auto-boot in %d seconds: %s\n", shownSeconds, autoApp.c_str());
    }
    tab5NetStart();
    homeActive.store(true);
    draw();
    dirty = false;
    bootStart = launcherMillis();
    launcherConsolePrintln("Tab5Launcher home ready (1280x720)");
}

void tab5HomeLoop() {
    if (pauseRequested.exchange(false)) cancelCountdown("serial/http");

    String installNow;
    launcherInputLock();
    if (!pendingInstallPath.isEmpty()) {
        installNow = pendingInstallPath;
        pendingInstallPath = "";
    }
    launcherInputUnlock();
    if (!installNow.isEmpty()) {
        cancelCountdown("install");
        enteringLegacy();
        tab5SdLock();
        updateFromSD(installNow);
        tab5SdUnlock();
        refreshApps();
        returningFromLegacy();
        return;
    }

    launcherInputLock();
    const bool input = AnyKeyPress || SelPress || EscPress || NextPress || PrevPress || UpPress || DownPress;
    const bool select = SelPress, escape = EscPress;
    const int direction = (NextPress || DownPress) - (PrevPress || UpPress);
    if (input) resetGlobals();
    launcherInputUnlock();
    const uint32_t touch = touchEvent.exchange(0);

    const bool canceling = countdown && (input || touch);
    if (canceling) cancelCountdown(touch ? "touch" : "key");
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
            setCountdownState(false);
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
        const String netText = tab5NetStatusText();
        if (netText != lastNetText) dirty = true;
    }
    if (!countdown && now - lastSdPoll >= 2500) {
        lastSdPoll = now;
        const bool wasMounted = sdcardMounted;
        tab5SdLock();
        if (wasMounted) {
            uint8_t sector[512];
            if (!SDM.readRAW(sector, 0)) {
                SDM.end();
                sdcardMounted = false;
                if (page == Page::Files || page == Page::Review) go(Page::Home);
            }
        } else setupSdCard();
        tab5SdUnlock();
        if (sdcardMounted != wasMounted) {
            if (sdcardMounted) tab5NetSyncWifiFromSd();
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
