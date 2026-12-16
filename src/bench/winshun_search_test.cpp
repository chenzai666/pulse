#include "../app/winshun_search.h"
#include "../common/settings_pages.h"

#include <objbase.h>
#include <cstdint>
#include <iostream>
#include <string_view>

namespace {

const HWND kOwner = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(1));
bool entry_exists = true;
bool execute_succeeds = true;
bool valid_parse = false;
bool valid_launch = false;
unsigned execute_calls = 0;
PIDLIST_ABSOLUTE fake_item = nullptr;

HRESULT WINAPI ParseStub(PCWSTR name, IBindCtx* context, PIDLIST_ABSOLUTE* item,
    SFGAOF attributes, SFGAOF* found_attributes) {
    valid_parse = name && std::wstring_view(name) == L"shell:AppsFolder\\LingCore.WinShun.Search" &&
        !context && !attributes && !found_attributes;
    *item = nullptr;
    fake_item = nullptr;
    if (!entry_exists) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    fake_item = static_cast<PIDLIST_ABSOLUTE>(CoTaskMemAlloc(sizeof(ITEMIDLIST_ABSOLUTE)));
    if (!fake_item) return E_OUTOFMEMORY;
    *item = fake_item;
    return S_OK;
}

BOOL WINAPI ExecuteStub(SHELLEXECUTEINFOW* launch) {
    ++execute_calls;
    valid_launch = launch->cbSize == sizeof(*launch) && launch->hwnd == kOwner &&
        launch->fMask == (SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC) &&
        launch->lpIDList == fake_item && launch->nShow == SW_SHOWNORMAL &&
        launch->lpVerb && std::wstring_view(launch->lpVerb) == L"open" &&
        !launch->lpFile && !launch->lpParameters && !launch->lpDirectory;
    return execute_succeeds ? TRUE : FALSE;
}

} // namespace

int main() {
    bool passed = true;
    auto check = [&](bool result, const char* description) {
        passed &= result;
        std::cout << (result ? "[PASS] " : "[FAIL] ") << description << '\n';
    };

    using namespace pulse::settings;
    check(!PageAvailable(1) && NormalizePage(1) == 0 && !PageAvailable(4),
        "index settings and duplicates are hidden and old links resolve to General");
    check(PageAvailable(0) && PageAvailable(2) && PageAvailable(3) && PageAvailable(5),
        "general, context menu, about and preview settings stay available");
    const bool opened = pulse::LaunchWinShunSearchForTest(kOwner, ParseStub, ExecuteStub);
    check(opened && valid_parse && valid_launch && execute_calls == 1,
        "opens exactly the registered search entry, without forwarding a query or path");

    entry_exists = false;
    check(!pulse::LaunchWinShunSearchForTest(kOwner, ParseStub, ExecuteStub) && execute_calls == 1,
        "missing search entry returns false without a Shell launch");

    entry_exists = true;
    execute_succeeds = false;
    check(!pulse::LaunchWinShunSearchForTest(kOwner, ParseStub, ExecuteStub) && execute_calls == 2,
        "failed Shell handoff returns false without retries");
    return passed ? 0 : 1;
}
