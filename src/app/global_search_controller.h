#pragma once
#include <windows.h>
namespace pulse {
struct AppState;
void ApplyGlobalSearchSettings(AppState& s);
void OpenWinShunSearch(AppState& s);
void ToggleGlobalSearch(AppState& s);
void ShutdownGlobalSearch(AppState& s);
bool HandleGlobalSearchHotkeyCapture(AppState& s, unsigned key);
}
