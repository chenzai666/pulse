#pragma once

#include <windows.h>

#ifdef PULSE_WINSHUN_SEARCH_TEST
#include <shellapi.h>
#include <shlobj.h>
#endif

namespace pulse {

// Run on a worker thread. Pass nullptr when the initiating window can close
// during the Shell handoff. False allows the caller to select a fallback.
bool LaunchWinShunSearch(HWND owner);

#ifdef PULSE_WINSHUN_SEARCH_TEST
bool LaunchWinShunSearchForTest(HWND owner, decltype(&SHParseDisplayName) parse,
    decltype(&ShellExecuteExW) execute);
#endif

} // namespace pulse
