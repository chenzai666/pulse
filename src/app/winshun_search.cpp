#include "winshun_search.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <memory>

namespace pulse {
namespace {

constexpr wchar_t kWinShunSearchStartEntry[] = L"shell:AppsFolder\\LingCore.WinShun.Search";

struct ShellApartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~ShellApartment() {
        if (SUCCEEDED(result)) CoUninitialize();
    }
};

bool OpenSearchStartEntry(HWND owner, decltype(&SHParseDisplayName) parse,
    decltype(&ShellExecuteExW) execute) {
    ShellApartment apartment;
    if (FAILED(apartment.result)) return false;

    // Resolve the registered search shortcut so Windows supplies its own launch arguments.
    PIDLIST_ABSOLUTE parsed = nullptr;
    const auto result = parse(kWinShunSearchStartEntry, nullptr, &parsed, 0, nullptr);
    const std::unique_ptr<ITEMIDLIST_ABSOLUTE, decltype(&CoTaskMemFree)> item(parsed, CoTaskMemFree);
    if (FAILED(result) || !item) return false;

    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    launch.hwnd = owner;
    launch.lpVerb = L"open";
    launch.lpIDList = item.get();
    launch.nShow = SW_SHOWNORMAL;
    return execute(&launch) != FALSE;
}

} // namespace

bool LaunchWinShunSearch(HWND owner) {
    return OpenSearchStartEntry(owner, SHParseDisplayName, ShellExecuteExW);
}

#ifdef PULSE_WINSHUN_SEARCH_TEST
bool LaunchWinShunSearchForTest(HWND owner, decltype(&SHParseDisplayName) parse,
    decltype(&ShellExecuteExW) execute) {
    return OpenSearchStartEntry(owner, parse, execute);
}
#endif

} // namespace pulse
