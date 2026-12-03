#pragma once

#ifdef TAB5_LAUNCHER
#include <cstdint>

inline constexpr int tab5LauncherTextScale = 4;

void tab5HomeBegin();
void tab5HomeLoop();
bool tab5HomeActive();
void tab5HomeTouch(bool pressed, uint16_t x, uint16_t y);
void tab5UsbStart();
void tab5UsbPoll();
bool tab5UsbKeyboardPresent();
bool tab5BoardKeyboardPresent();
#endif
