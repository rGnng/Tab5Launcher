#pragma once

#ifdef TAB5_LAUNCHER
#include <Arduino.h>
#include <cstdint>

inline constexpr int tab5LauncherTextScale = 4;
inline constexpr const char *tab5AppDir = "/tab5app";

void tab5HomeBegin();
void tab5HomeLoop();
bool tab5HomeActive();
void tab5HomeTouch(uint16_t x, uint16_t y);
void tab5HomePauseBoot();
bool tab5HomeCountdownActive();
String tab5HomeDefaultApp();
void tab5HomeSetDefaultApp(const char *label);
bool tab5HomeRequestInstall(const String &filename);

void tab5NetStart();
void tab5NetSyncWifiFromSd();
bool tab5NetConnected();
String tab5NetIp();
String tab5NetStatusText();

void tab5SdLock();
void tab5SdUnlock();
bool tab5EnsureAppDir();
bool tab5ValidAppFilename(const String &name);

void tab5UsbStart();
void tab5UsbPoll();
bool tab5UsbKeyboardPresent();
bool tab5BoardKeyboardPresent();
#endif
