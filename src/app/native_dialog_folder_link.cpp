#include "native_dialog_folder_link.h"
#include "native_dialog_folder_link_policy.h"
#include "folder_source.h"

// WIN32_LEAN_AND_MEAN omits COM declarations from windows.h. Include COM
// explicitly before the generated UI Automation interface declarations.
#include <objbase.h>
#include <oleacc.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include <atomic>
#include <algorithm>
#include <climits>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace pulse::app {
using Microsoft::WRL::ComPtr;
using folder_link::WindowIdentity;

namespace {
std::atomic<NativeFolderLinkTrace> folder_link_trace{nullptr};
}
void SetNativeFolderLinkTrace(NativeFolderLinkTrace callback) noexcept {
    folder_link_trace.store(callback, std::memory_order_release);
}

// Shared with the owning parent process. The helper publishes immutable
// identity and text before publishing a stage with an interlocked operation.
// The parent consumes it only after the helper process is signaled.
struct RecoveryRecord {
    volatile LONG64 deadline = 0;
    volatile LONG stage = 0;
    volatile LONG cleanup_claim = 0;
    DWORD supervisor_pid = 0;
    uint64_t supervisor_created = 0;
    DWORD pid = 0, thread = 0, input_tick = 0;
    uint64_t created = 0;
    uintptr_t dialog = 0, band = 0, toolbar = 0, edit = 0, original_focus = 0;
    wchar_t original_text[32768]{};
    wchar_t attempted_text[32768]{};
};

struct NativeDialogFolderLink::Shared {
    std::atomic<bool> stopping{false};
    std::atomic<DWORD> thread_id{0};
    DWORD owner_pid = 0;
    HANDLE owner = nullptr;
    HANDLE stop_event = nullptr;
    HANDLE supervisor = nullptr;
    volatile LONG64* deadline = nullptr;
    RecoveryRecord* recovery = nullptr;
    std::wstring marker;
    HWND marked_window = nullptr;
#ifdef PULSE_WITH_SELFTEST
    bool test_allow_nonforeground = false;
    bool test_issued = false;
#endif
};

namespace {
constexpr DWORD kMessageTimeoutMs = 200;
constexpr int kAddressId = 41477;
constexpr int kToolbarId = 1001;
// The SDK hides PROC_THREAD_ATTRIBUTE_JOB_LIST when _WIN32_WINNT is below
// Windows 10. Its documented value is attribute 13 with the input flag; use
// the same encoding so CreateProcess assigns the job atomically. On older
// Windows UpdateProcThreadAttribute fails and the helper remains disabled.
#ifdef PROC_THREAD_ATTRIBUTE_JOB_LIST
constexpr DWORD_PTR kJobListAttribute = PROC_THREAD_ATTRIBUTE_JOB_LIST;
#else
constexpr DWORD_PTR kJobListAttribute = ProcThreadAttributeValue(13, FALSE, TRUE, FALSE);
#endif

// Fixed event names and numeric OS status only: never emit user paths or file
// names. DebugView/ETW consumers can observe early child startup failures.
void TraceFolderLink(const wchar_t* event, DWORD status = 0) {
    wchar_t line[256]{};
    swprintf_s(line, L"Pulse.NativeFolderLink event=%s pid=%lu status=%lu\n",
               event, GetCurrentProcessId(), status);
    OutputDebugStringW(line);
    if (const auto callback = folder_link_trace.load(std::memory_order_acquire)) {
        char name[128]{};
        size_t length = 0;
        for (; event[length] && length + 1 < ARRAYSIZE(name); ++length) {
            const wchar_t value = event[length];
            if (value > 127) return; // Only fixed ASCII event tokens may reach the sink.
            name[length] = static_cast<char>(value);
        }
        if (!event[length]) callback(name, status);
    }
}

bool ClassIs(HWND window, const wchar_t* expected) {
    wchar_t name[96]{};
    return window && GetClassNameW(window, name, ARRAYSIZE(name)) && wcscmp(name, expected) == 0;
}

bool Identity(HWND window, WindowIdentity& identity) {
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(window, &pid);
    if (!tid || !pid || GetAncestor(window, GA_ROOT) != window) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!process) return false;
    FILETIME created{}, ended{}, kernel{}, user{};
    const bool ok = GetProcessTimes(process, &created, &ended, &kernel, &user) &&
        WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    DWORD check_pid = 0;
    if (!ok || GetWindowThreadProcessId(window, &check_pid) != tid || check_pid != pid ||
        GetAncestor(window, GA_ROOT) != window) return false;
    identity = {reinterpret_cast<uintptr_t>(window), pid, tid,
        (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime};
    return identity.valid();
}

bool SameIdentity(const WindowIdentity& expected) {
    WindowIdentity actual{};
    return expected.valid() && Identity(reinterpret_cast<HWND>(expected.window), actual) && actual == expected;
}

// Restrict messages to the same logged-in user and the same integrity level.
// Access-denied, protected processes and higher/lower integrity all fail shut.
bool TokenIdentity(HANDLE process, std::vector<BYTE>& sid, DWORD& integrity) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> user(size);
    bool ok = size && GetTokenInformation(token, TokenUser, user.data(), size, &size);
    if (ok) {
        const auto* entry = reinterpret_cast<const TOKEN_USER*>(user.data());
        const DWORD sid_size = GetLengthSid(entry->User.Sid);
        sid.resize(sid_size);
        ok = sid_size && CopySid(sid_size, sid.data(), entry->User.Sid);
    }
    size = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
    std::vector<BYTE> level(size);
    if (ok) ok = size && GetTokenInformation(token, TokenIntegrityLevel, level.data(), size, &size);
    if (ok) {
        const auto* entry = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(level.data());
        const BYTE count = *GetSidSubAuthorityCount(entry->Label.Sid);
        ok = count != 0;
        if (ok) integrity = *GetSidSubAuthority(entry->Label.Sid, count - 1);
    }
    CloseHandle(token);
    return ok;
}

bool SameSecurity(DWORD target_pid) {
    HANDLE target = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target_pid);
    if (!target) return false;
    std::vector<BYTE> ours, theirs;
    DWORD our_level = 0, their_level = 0, own_session = 0, target_session = 0;
    const bool ok = ProcessIdToSessionId(GetCurrentProcessId(), &own_session) &&
        ProcessIdToSessionId(target_pid, &target_session) && own_session == target_session &&
        TokenIdentity(GetCurrentProcess(), ours, our_level) && TokenIdentity(target, theirs, their_level) &&
        our_level == their_level && !ours.empty() && !theirs.empty() && EqualSid(ours.data(), theirs.data());
    CloseHandle(target);
    return ok;
}

bool ReadControl(HWND control, std::wstring& value) {
    wchar_t text[32768]{};
    DWORD_PTR copied = 0;
    if (!SendMessageTimeoutW(control, WM_GETTEXT, ARRAYSIZE(text), reinterpret_cast<LPARAM>(text),
            SMTO_ABORTIFHUNG | SMTO_BLOCK, kMessageTimeoutMs, &copied) || copied >= ARRAYSIZE(text) - 1)
        return false;
    value.assign(text, static_cast<size_t>(copied));
    return true;
}

bool PulseFolder(HWND window, DWORD owner_pid, WindowIdentity& identity, std::wstring& folder) {
    if (!ClassIs(window, L"PulseCustomMainWindow") || !Identity(window, identity) ||
        identity.process != owner_pid || !GetPropW(window, kFolderSourceMarker)) return false;
    HWND control = GetDlgItem(window, kFolderSourceControl);
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(control, &pid);
    if (!control || GetParent(control) != window || !ClassIs(control, L"Edit") ||
        pid != identity.process || tid != identity.thread ||
        !(GetWindowLongPtrW(control, GWL_STYLE) & ES_READONLY) || !ReadControl(control, folder) ||
        !IsFolderSourcePath(folder) || !SameIdentity(identity) || !GetPropW(window, kFolderSourceMarker) ||
        GetDlgItem(window, kFolderSourceControl) != control) return false;
    return true;
}

bool DialogIdentity(HWND window, WindowIdentity& identity) {
    // A real foreground event can precede visibility and enabled state during
    // dialog creation. Observe its identity now; Current() gates all mutation.
    return ClassIs(window, L"#32770") &&
        Identity(window, identity) && identity.process != GetCurrentProcessId() && SameSecurity(identity.process);
}

struct Controls { HWND dialog = nullptr; HWND band = nullptr; HWND toolbar = nullptr; HWND edit = nullptr;
                  int bands = 0, toolbars = 0, edits = 0, shell_views = 0; };
BOOL CALLBACK FindControls(HWND window, LPARAM param) {
    auto& found = *reinterpret_cast<Controls*>(param);
    if (ClassIs(window, L"DUIViewWndClassName") && IsWindowVisible(window)) ++found.shell_views;
    if (ClassIs(window, L"Address Band Root") && GetDlgCtrlID(window) == kAddressId && IsWindowVisible(window)) {
        ++found.bands; found.band = window;
    }
    return TRUE;
}
BOOL CALLBACK FindInBand(HWND window, LPARAM param) {
    auto& found = *reinterpret_cast<Controls*>(param);
    if (ClassIs(window, L"ToolbarWindow32") && GetDlgCtrlID(window) == kToolbarId && IsWindowVisible(window)) {
        ++found.toolbars; found.toolbar = window;
    }
    if (ClassIs(window, L"Edit") && GetDlgCtrlID(window) == kAddressId && IsWindowVisible(window)) {
        bool combo = false;
        for (HWND p = GetParent(window); p && p != found.band; p = GetParent(p))
            if (ClassIs(p, L"ComboBoxEx32")) combo = true;
        if (combo) { ++found.edits; found.edit = window; }
    }
    return TRUE;
}

bool FindBand(HWND dialog, Controls& found, bool require_toolbar = true) {
    found = {}; found.dialog = dialog;
    EnumChildWindows(dialog, FindControls, reinterpret_cast<LPARAM>(&found));
    if (found.bands != 1 || found.shell_views != 1 || !IsChild(dialog, found.band)) return false;
    EnumChildWindows(found.band, FindInBand, reinterpret_cast<LPARAM>(&found));
    return !require_toolbar || (found.toolbars == 1 && IsChild(found.band, found.toolbar));
}

bool SameThread(HWND child, const WindowIdentity& dialog) {
    DWORD pid = 0;
    return GetWindowThreadProcessId(child, &pid) == dialog.thread && pid == dialog.process;
}

struct FilenameControl {
    HWND dialog = nullptr, edit = nullptr;
    int count = 0;
};
BOOL CALLBACK FindFilenameControl(HWND window, LPARAM param) {
    if (!ClassIs(window, L"Edit") || !IsWindowVisible(window)) return TRUE;
    const int id = GetDlgCtrlID(window);
    if (id != 1001 && id != 1152) return TRUE;
    auto& found = *reinterpret_cast<FilenameControl*>(param);
    bool combo = false;
    for (HWND parent = GetParent(window); parent && parent != found.dialog; parent = GetParent(parent)) {
        if (ClassIs(parent, L"Address Band Root")) return TRUE;
        if (ClassIs(parent, L"ComboBox") || ClassIs(parent, L"ComboBoxEx32")) combo = true;
    }
    if (id == 1152 || combo) { ++found.count; found.edit = window; }
    return TRUE;
}
folder_link::FilenameProbeStatus ProbeFilename(const WindowIdentity& dialog, HWND& edit, std::wstring& text) {
    using folder_link::FilenameProbeStatus;
    HWND window = reinterpret_cast<HWND>(dialog.window);
    FilenameControl found{window};
    EnumChildWindows(window, FindFilenameControl, reinterpret_cast<LPARAM>(&found));
    if (!found.count) return FilenameProbeStatus::Missing;
    if (found.count != 1) return FilenameProbeStatus::Ambiguous;
    if (!IsChild(window, found.edit) || !SameThread(found.edit, dialog) || !SameIdentity(dialog))
        return FilenameProbeStatus::WrongIdentity;
    if (!IsWindowEnabled(found.edit)) return FilenameProbeStatus::Disabled;
    if (!ReadControl(found.edit, text)) return FilenameProbeStatus::ReadFailed;
    if (!SameIdentity(dialog)) return FilenameProbeStatus::WrongIdentity;
    edit = found.edit;
    return FilenameProbeStatus::Ready;
}
bool ReadFilename(const WindowIdentity& dialog, HWND& edit, std::wstring& text) {
    return ProbeFilename(dialog, edit, text) == folder_link::FilenameProbeStatus::Ready;
}
bool IsUnsettledDialogFocus(HWND window, const WindowIdentity& dialog, HWND focus) {
    if (!focus) return true; // Shell may restore focus after the foreground event.
    if (focus == window && SameThread(focus, dialog)) return true;
    if (IsChild(window, focus) && SameThread(focus, dialog) && !IsWindowVisible(focus)) return true;
    HWND owner = GetWindow(window, GW_OWNER);
    return owner && !IsWindowEnabled(owner) && SameThread(focus, dialog) &&
        (focus == owner || IsChild(owner, focus));
}

bool SafePendingFocus(const WindowIdentity& dialog, const GUITHREADINFO& info, DWORD* reason = nullptr) {
    const auto reject = [reason](DWORD value) { if (reason) *reason = value; return false; };
    if (info.hwndCapture) return reject(1);
    if (info.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) return reject(2);
    HWND window = reinterpret_cast<HWND>(dialog.window);
    if (IsUnsettledDialogFocus(window, dialog, info.hwndFocus)) return true;
    if (!IsChild(window, info.hwndFocus) || !SameThread(info.hwndFocus, dialog)) return reject(3);
    for (HWND control = info.hwndFocus; control && control != window; control = GetParent(control))
        if (ClassIs(control, L"Address Band Root")) return reject(4);
    return true;
}

bool IdleSince(DWORD tick) {
    LASTINPUTINFO input{sizeof(input), 0};
    return GetLastInputInfo(&input) && input.dwTime == tick;
}

void PrimeInteractiveKeyState() {
    for (const int vk : {0x01, 0x02, 0x04, 0x05, 0x06}) (void)GetAsyncKeyState(vk);
    for (int vk = 0x08; vk <= 0xFE; ++vk) (void)GetAsyncKeyState(vk);
}

bool PollInteractiveKeyEvent() {
    bool active = false;
    for (const int vk : {0x01, 0x02, 0x04, 0x05, 0x06}) {
        if ((GetAsyncKeyState(vk) & 0x8001) != 0) active = true;
    }
    for (int vk = 0x08; vk <= 0xFE; ++vk) {
        if ((GetAsyncKeyState(vk) & 0x8001) != 0) active = true;
    }
    return active;
}

bool ObserveEffectiveInput(folder_link::PointerMoveFilter& filter, DWORD& effective_tick, DWORD& raw_tick) {
    LASTINPUTINFO input{sizeof(input), 0};
    if (!GetLastInputInfo(&input)) return false;
    POINT cursor{};
    const bool cursor_ok = GetCursorPos(&cursor) != FALSE;
    const bool interactive_key = PollInteractiveKeyEvent();
    raw_tick = input.dwTime;
    effective_tick = filter.Observe(input.dwTime, cursor_ok,
        static_cast<int32_t>(cursor.x), static_cast<int32_t>(cursor.y), interactive_key);
    return true;
}

bool FocusIs(DWORD thread, HWND control) {
    GUITHREADINFO info{sizeof(info)};
    return GetGUIThreadInfo(thread, &info) && info.hwndFocus == control;
}

bool Current(const WindowIdentity& dialog, const std::shared_ptr<NativeDialogFolderLink::Shared>& shared,
             DWORD input_tick, folder_link::PointerMoveFilter* input_filter = nullptr,
             DWORD* reject_reason = nullptr) {
    const auto fail = [reject_reason](DWORD reason) {
        if (reject_reason) *reject_reason = reason;
        return false;
    };
    HWND window = reinterpret_cast<HWND>(dialog.window);
    if (shared->stopping ||
        (shared->stop_event && WaitForSingleObject(shared->stop_event, 0) != WAIT_TIMEOUT) ||
        (shared->owner && WaitForSingleObject(shared->owner, 0) != WAIT_TIMEOUT) ||
        (shared->supervisor && WaitForSingleObject(shared->supervisor, 0) != WAIT_TIMEOUT))
        return fail(1);
    if (!IsWindowVisible(window) || !IsWindowEnabled(window)) return fail(2);
    if (!ClassIs(window, L"#32770") || !SameIdentity(dialog) || !SameSecurity(dialog.process)) return fail(3);
    if (!shared->marker.empty() && (shared->marked_window != window ||
        GetPropW(window, shared->marker.c_str()) != reinterpret_cast<HANDLE>(1)))
        return fail(4);
#ifdef PULSE_WITH_SELFTEST
    if (shared->test_allow_nonforeground) return true;
#endif
    if (GetForegroundWindow() != window) return fail(5);
    if (input_filter) {
        DWORD effective = 0, raw = 0;
        if (!ObserveEffectiveInput(*input_filter, effective, raw) || effective != input_tick) return fail(6);
        return true;
    }
    return IdleSince(input_tick) ? true : fail(6);
}

bool UiaBlankPoint(IUIAutomation* automation, HWND toolbar, POINT& point) {
    ComPtr<IUIAutomationElement> element;
    if (!automation || FAILED(automation->ElementFromHandle(toolbar, &element)) || !element) return false;
    RECT bounds{};
    CONTROLTYPEID type = 0;
    UIA_HWND handle = 0;
    int pid = 0;
    if (FAILED(element->get_CurrentBoundingRectangle(&bounds)) ||
        FAILED(element->get_CurrentControlType(&type)) || type != UIA_ToolBarControlTypeId ||
        FAILED(element->get_CurrentNativeWindowHandle(&handle)) ||
        reinterpret_cast<HWND>(handle) != toolbar ||
        FAILED(element->get_CurrentProcessId(&pid)) || pid <= 0) return false;
    DWORD native_pid = 0;
    GetWindowThreadProcessId(toolbar, &native_pid);
    if (native_pid != static_cast<DWORD>(pid) || bounds.right <= bounds.left || bounds.bottom - bounds.top < 10)
        return false;
    ComPtr<IUIAutomationTreeWalker> walker;
    if (FAILED(automation->get_RawViewWalker(&walker)) || !walker) return false;
    ComPtr<IUIAutomationElement> child;
    if (FAILED(walker->GetFirstChildElement(element.Get(), &child))) return false;
    LONG right = bounds.left;
    int count = 0;
    while (child && count < 256) {
        RECT item{};
        BOOL offscreen = TRUE;
        if (FAILED(child->get_CurrentBoundingRectangle(&item)) || FAILED(child->get_CurrentIsOffscreen(&offscreen))) return false;
        if (!offscreen && item.right > item.left && item.bottom > item.top &&
            item.right > bounds.left && item.left < bounds.right && item.bottom > bounds.top && item.top < bounds.bottom)
            right = (std::max)(right, (std::min)(bounds.right, item.right));
        ++count;
        ComPtr<IUIAutomationElement> next;
        if (FAILED(walker->GetNextSiblingElement(child.Get(), &next))) return false;
        child = std::move(next);
    }
    if (child || !count || bounds.right - right < 8) return false;
    point = {right + (bounds.right - right) / 2, bounds.top + (bounds.bottom - bounds.top) / 2};
    RECT client{};
    if (!ScreenToClient(toolbar, &point) || !GetClientRect(toolbar, &client) ||
        point.x < 0 || point.y < 0 || point.x >= client.right || point.y >= client.bottom ||
        point.x > 0xffff || point.y > 0xffff) return false;
    return true;
}

bool MsaaBlankPoint(HWND toolbar, POINT& point) {
    // Load only the system DLL. This helper also serves test drivers which
    // intentionally do not link an additional accessibility import library.
    struct Module {
        HMODULE handle = LoadLibraryExW(L"oleacc.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        ~Module() { if (handle) FreeLibrary(handle); }
    } module;
    using FromWindow = HRESULT (WINAPI*)(HWND, DWORD, REFIID, void**);
    using GetChildren = HRESULT (WINAPI*)(IAccessible*, LONG, LONG, VARIANT*, LONG*);
    const auto from_window = module.handle ? reinterpret_cast<FromWindow>(
        GetProcAddress(module.handle, "AccessibleObjectFromWindow")) : nullptr;
    const auto get_children = module.handle ? reinterpret_cast<GetChildren>(
        GetProcAddress(module.handle, "AccessibleChildren")) : nullptr;
    ComPtr<IAccessible> accessible;
    if (!from_window || !get_children || FAILED(from_window(toolbar, static_cast<DWORD>(OBJID_CLIENT),
            IID_PPV_ARGS(&accessible))) || !accessible) return false;
    VARIANT self{}; self.vt = VT_I4; self.lVal = CHILDID_SELF;
    VARIANT role{};
    const HRESULT role_result = accessible->get_accRole(self, &role);
    const bool toolbar_role = SUCCEEDED(role_result) && role.vt == VT_I4 && role.lVal == ROLE_SYSTEM_TOOLBAR;
    VariantClear(&role);
    LONG children = 0, left = 0, top = 0, width = 0, height = 0;
    RECT bounds{}, client{};
    if (!toolbar_role || FAILED(accessible->get_accChildCount(&children)) || children < 1 || children > 256 ||
        FAILED(accessible->accLocation(&left, &top, &width, &height, self)) ||
        !GetWindowRect(toolbar, &bounds) || !GetClientRect(toolbar, &client) ||
        left != bounds.left || top != bounds.top || width != bounds.right - bounds.left ||
        height != bounds.bottom - bounds.top) return false;
    struct ChildVariants {
        std::vector<VARIANT> values;
        ~ChildVariants() { for (auto& value : values) VariantClear(&value); }
    } items{std::vector<VARIANT>(static_cast<size_t>(children))};
    LONG obtained = 0;
    if (FAILED(get_children(accessible.Get(), 0, children, items.values.data(), &obtained)) ||
        obtained != children) return false;
    std::vector<RECT> child_bounds;
    for (auto& child : items.values) {
        ComPtr<IAccessible> object;
        IAccessible* owner = accessible.Get();
        VARIANT id = self;
        if (child.vt == VT_I4 && child.lVal != CHILDID_SELF) id = child;
        else if (child.vt == VT_DISPATCH && child.pdispVal && SUCCEEDED(child.pdispVal->QueryInterface(IID_PPV_ARGS(&object))))
            owner = object.Get();
        else return false;
        LONG x = 0, y = 0, w = 0, h = 0;
        if (FAILED(owner->accLocation(&x, &y, &w, &h, id))) return false;
        if (w > 0 && h > 0) {
            const int64_t right = static_cast<int64_t>(x) + w, bottom = static_cast<int64_t>(y) + h;
            if (right > LONG_MAX || bottom > LONG_MAX) return false;
            child_bounds.push_back({x, y, static_cast<LONG>(right), static_cast<LONG>(bottom)});
        }
    }
    LONG current_children = 0;
    if (FAILED(accessible->get_accChildCount(&current_children)) || current_children != children) return false;
    int x = 0, y = 0;
    const auto hit_self = [&](int px, int py) {
        POINT screen{px, py};
        if (!ClientToScreen(toolbar, &screen)) return false;
        for (const auto& child : child_bounds) if (PtInRect(&child, screen)) return false;
        VARIANT hit{};
        const HRESULT result = accessible->accHitTest(screen.x, screen.y, &hit);
        const bool blank = SUCCEEDED(result) && hit.vt == VT_I4 && hit.lVal == CHILDID_SELF;
        VariantClear(&hit);
        return blank;
    };
    if (!folder_link::RightToolbarBlankPoint(client.right, client.bottom, hit_self, x, y)) {
        LONG max_right = bounds.left;
        for (const auto& child : child_bounds)
            max_right = (std::max)(max_right, (std::min)(bounds.right, child.right));
        if (bounds.right - max_right < 8) return false;
        POINT candidate{max_right + (bounds.right - max_right) / 2, bounds.top + (bounds.bottom - bounds.top) / 2};
        if (!ScreenToClient(toolbar, &candidate) ||
            candidate.x < 2 || candidate.x + 2 >= client.right ||
            candidate.y < 0 || candidate.y >= client.bottom) return false;
        for (const int dx : {-2, 0, 2})
            if (!hit_self(candidate.x + dx, candidate.y)) return false;
        x = candidate.x;
        y = candidate.y;
    }
    point = {x, y};
    return true;
}

bool BlankPoint(IUIAutomation* automation, HWND toolbar, POINT& point) {
    return UiaBlankPoint(automation, toolbar, point) || MsaaBlankPoint(toolbar, point);
}

bool SendTimed(HWND window, UINT message, WPARAM wp, LPARAM lp, DWORD_PTR& result) {
    return SendMessageTimeoutW(window, message, wp, lp, SMTO_ABORTIFHUNG | SMTO_BLOCK,
        kMessageTimeoutMs, &result) != 0;
}

struct RestoreFocus {
    const WindowIdentity& dialog;
    const std::shared_ptr<NativeDialogFolderLink::Shared>& shared;
    DWORD input_tick;
    folder_link::PointerMoveFilter* input_filter;
    HWND band;
    HWND original_hwnd;
    IUIAutomationElement* original;
    ~RestoreFocus() {
        HWND window = reinterpret_cast<HWND>(dialog.window);
        if (!original || !Current(dialog, shared, input_tick, input_filter) || !IsWindow(original_hwnd) ||
            (original_hwnd != window && !IsChild(window, original_hwnd)) || !SameThread(original_hwnd, dialog)) return;
        GUITHREADINFO current{sizeof(current)};
        if (GetGUIThreadInfo(dialog.thread, &current) && current.hwndFocus &&
            (current.hwndFocus == original_hwnd || current.hwndFocus == band ||
             IsChild(band, current.hwndFocus))) original->SetFocus();
    }
};

struct RestoreAddress {
    const WindowIdentity& dialog;
    const std::shared_ptr<NativeDialogFolderLink::Shared>& shared;
    DWORD input_tick;
    folder_link::PointerMoveFilter* input_filter;
    HWND band;
    HWND edit;
    const std::wstring& attempted;
    std::wstring previous;
    bool changed = false;
    bool submitted = false;
    ~RestoreAddress() {
        if (!changed || submitted || !Current(dialog, shared, input_tick, input_filter) || !IsWindow(edit) ||
            !SameThread(edit, dialog) || !IsChild(band, edit) || !ClassIs(edit, L"Edit") ||
            GetDlgCtrlID(edit) != kAddressId || !FocusIs(dialog.thread, edit)) return;
        std::wstring current;
        DWORD_PTR ignored = 0;
        if (ReadControl(edit, current) && current == attempted &&
            Current(dialog, shared, input_tick, input_filter) && FocusIs(dialog.thread, edit))
            SendTimed(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(previous.c_str()), ignored);
    }
};

bool SamePhysicalFolder(const std::wstring& left, const std::wstring& right) {
    if (!IsFolderSourcePath(left) || !IsFolderSourcePath(right)) return false;
    auto normalize = [](const std::wstring& value, std::wstring& output) {
        wchar_t buffer[32768]{};
        const DWORD size = GetFullPathNameW(value.c_str(), ARRAYSIZE(buffer), buffer, nullptr);
        if (!size || size >= ARRAYSIZE(buffer)) return false;
        output.assign(buffer, size);
        while (output.size() > 3 && output.back() == L'\\') output.pop_back();
        return true;
    };
    std::wstring a, b;
    return normalize(left, a) && normalize(right, b) && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

struct ReleaseToolbar {
    const WindowIdentity& dialog;
    const std::shared_ptr<NativeDialogFolderLink::Shared>& shared;
    DWORD input_tick;
    folder_link::PointerMoveFilter* input_filter;
    HWND band;
    HWND toolbar;
    bool down_attempted = false;
    bool up_sent = false;
    ~ReleaseToolbar() {
        HWND window = reinterpret_cast<HWND>(dialog.window);
        if (!down_attempted || up_sent || !Current(dialog, shared, input_tick, input_filter) ||
            shared->marker.empty() || shared->marked_window != reinterpret_cast<HWND>(dialog.window) ||
            GetPropW(shared->marked_window, shared->marker.c_str()) != reinterpret_cast<HANDLE>(1) ||
            !IsChild(window, band) || !ClassIs(band, L"Address Band Root") ||
            GetDlgCtrlID(band) != kAddressId || !SameThread(band, dialog) ||
            !IsWindow(toolbar) || !IsChild(band, toolbar) || !ClassIs(toolbar, L"ToolbarWindow32") ||
            GetDlgCtrlID(toolbar) != kToolbarId || !SameThread(toolbar, dialog)) return;
        GUITHREADINFO info{sizeof(info)};
        // Only release our down when this exact toolbar still owns capture.
        if (GetGUIThreadInfo(dialog.thread, &info) && info.hwndCapture == toolbar &&
            Current(dialog, shared, input_tick, input_filter) && IsChild(window, band) && IsChild(band, toolbar) &&
            ClassIs(band, L"Address Band Root") && GetDlgCtrlID(band) == kAddressId && SameThread(band, dialog) &&
            ClassIs(toolbar, L"ToolbarWindow32") && GetDlgCtrlID(toolbar) == kToolbarId && SameThread(toolbar, dialog)) {
            DWORD_PTR ignored = 0;
            // Release outside the client area so it cannot invoke a toolbar
            // item which has moved underneath the original blank point.
            SendTimed(toolbar, WM_LBUTTONUP, 0, MAKELPARAM(0xffff, 0xffff), ignored);
        }
    }
};

struct ReleaseReturn {
    const WindowIdentity& dialog;
    const std::shared_ptr<NativeDialogFolderLink::Shared>& shared;
    DWORD input_tick;
    folder_link::PointerMoveFilter* input_filter;
    HWND band;
    HWND edit;
    bool attempted = false;
    bool released = false;
    ~ReleaseReturn() {
        HWND window = reinterpret_cast<HWND>(dialog.window);
        if (!attempted || released || !Current(dialog, shared, input_tick, input_filter) ||
            shared->marker.empty() || shared->marked_window != reinterpret_cast<HWND>(dialog.window) ||
            GetPropW(shared->marked_window, shared->marker.c_str()) != reinterpret_cast<HANDLE>(1) ||
            !IsChild(window, band) || !ClassIs(band, L"Address Band Root") ||
            GetDlgCtrlID(band) != kAddressId || !SameThread(band, dialog) ||
            !IsWindow(edit) || !IsChild(band, edit) || !ClassIs(edit, L"Edit") ||
            GetDlgCtrlID(edit) != kAddressId || !SameThread(edit, dialog) || !FocusIs(dialog.thread, edit)) return;
        if (!Current(dialog, shared, input_tick, input_filter) || !IsChild(window, band) || !IsChild(band, edit) ||
            !ClassIs(band, L"Address Band Root") || GetDlgCtrlID(band) != kAddressId || !SameThread(band, dialog) ||
            !ClassIs(edit, L"Edit") || GetDlgCtrlID(edit) != kAddressId || !SameThread(edit, dialog) ||
            !FocusIs(dialog.thread, edit)) return;
        DWORD_PTR ignored = 0;
        SendTimed(edit, WM_KEYUP, VK_RETURN, 0, ignored);
    }
};

struct RecoverySession {
    RecoveryRecord* record;
    bool complete = false;
    explicit RecoverySession(RecoveryRecord* value) : record(value) {}
    ~RecoverySession() { if (record && complete) InterlockedExchange(&record->stage, 0); }
    void Publish(LONG stage) { if (record) InterlockedExchange(&record->stage, stage); }
};

void Navigate(const WindowIdentity& dialog, const std::wstring& folder,
              const std::shared_ptr<NativeDialogFolderLink::Shared>& shared, IUIAutomation* automation,
              const DWORD* expected_input = nullptr, folder_link::PointerMoveFilter* input_filter = nullptr) {
    TraceFolderLink(L"navigate_begin");
    if (shared->recovery && InterlockedCompareExchange(&shared->recovery->stage, 0, 0) != 0) {
        TraceFolderLink(L"navigate_source_rejected", 1); return;
    }
    folder_link::PointerMoveFilter local_filter;
    DWORD effective_tick = 0, raw_tick = 0;
    if (!input_filter) {
        LASTINPUTINFO input{sizeof(input), 0};
        if (!GetLastInputInfo(&input)) { TraceFolderLink(L"navigate_source_rejected", 2); return; }
        PrimeInteractiveKeyState();
        POINT cursor{};
        (void)GetCursorPos(&cursor);
        local_filter.Reset(input.dwTime, static_cast<int32_t>(cursor.x), static_cast<int32_t>(cursor.y));
        input_filter = &local_filter;
        effective_tick = local_filter.effective_tick();
        raw_tick = input.dwTime;
    } else if (!ObserveEffectiveInput(*input_filter, effective_tick, raw_tick)) {
        TraceFolderLink(L"navigate_source_rejected", 2); return;
    }
    if (expected_input && effective_tick != *expected_input) { TraceFolderLink(L"navigate_source_rejected", 3); return; }
    if (!Current(dialog, shared, effective_tick, input_filter)) { TraceFolderLink(L"navigate_source_rejected", 4); return; }
    if (!IsFolderSourcePath(folder)) { TraceFolderLink(L"navigate_source_rejected", 5); return; }
    const DWORD attributes = GetFileAttributesW(folder.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        !Current(dialog, shared, effective_tick, input_filter)) {
        TraceFolderLink(L"navigate_source_attributes_rejected", attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0); return;
    }
    TraceFolderLink(L"navigate_source_ready");
    HWND window = reinterpret_cast<HWND>(dialog.window);
    Controls controls;
    if (!FindBand(window, controls) || !SameThread(controls.band, dialog) ||
        !SameThread(controls.toolbar, dialog) || !IsWindowEnabled(controls.toolbar)) {
        TraceFolderLink(L"navigate_controls_rejected"); return;
    }
    TraceFolderLink(L"navigate_controls_ready");
    GUITHREADINFO info{sizeof(info)};
    if (!GetGUIThreadInfo(dialog.thread, &info) || !info.hwndFocus || info.hwndCapture ||
        (info.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) ||
        (info.hwndFocus != window && !IsChild(window, info.hwndFocus)) || !SameThread(info.hwndFocus, dialog) ||
        info.hwndFocus == controls.band || IsChild(controls.band, info.hwndFocus)) {
        TraceFolderLink(L"navigate_focus_rejected", info.flags); return;
    }
    TraceFolderLink(L"navigate_focus_ready");
    HWND original_focus = info.hwndFocus;
    ComPtr<IUIAutomationElement> original;
    const HRESULT focus_uia = automation->ElementFromHandle(original_focus, &original);
    if (FAILED(focus_uia) || !original) { TraceFolderLink(L"navigate_uia_rejected", static_cast<DWORD>(focus_uia)); return; }
    TraceFolderLink(L"navigate_uia_ready");
    POINT point{};
    DWORD current_reason = 0;
    if (!BlankPoint(automation, controls.toolbar, point)) {
        TraceFolderLink(L"navigate_blank_rejected", 1); return;
    }
    if (!Current(dialog, shared, effective_tick, input_filter, &current_reason)) {
        TraceFolderLink(L"navigate_blank_rejected", 10 + current_reason); return;
    }
    TraceFolderLink(L"navigate_blank_ready", 1);
    Controls check;
    if (!FindBand(window, check) || check.band != controls.band || check.toolbar != controls.toolbar ||
        !SameThread(check.toolbar, dialog) || !FocusIs(dialog.thread, original_focus)) {
        TraceFolderLink(L"navigate_controls_rejected", 2); return;
    }
    POINT again{};
    if (!BlankPoint(automation, check.toolbar, again) || again.x != point.x || again.y != point.y) {
        TraceFolderLink(L"navigate_blank_rejected", 2); return;
    }
    if (!Current(dialog, shared, effective_tick, input_filter, &current_reason)) {
        TraceFolderLink(L"navigate_blank_rejected", 20 + current_reason); return;
    }
    if (!FocusIs(dialog.thread, original_focus)) {
        TraceFolderLink(L"navigate_blank_rejected", 3); return;
    }
    TraceFolderLink(L"navigate_blank_ready", 2);
    RecoverySession recovery(shared->recovery);
    if (auto* r = shared->recovery) {
        r->pid = dialog.process; r->thread = dialog.thread; r->created = dialog.process_created;
        r->input_tick = raw_tick; r->dialog = dialog.window;
        r->band = reinterpret_cast<uintptr_t>(controls.band);
        r->toolbar = reinterpret_cast<uintptr_t>(check.toolbar);
        r->edit = 0; r->original_focus = reinterpret_cast<uintptr_t>(original_focus);
        r->original_text[0] = L'\0'; r->attempted_text[0] = L'\0';
    }
    RestoreFocus restore{dialog, shared, effective_tick, input_filter, controls.band, original_focus, original.Get()};
    DWORD_PTR ignored = 0;
    const LPARAM position = MAKELPARAM(point.x, point.y);
    ReleaseToolbar release{dialog, shared, effective_tick, input_filter, controls.band, check.toolbar};
    release.down_attempted = true;
    recovery.Publish(1);
    if (!SendTimed(check.toolbar, WM_LBUTTONDOWN, MK_LBUTTON, position, ignored)) {
        TraceFolderLink(L"navigate_toolbar_down_rejected", GetLastError()); return;
    }
    TraceFolderLink(L"navigate_toolbar_down");
    // Mouse-up is directed to the same verified toolbar, even if the down
    // handler changed focus. Never send a message to a replacement window.
    if (!Current(dialog, shared, effective_tick, input_filter) || !SameThread(check.toolbar, dialog) ||
        !IsChild(check.band, check.toolbar) || !ClassIs(check.toolbar, L"ToolbarWindow32")) {
        TraceFolderLink(L"navigate_toolbar_up_rejected", 1); return;
    }
    if (!SendTimed(check.toolbar, WM_LBUTTONUP, 0, position, ignored)) {
        TraceFolderLink(L"navigate_toolbar_up_rejected", GetLastError()); return;
    }
    TraceFolderLink(L"navigate_toolbar_up");
    release.up_sent = true;
    recovery.Publish(2);
    // Mouse-up succeeded and no address text has changed. An editor which
    // never appears is a normal rejected attempt, not interrupted mutation.
    // Clear this stage on return so it cannot retire the helper permanently.
    recovery.complete = true;
    const ULONGLONG editor_deadline = GetTickCount64() + 500;
    DWORD editor_cancel = 0;
    const bool editor_ready = folder_link::WaitForAddressEditor([&] {
        if (GetTickCount64() > editor_deadline) { editor_cancel = 1; return folder_link::AddressEditorState::Cancelled; }
        DWORD current_reason = 0;
        if (!Current(dialog, shared, effective_tick, input_filter, &current_reason)) {
            editor_cancel = 50 + current_reason;
            return folder_link::AddressEditorState::Cancelled;
        }
        if (!FindBand(window, check, false) || check.band != controls.band ||
            !SameThread(check.band, dialog)) { editor_cancel = 2; return folder_link::AddressEditorState::Cancelled; }
        GUITHREADINFO current{sizeof(current)};
        if (!GetGUIThreadInfo(dialog.thread, &current) || current.hwndCapture ||
            (current.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)))
            { editor_cancel = 3; return folder_link::AddressEditorState::Cancelled; }
        if (check.edits == 1 && SameThread(check.edit, dialog) && IsWindowEnabled(check.edit) &&
            current.hwndFocus == check.edit) return folder_link::AddressEditorState::Ready;
        if (current.hwndFocus && current.hwndFocus != original_focus && current.hwndFocus != controls.band &&
            !IsChild(controls.band, current.hwndFocus)) { editor_cancel = 4; return folder_link::AddressEditorState::Cancelled; }
        return folder_link::AddressEditorState::Pending;
    }, [] { Sleep(20); });
    if (!editor_ready) { TraceFolderLink(L"address_editor_not_ready"); TraceFolderLink(L"navigate_editor_wait_cancel", editor_cancel); return; }
    TraceFolderLink(L"navigate_editor_ready");
    HWND edit = check.edit;
    RestoreAddress restore_address{dialog, shared, effective_tick, input_filter, controls.band, edit, folder};
    if (!ReadControl(edit, restore_address.previous)) { TraceFolderLink(L"navigate_read_rejected", 1); return; }
    if (!Current(dialog, shared, effective_tick, input_filter)) { TraceFolderLink(L"navigate_read_rejected", 2); return; }
    if (!FocusIs(dialog.thread, edit)) { TraceFolderLink(L"navigate_read_rejected", 3); return; }
    TraceFolderLink(L"navigate_read_ready");
    if (SamePhysicalFolder(restore_address.previous, folder)) {
        recovery.complete = true; TraceFolderLink(L"navigate_already_current"); return;
    }
    if (auto* r = shared->recovery) {
        r->edit = reinterpret_cast<uintptr_t>(edit);
        if (wcscpy_s(r->original_text, restore_address.previous.c_str()) ||
            wcscpy_s(r->attempted_text, folder.c_str())) { TraceFolderLink(L"navigate_recovery_copy_rejected"); return; }
    }
    recovery.complete = false; // From here a failed write may need recovery.
    recovery.Publish(3);
    if (!SendTimed(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(folder.c_str()), ignored) || !ignored) {
        TraceFolderLink(L"navigate_settext_rejected", GetLastError()); return;
    }
    TraceFolderLink(L"navigate_settext");
    restore_address.changed = true;
    recovery.Publish(4);
    std::wstring text;
    if (!Current(dialog, shared, effective_tick, input_filter)) { TraceFolderLink(L"navigate_readback_rejected", 1); return; }
    if (!FindBand(window, check, false) || check.edit != edit || check.edits != 1 || !SameThread(edit, dialog)) {
        TraceFolderLink(L"navigate_readback_rejected", 2); return;
    }
    if (!FocusIs(dialog.thread, edit)) { TraceFolderLink(L"navigate_readback_rejected", 3); return; }
    if (!ReadControl(edit, text)) { TraceFolderLink(L"navigate_readback_rejected", 4); return; }
    if (text != folder) { TraceFolderLink(L"navigate_readback_rejected", 5); return; }
    if (!Current(dialog, shared, effective_tick, input_filter)) { TraceFolderLink(L"navigate_readback_rejected", 6); return; }
    if (!FocusIs(dialog.thread, edit)) { TraceFolderLink(L"navigate_readback_rejected", 7); return; }
    TraceFolderLink(L"navigate_readback_ready");
    // Only the proven, focused Address Band edit receives Enter. No global
    // input and no WM_COMMAND / IDOK are ever sent by Pulse.
    ReleaseReturn release_return{dialog, shared, effective_tick, input_filter, controls.band, edit};
    release_return.attempted = true;
    recovery.Publish(5);
    if (!SendTimed(edit, WM_KEYDOWN, VK_RETURN, 0, ignored)) {
        TraceFolderLink(L"navigate_enter_rejected", GetLastError()); return;
    }
    TraceFolderLink(L"navigate_enter");
    restore_address.submitted = true;
    recovery.Publish(6);
#ifdef PULSE_WITH_SELFTEST
    shared->test_issued = true;
#endif
    if (Current(dialog, shared, effective_tick, input_filter) && IsWindow(edit) && SameThread(edit, dialog) &&
        ClassIs(edit, L"Edit") && GetDlgCtrlID(edit) == kAddressId && IsChild(controls.band, edit) &&
        FocusIs(dialog.thread, edit))
        release_return.released = SendTimed(edit, WM_KEYUP, VK_RETURN, 0, ignored);
    // A successful key-down is the navigation commit. The editor may be
    // destroyed immediately; never retain an uncommitted recovery stage for
    // that completed operation. ReleaseReturn still pairs key-up when safe.
    recovery.complete = true;
    TraceFolderLink(L"navigate_commit");
}

struct Watcher {
    std::shared_ptr<NativeDialogFolderLink::Shared> shared;
    folder_link::Transition transition;
    folder_link::ForegroundEventOrder event_order;
    WindowIdentity last_dialog{}, pulse{};
    ComPtr<IUIAutomation> automation;
    HWINEVENTHOOK foreground = nullptr, destroyed = nullptr;
    UINT_PTR poll_timer = 0;
    WindowIdentity pending_dialog{}, pending_pulse{};
    std::wstring pending_folder;
    folder_link::PendingNavigation pending_wait;
    folder_link::PointerMoveFilter input_filter;
    bool focus_wait_reported = false, input_debounce_reported = false;
    bool capture_wait_reported = false;
    uint32_t baseline_wait_reported = 0;
    bool baseline_ready_reported = false;
    bool navigating = false;

    void CancelPending(const wchar_t* event = L"pending_cancel") {
        if (pending_dialog.valid() && event) TraceFolderLink(event);
        pending_dialog = {}; pending_pulse = {}; pending_folder.clear();
        pending_wait.Reset();
        focus_wait_reported = input_debounce_reported = capture_wait_reported = false;
        baseline_wait_reported = 0;
        baseline_ready_reported = false;
    }

    void OnTimer() {
        if (!pending_dialog.valid() || navigating) return;
        // Pre-reading filename text also crosses the process boundary. Keep
        // those bounded calls under the same watchdog as navigation itself.
        struct Deadline {
            volatile LONG64* value;
            explicit Deadline(volatile LONG64* p) : value(p) {
                if (value) InterlockedExchange64(value, static_cast<LONG64>(GetTickCount64() + 5000));
            }
            ~Deadline() { if (value) InterlockedExchange64(value, 0); }
        } deadline(shared->deadline);
        HWND window = reinterpret_cast<HWND>(pending_dialog.window);
        if (shared->stopping ||
            GetForegroundWindow() != window ||
            !SameIdentity(pending_dialog)) { CancelPending(L"pending_cancel_target"); return; }
        HWND filename_control = nullptr;
        std::wstring filename;
        const auto filename_status = ProbeFilename(pending_dialog, filename_control, filename);
        GUITHREADINFO info{sizeof(info)};
        const bool gui_ready = GetGUIThreadInfo(pending_dialog.thread, &info) != FALSE;
        DWORD focus_rejection = 0;
        const bool safe_focus = gui_ready && SafePendingFocus(pending_dialog, info, &focus_rejection);
        // A capture held by the activation click is the return interaction
        // itself, not an unsafe user edit; the policy waits it out instead of
        // cancelling the navigation the moment the dialog comes back.
        const bool transient_capture = gui_ready && !safe_focus && focus_rejection == 1;
        if (transient_capture && !capture_wait_reported) {
            TraceFolderLink(L"pending_focus_capture_wait", focus_rejection);
            capture_wait_reported = true;
        }
        const bool unsettled_focus = safe_focus && info.hwndFocus &&
            IsUnsettledDialogFocus(window, pending_dialog, info.hwndFocus);
        const HWND visible_focus = unsettled_focus ? nullptr : info.hwndFocus;
        const bool dialog_fallback_focus = unsettled_focus && info.hwndFocus &&
            (info.hwndFocus == window || IsChild(window, info.hwndFocus)) &&
            SameThread(info.hwndFocus, pending_dialog);
        bool switching_input_down = false;
        for (const int key : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2,
                              VK_CONTROL, VK_SHIFT, VK_MENU, VK_TAB, VK_LWIN, VK_RWIN})
            if (GetAsyncKeyState(key) & 0x8000) switching_input_down = true;
        Controls controls;
        const bool controls_ready = FindBand(window, controls) &&
            SameThread(controls.band, pending_dialog) && SameThread(controls.toolbar, pending_dialog) &&
            IsWindowEnabled(controls.toolbar);
        // Baseline acquisition crosses processes. Observe the input state
        // afterwards so typing during the read cannot become a new baseline.
        DWORD effective_tick = 0, raw_tick = 0;
        if (!ObserveEffectiveInput(input_filter, effective_tick, raw_tick)) { CancelPending(); return; }
        const auto decision = pending_wait.Observe({GetTickCount64(), effective_tick,
            reinterpret_cast<uintptr_t>(filename_control), reinterpret_cast<uintptr_t>(visible_focus), filename,
            GetForegroundWindow() == window && SameIdentity(pending_dialog),
            controls_ready, safe_focus, switching_input_down, filename_status, gui_ready, transient_capture,
            dialog_fallback_focus ? reinterpret_cast<uintptr_t>(info.hwndFocus) : 0});
        using folder_link::PendingDecision;
        if (!baseline_ready_reported && gui_ready && safe_focus && visible_focus &&
            (decision == PendingDecision::InputDebounce || decision == PendingDecision::IdleWait ||
             decision == PendingDecision::Ready)) {
            TraceFolderLink(L"pending_baseline_ready"); baseline_ready_reported = true;
        }
        switch (decision) {
        case PendingDecision::FilenameWait:
        case PendingDecision::GuiWait: {
            const DWORD reason = decision == PendingDecision::GuiWait ? 8 : static_cast<DWORD>(filename_status);
            const uint32_t bit = 1u << reason;
            if (!(baseline_wait_reported & bit)) {
                TraceFolderLink(L"pending_baseline_wait", reason); baseline_wait_reported |= bit;
            }
            return;
        }
        case PendingDecision::UnprotectedInput: CancelPending(L"pending_cancel_unprotected_input"); return;
        case PendingDecision::FocusWait: {
            const DWORD reason = unsettled_focus ? 9 : 10;
            const uint32_t bit = 1u << reason;
            if (!(baseline_wait_reported & bit)) {
                TraceFolderLink(L"pending_baseline_wait", reason); baseline_wait_reported |= bit;
            }
            if (!focus_wait_reported) { TraceFolderLink(L"pending_focus_wait", unsettled_focus ? 1 : 0); focus_wait_reported = true; }
            return;
        }
        case PendingDecision::InputDebounce:
            if (!input_debounce_reported) { TraceFolderLink(L"pending_input_debounce"); input_debounce_reported = true; }
            return;
        case PendingDecision::IdleWait: return;
        case PendingDecision::FilenameChanged:
            TraceFolderLink(L"pending_filename_probe_rejected", static_cast<DWORD>(filename_status));
            CancelPending(L"pending_filename_changed"); return;
        case PendingDecision::FocusChanged: CancelPending(L"pending_cancel_focus"); return;
        case PendingDecision::UnsafeInteraction:
            TraceFolderLink(L"pending_baseline_unsafe", focus_rejection);
            CancelPending(L"pending_cancel_interaction"); return;
        case PendingDecision::TargetChanged: CancelPending(L"pending_cancel_target"); return;
        case PendingDecision::Expired:
            TraceFolderLink(L"pending_cancel_timeout",
                (controls_ready ? 0u : 1u) | (switching_input_down ? 2u : 0u));
            CancelPending(nullptr);
            return;
        case PendingDecision::Ready: break;
        }
        const WindowIdentity dialog = pending_dialog, source = pending_pulse;
        const std::wstring expected_folder = pending_folder;
        const DWORD verified_input = pending_wait.input_tick();
        const HWND expected_focus = info.hwndFocus;
        CancelPending(nullptr); // consume only after filename, focus and idle checks are ready
        struct Busy {
            bool& flag;
            explicit Busy(bool& value) : flag(value) { flag = true; }
            ~Busy() { flag = false; }
        } busy(navigating);
        WindowIdentity actual_source{};
        std::wstring folder;
        if (!Current(dialog, shared, verified_input, &input_filter) ||
            !PulseFolder(reinterpret_cast<HWND>(source.window), shared->owner_pid, actual_source, folder) ||
            !(actual_source == source) || _wcsicmp(folder.c_str(), expected_folder.c_str()) != 0) {
            TraceFolderLink(L"pending_cancel_source"); return;
        }
        HWND final_filename_control = nullptr;
        std::wstring final_filename;
        if (!ReadFilename(dialog, final_filename_control, final_filename) ||
            final_filename_control != filename_control || final_filename != filename ||
            !FocusIs(dialog.thread, expected_focus) || !Current(dialog, shared, verified_input, &input_filter)) {
            TraceFolderLink(L"pending_cancel_dispatch_guard"); return;
        }
        TraceFolderLink(L"pending_dispatch");
        Navigate(dialog, folder, shared, automation.Get(), &verified_input, &input_filter);
    }

    void ClearMarker() {
        if (shared->recovery && InterlockedCompareExchange(&shared->recovery->stage, 0, 0) != 0) return;
        if (shared->marked_window && SameIdentity(last_dialog) &&
            GetPropW(shared->marked_window, shared->marker.c_str()) == reinterpret_cast<HANDLE>(1))
            RemovePropW(shared->marked_window, shared->marker.c_str());
        shared->marked_window = nullptr;
    }

    void OnForeground(HWND window, DWORD event_time) {
        if (navigating) return; // Current() guards an in-flight navigation; preserve its watchdog.
        // A rapid Pulse visit can already be over when its callback arrives.
        // Read recent events in order; only the actual foreground dialog may
        // acquire a marker or enqueue navigation below.
        if (!event_order.Accept(GetTickCount(), event_time)) return;
        struct Deadline {
            volatile LONG64* value;
            explicit Deadline(volatile LONG64* p) : value(p) {
                if (value) InterlockedExchange64(value, static_cast<LONG64>(GetTickCount64() + 5000));
            }
            ~Deadline() { if (value) InterlockedExchange64(value, 0); }
        } deadline(shared->deadline);
        if ((shared->recovery && InterlockedCompareExchange(&shared->recovery->stage, 0, 0) != 0) ||
            (shared->supervisor && WaitForSingleObject(shared->supervisor, 0) != WAIT_TIMEOUT) ||
            (shared->owner && WaitForSingleObject(shared->owner, 0) != WAIT_TIMEOUT) ||
            shared->stopping || (shared->stop_event && WaitForSingleObject(shared->stop_event, 0) != WAIT_TIMEOUT)) {
            CancelPending(); transition.OtherForeground(); return;
        }
        if (pending_dialog.valid() && reinterpret_cast<HWND>(pending_dialog.window) != window) CancelPending();
        WindowIdentity identity{};
        std::wstring folder;
        if (PulseFolder(window, shared->owner_pid, identity, folder)) {
            pulse = identity;
            transition.PulseForeground(identity, std::move(folder));
            TraceFolderLink(L"foreground_source_ready");
            // The source callback may arrive after the dialog's callback.
            // Reconcile a current snapshot only for the exact dialog which
            // this watcher already observed and marked. Do not synthesize a
            // foreground event or advance the real WinEvent timestamp order.
            HWND current = GetForegroundWindow();
            WindowIdentity current_dialog{};
            if (current != window && current == shared->marked_window &&
                DialogIdentity(current, current_dialog) && SameIdentity(last_dialog) &&
                folder_link::CanReconcileForegroundReturn(GetTickCount(), event_time,
                    last_dialog, current_dialog, current == window,
                    !shared->marker.empty() &&
                    GetPropW(current, shared->marker.c_str()) == reinterpret_cast<HANDLE>(1)) &&
                current == GetForegroundWindow()) {
                TraceFolderLink(L"foreground_return_reconciled");
                HandleCurrentDialog(current, current_dialog);
            }
            return;
        }
        DWORD candidate_pid = 0;
        GetWindowThreadProcessId(window, &candidate_pid);
        if (candidate_pid == shared->owner_pid && ClassIs(window, L"PulseCustomMainWindow")) {
            // A virtual page or revoked source is not an intervening app.
            TraceFolderLink(L"foreground_source_rejected");
            CancelPending(); transition.OtherForeground(); pulse = {}; return;
        }
        if (!DialogIdentity(window, identity)) {
            CancelPending(); transition.InterveningForeground(GetTickCount64()); return;
        }
        if (window != GetForegroundWindow()) {
            TraceFolderLink(L"foreground_dialog_historical");
            transition.DialogForeground(identity, GetTickCount64());
            return;
        }
        HandleCurrentDialog(window, identity);
    }

    void HandleCurrentDialog(HWND window, const WindowIdentity& identity) {
        std::wstring folder;
        if (identity == pending_dialog) return;
        if (!(identity == last_dialog) || shared->marked_window != window) {
            ClearMarker();
            if (shared->marker.empty() ||
                window != GetForegroundWindow() || !SameIdentity(identity) ||
                (shared->stop_event && WaitForSingleObject(shared->stop_event, 0) != WAIT_TIMEOUT) ||
                (shared->supervisor && WaitForSingleObject(shared->supervisor, 0) != WAIT_TIMEOUT) ||
                (shared->owner && WaitForSingleObject(shared->owner, 0) != WAIT_TIMEOUT) ||
                !SetPropW(window, shared->marker.c_str(), reinterpret_cast<HANDLE>(1))) {
                TraceFolderLink(L"foreground_marker_rejected", GetLastError());
                transition.OtherForeground(); last_dialog = {}; return;
            }
            shared->marked_window = window;
            last_dialog = identity;
            if ((shared->stop_event && WaitForSingleObject(shared->stop_event, 0) != WAIT_TIMEOUT) ||
                (shared->supervisor && WaitForSingleObject(shared->supervisor, 0) != WAIT_TIMEOUT) ||
                (shared->owner && WaitForSingleObject(shared->owner, 0) != WAIT_TIMEOUT)) {
                ClearMarker(); transition.OtherForeground(); last_dialog = {}; return;
            }
        } else if (GetPropW(window, shared->marker.c_str()) != reinterpret_cast<HANDLE>(1)) {
            TraceFolderLink(L"foreground_marker_revoked");
            transition.OtherForeground(); shared->marked_window = nullptr; last_dialog = {}; return;
        }
        transition.DialogForeground(identity, GetTickCount64());
        WindowIdentity current_pulse{};
        if (pulse.valid() && PulseFolder(reinterpret_cast<HWND>(pulse.window), shared->owner_pid, current_pulse, folder)) {
            if (transition.Consume(identity, current_pulse, folder, GetTickCount64())) {
                const ULONGLONG queued_at = GetTickCount64();
                LASTINPUTINFO input{sizeof(input), 0};
                if (GetLastInputInfo(&input) && window == GetForegroundWindow() && SameIdentity(identity)) {
                    PrimeInteractiveKeyState();
                    POINT cursor{};
                    (void)GetCursorPos(&cursor);
                    input_filter.Reset(input.dwTime, static_cast<int32_t>(cursor.x), static_cast<int32_t>(cursor.y));
                    pending_dialog = identity; pending_pulse = current_pulse; pending_folder = std::move(folder);
                    pending_wait.BeginBaseline(queued_at, input_filter.effective_tick());
                    focus_wait_reported = input_debounce_reported = capture_wait_reported = false;
                    baseline_wait_reported = 0;
                    baseline_ready_reported = false;
                    TraceFolderLink(L"pending_queued");
                    OnTimer(); // Acquire each available baseline now; never restart queued_at.
                } else TraceFolderLink(L"pending_cancel_baseline");
            } else TraceFolderLink(L"foreground_transition_rejected");
        } else {
            TraceFolderLink(L"foreground_dialog_source_rejected", pulse.valid() ? 1 : 0);
            transition.OtherForeground();
        }
        last_dialog = identity;
        // Preserve this dialog as the beginning of the next transition even
        // after an attempted navigation consumed the preceding sequence.
        transition.DialogForeground(identity, GetTickCount64());
    }
    void OnDestroy(HWND window) {
        const uintptr_t handle = reinterpret_cast<uintptr_t>(window);
        if (handle == pulse.window) {
            transition.OtherForeground();
            CancelPending();
            ClearMarker();
            last_dialog = {};
            pulse = {};
            return;
        }
        if (handle == last_dialog.window) {
            CancelPending();
            ClearMarker();
            last_dialog = {};
            transition.OtherForeground();
            HWND fg = GetForegroundWindow();
            WindowIdentity current_pulse{};
            std::wstring folder;
            if (pulse.valid() && fg == reinterpret_cast<HWND>(pulse.window) &&
                PulseFolder(fg, shared->owner_pid, current_pulse, folder)) {
                pulse = current_pulse;
                transition.PulseForeground(current_pulse, std::move(folder));
            }
        }
    }
};
thread_local Watcher* active_watcher = nullptr;
void CALLBACK EventCallback(HWINEVENTHOOK, DWORD event, HWND window, LONG object, LONG child, DWORD, DWORD time) {
    if (!active_watcher || !window || object != OBJID_WINDOW || child != CHILDID_SELF) return;
    if (event == EVENT_SYSTEM_FOREGROUND) {
        active_watcher->OnForeground(window, time);
        if (!active_watcher->navigating && active_watcher->shared->recovery &&
            InterlockedCompareExchange(&active_watcher->shared->recovery->stage, 0, 0) != 0)
            PostQuitMessage(0); // let the parent recover after this process exits
    }
    else if (event == EVENT_OBJECT_DESTROY) active_watcher->OnDestroy(window);
}
void CALLBACK PollCallback(HWND, UINT, UINT_PTR timer, DWORD) {
    if (!active_watcher || timer != active_watcher->poll_timer) return;
    active_watcher->OnTimer();
    if (!active_watcher->navigating && active_watcher->shared->recovery &&
        InterlockedCompareExchange(&active_watcher->shared->recovery->stage, 0, 0) != 0)
        PostQuitMessage(0);
}
DWORD WINAPI ThreadMain(void* context) {
    std::unique_ptr<std::shared_ptr<NativeDialogFolderLink::Shared>> holder(
        static_cast<std::shared_ptr<NativeDialogFolderLink::Shared>*>(context));
    auto shared = *holder;
    MSG message{};
    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    shared->thread_id = GetCurrentThreadId();
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return 0;
    Watcher watcher{shared};
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&watcher.automation))) && watcher.automation) {
        active_watcher = &watcher;
        watcher.foreground = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                            EventCallback, 0, 0, WINEVENT_OUTOFCONTEXT);
        watcher.destroyed = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY, nullptr,
                                           EventCallback, 0, 0, WINEVENT_OUTOFCONTEXT);
        watcher.poll_timer = SetTimer(nullptr, 0, 50, PollCallback);
        if (watcher.foreground && watcher.destroyed && watcher.poll_timer && !shared->stopping) {
            watcher.OnForeground(GetForegroundWindow(), GetTickCount());
            if (shared->deadline) InterlockedExchange64(shared->deadline, 0);
            while (!shared->stopping && GetMessageW(&message, nullptr, 0, 0) > 0) {
                TranslateMessage(&message); DispatchMessageW(&message);
            }
        }
        if (watcher.poll_timer) KillTimer(nullptr, watcher.poll_timer);
        watcher.CancelPending();
        if (watcher.destroyed) UnhookWinEvent(watcher.destroyed);
        if (watcher.foreground) UnhookWinEvent(watcher.foreground);
        watcher.ClearMarker();
        active_watcher = nullptr;
    }
    watcher.automation.Reset();
    CoUninitialize();
    return 0;
}
} // namespace

#ifdef PULSE_WITH_SELFTEST
bool IsPrivateTestDesktop(HDESK desktop) {
    wchar_t name[256]{};
    DWORD bytes = 0;
    return desktop && GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &bytes) &&
        std::wstring_view(name).starts_with(L"PulseFolderProbe_");
}
bool NativeDialogFolderLinkNavigateForTest(HWND dialog, const std::wstring& folder,
                                            HDESK desktop, bool allow_nonforeground) {
    if (!IsPrivateTestDesktop(desktop) ||
        (GetThreadDesktop(GetCurrentThreadId()) != desktop && !SetThreadDesktop(desktop))) return false;
    WindowIdentity identity{};
    if (!DialogIdentity(dialog, identity)) return false;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return false;
    ComPtr<IUIAutomation> automation;
    auto shared = std::make_shared<NativeDialogFolderLink::Shared>();
    shared->test_allow_nonforeground = allow_nonforeground;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&automation))) && automation)
        Navigate(identity, folder, shared, automation.Get());
    automation.Reset();
    CoUninitialize();
    return shared->test_issued;
}

NativeDialogFolderLinkTestResult NativeDialogFolderLinkNavigateTwiceForTest(
    HWND dialog, const std::wstring& first, const std::wstring& second, HDESK desktop) {
    NativeDialogFolderLinkTestResult result;
    if (!IsPrivateTestDesktop(desktop) ||
        (GetThreadDesktop(GetCurrentThreadId()) != desktop && !SetThreadDesktop(desktop))) return result;
    WindowIdentity identity{};
    if (!DialogIdentity(dialog, identity)) return result;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return result;
    ComPtr<IUIAutomation> automation;
    auto shared = std::make_shared<NativeDialogFolderLink::Shared>();
    auto record = std::make_unique<RecoveryRecord>();
    shared->recovery = record.get();
    shared->test_allow_nonforeground = true;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&automation))) && automation) {
        Navigate(identity, first, shared, automation.Get());
        result.first_issued = shared->test_issued;
        result.first_stage = InterlockedCompareExchange(&record->stage, 0, 0);
        shared->test_issued = false;
        Navigate(identity, second, shared, automation.Get());
        result.second_issued = shared->test_issued;
        result.second_stage = InterlockedCompareExchange(&record->stage, 0, 0);
    }
    automation.Reset();
    CoUninitialize();
    return result;
}
#endif



namespace {
struct ParentWait { HANDLE parent = nullptr; HANDLE stop = nullptr; HANDLE supervisor = nullptr; HANDLE finished = nullptr;
    DWORD thread = 0; volatile LONG64* deadline = nullptr; };
DWORD WINAPI WaitForParent(void* context) {
    const auto* wait = static_cast<ParentWait*>(context);
    HANDLE handles[] = {wait->parent, wait->stop, wait->supervisor};
    DWORD reason = WAIT_TIMEOUT;
    while ((reason = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, 250)) == WAIT_TIMEOUT) {
        const LONG64 deadline = InterlockedCompareExchange64(wait->deadline, 0, 0);
        if (deadline > 0 && GetTickCount64() >= static_cast<ULONGLONG>(deadline)) {
            TraceFolderLink(L"helper_operation_timeout");
            TerminateProcess(GetCurrentProcess(), 4); // the owned helper, never a third-party process
        }
    }
    TraceFolderLink(L"helper_shutdown_requested", reason == WAIT_FAILED ? GetLastError() : reason);
    if (!PostThreadMessageW(wait->thread, WM_QUIT, 0, 0))
        TraceFolderLink(L"helper_quit_post_failed", GetLastError());
    // The watcher can be stuck inside an external UIA or network call. Keep
    // this watchdog alive after supervisor/parent loss instead of abandoning
    // the process; after the grace period only this disposable helper is killed.
    if (WaitForSingleObject(wait->finished, 1500) != WAIT_OBJECT_0) {
        TraceFolderLink(L"helper_shutdown_timeout");
        TerminateProcess(GetCurrentProcess(), 6);
    }
    return 0;
}
bool SameExecutable(HANDLE parent) {
    wchar_t own[32768]{}, other[32768]{};
    const DWORD size = GetModuleFileNameW(nullptr, own, ARRAYSIZE(own));
    DWORD other_size = ARRAYSIZE(other);
    return size && size < ARRAYSIZE(own) && QueryFullProcessImageNameW(parent, 0, other, &other_size) &&
        _wcsicmp(own, other) == 0;
}
bool IsChildOf(HANDLE process, DWORD expected_pid) {
    struct BasicInfo {
        LONG exit_status;
        void* peb;
        ULONG_PTR affinity;
        LONG priority;
        ULONG_PTR process_id;
        ULONG_PTR parent_id;
    } info{};
    using Query = LONG (WINAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
    HMODULE module = GetModuleHandleW(L"ntdll.dll");
    const auto query = module ? reinterpret_cast<Query>(GetProcAddress(module, "NtQueryInformationProcess")) : nullptr;
    return query && query(process, 0, &info, sizeof(info), nullptr) >= 0 &&
        info.process_id == GetProcessId(process) && info.parent_id == expected_pid;
}
bool IsActualParent(DWORD expected_pid) { return IsChildOf(GetCurrentProcess(), expected_pid); }
uint64_t ProcessCreated(HANDLE process) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}
void CloseOwned(HANDLE& value) { if (value) { CloseHandle(value); value = nullptr; } }
BOOL CALLBACK RemoveOwnMarker(HWND window, LPARAM value) {
    const auto* marker = reinterpret_cast<const std::wstring*>(value);
    if (!marker->empty() && GetPropW(window, marker->c_str()) == reinterpret_cast<HANDLE>(1))
        RemovePropW(window, marker->c_str());
    return TRUE;
}
void CleanupMarker(const std::wstring& marker) {
    if (!marker.empty()) EnumWindows(RemoveOwnMarker, reinterpret_cast<LPARAM>(&marker));
}
void RecoverInterrupted(const std::wstring& marker, RecoveryRecord* record, bool test_nonforeground = false) {
    if (!record) return;
    const LONG stage = InterlockedCompareExchange(&record->stage, 0, 0);
    if (stage <= 0) return;
    WindowIdentity identity{record->dialog, record->pid, record->thread, record->created};
    HWND window = reinterpret_cast<HWND>(record->dialog);
    HWND band = reinterpret_cast<HWND>(record->band);
    HWND toolbar = reinterpret_cast<HWND>(record->toolbar);
    HWND edit = reinterpret_cast<HWND>(record->edit);
    const auto foreground = [window, test_nonforeground] {
#ifdef PULSE_WITH_SELFTEST
        if (test_nonforeground) return true;
#else
        (void)test_nonforeground;
#endif
        return GetForegroundWindow() == window;
    };
    const auto valid_target = [&] {
        return SameIdentity(identity) && SameSecurity(identity.process) && foreground() &&
            IsWindowVisible(window) && IsWindowEnabled(window) && IdleSince(record->input_tick) &&
            GetPropW(window, marker.c_str()) == reinterpret_cast<HANDLE>(1) &&
            IsChild(window, band) && ClassIs(band, L"Address Band Root") &&
            GetDlgCtrlID(band) == kAddressId && SameThread(band, identity);
    };
    if (!valid_target()) return;
    if (stage == 1 && IsChild(band, toolbar) && ClassIs(toolbar, L"ToolbarWindow32") &&
        GetDlgCtrlID(toolbar) == kToolbarId && SameThread(toolbar, identity)) {
        if (valid_target() && IsChild(band, toolbar) && ClassIs(toolbar, L"ToolbarWindow32") &&
            GetDlgCtrlID(toolbar) == kToolbarId && SameThread(toolbar, identity)) {
            DWORD_PTR ignored = 0;
            SendTimed(toolbar, WM_LBUTTONUP, 0, MAKELPARAM(0xffff, 0xffff), ignored);
        }
    }
    // Stage 5 means Return may already have been delivered; never roll back
    // that address. At stages 3/4 restore only our exact unsubmitted text.
    if ((stage == 3 || stage == 4) && IsChild(band, edit) && ClassIs(edit, L"Edit") &&
        GetDlgCtrlID(edit) == kAddressId && SameThread(edit, identity) && FocusIs(identity.thread, edit)) {
        std::wstring current;
        if (ReadControl(edit, current) && current == record->attempted_text &&
            valid_target() && IsChild(band, edit) && ClassIs(edit, L"Edit") &&
            GetDlgCtrlID(edit) == kAddressId && SameThread(edit, identity) && FocusIs(identity.thread, edit)) {
            DWORD_PTR ignored = 0;
            SendTimed(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(record->original_text), ignored);
        }
    }
}
bool StartSupervisor(HANDLE parent, HANDLE helper, HANDLE mapping, HANDLE ready, HANDLE done,
                     const std::wstring& marker, HANDLE& supervisor) {
    // Each handle is explicitly duplicated as inheritable. No job handle is
    // inherited, so a parent crash still closes the helper's kill-on-close job.
    HANDLE inherited[5]{};
    HANDLE originals[] = {parent, helper, mapping, ready, done};
    const DWORD access[] = {SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FILE_MAP_ALL_ACCESS,
        EVENT_MODIFY_STATE, EVENT_MODIFY_STATE};
    const HANDLE self = GetCurrentProcess();
    for (size_t i = 0; i < ARRAYSIZE(inherited); ++i) {
        if (!DuplicateHandle(self, originals[i], self, &inherited[i], access[i], TRUE, 0)) {
            for (HANDLE& handle : inherited) CloseOwned(handle);
            return false;
        }
    }
    wchar_t executable[32768]{};
    const DWORD size = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<BYTE> storage(bytes);
    auto* attributes = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!size || size >= ARRAYSIZE(executable) || !bytes ||
        !InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) {
        for (HANDLE& handle : inherited) CloseOwned(handle);
        return false;
    }
    const bool configured = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                       inherited, sizeof(inherited), nullptr, nullptr) != FALSE;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    startup.lpAttributeList = attributes;
    std::wstring command = L"\"" + std::wstring(executable) + L"\" --native-folder-link-supervisor";
    for (HANDLE handle : inherited) command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(handle));
    command += L" " + marker;
    PROCESS_INFORMATION child{};
    const bool created = configured && CreateProcessW(executable, command.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr, &startup.StartupInfo, &child);
    DeleteProcThreadAttributeList(attributes);
    for (HANDLE& handle : inherited) CloseOwned(handle);
    if (!created) return false;
    CloseHandle(child.hThread);
    supervisor = child.hProcess;
    return true;
}
struct FallbackTask { HANDLE helper = nullptr, supervisor = nullptr, mapping = nullptr, done = nullptr;
    std::wstring marker; };
DWORD WINAPI CleanupFallback(void* context) {
    std::unique_ptr<FallbackTask> task(static_cast<FallbackTask*>(context));
    HANDLE processes[] = {task->helper, task->supervisor};
    if (WaitForMultipleObjects(ARRAYSIZE(processes), processes, TRUE, INFINITE) == WAIT_OBJECT_0 &&
        WaitForSingleObject(task->done, 0) == WAIT_TIMEOUT) {
        auto* record = static_cast<RecoveryRecord*>(MapViewOfFile(task->mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                                                  sizeof(RecoveryRecord)));
        if (record) {
            // A claim of 1 means the supervisor may have been interrupted in
            // a cross-process message. Its outcome is unknown: do not replay.
            if (InterlockedCompareExchange(&record->cleanup_claim, 1, 0) == 0)
                RecoverInterrupted(task->marker, record);
            CleanupMarker(task->marker);
            InterlockedExchange(&record->cleanup_claim, 2);
            UnmapViewOfFile(record);
        }
        SetEvent(task->done);
    }
    CloseHandle(task->helper); CloseHandle(task->supervisor);
    CloseHandle(task->mapping); CloseHandle(task->done);
    return 0;
}
bool StartFallback(HANDLE helper, HANDLE supervisor, HANDLE mapping, HANDLE done, const std::wstring& marker) {
    auto task = std::make_unique<FallbackTask>();
    task->marker = marker;
    const HANDLE self = GetCurrentProcess();
    if (!DuplicateHandle(self, helper, self, &task->helper, SYNCHRONIZE, FALSE, 0) ||
        !DuplicateHandle(self, supervisor, self, &task->supervisor, SYNCHRONIZE, FALSE, 0) ||
        !DuplicateHandle(self, mapping, self, &task->mapping, FILE_MAP_ALL_ACCESS, FALSE, 0) ||
        !DuplicateHandle(self, done, self, &task->done, SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, 0)) {
        CloseOwned(task->helper); CloseOwned(task->supervisor); CloseOwned(task->mapping); CloseOwned(task->done);
        return false;
    }
    HANDLE thread = CreateThread(nullptr, 0, CleanupFallback, task.get(), 0, nullptr);
    if (!thread) {
        CloseOwned(task->helper); CloseOwned(task->supervisor); CloseOwned(task->mapping); CloseOwned(task->done);
        return false;
    }
    task.release();
    CloseHandle(thread);
    return true;
}
DWORD WINAPI RecoveryWatchdog(void* context) {
    HANDLE finished = static_cast<HANDLE>(context);
    if (WaitForSingleObject(finished, 3000) == WAIT_TIMEOUT)
        TerminateProcess(GetCurrentProcess(), 5); // only this disposable supervisor
    return 0;
}
}

#ifdef PULSE_WITH_SELFTEST
bool NativeDialogFolderLinkRecoverForTest(HWND dialog, HWND band, HWND toolbar, HWND edit,
    LONG stage, const std::wstring& previous, const std::wstring& attempted, HDESK desktop) {
    if (!IsPrivateTestDesktop(desktop) ||
        (GetThreadDesktop(GetCurrentThreadId()) != desktop && !SetThreadDesktop(desktop)) ||
        stage < 1 || stage > 6) return false;
    WindowIdentity identity{};
    if (!DialogIdentity(dialog, identity) || !IsChild(dialog, band) || !SameThread(band, identity)) return false;
    GUID id{};
    wchar_t text[64]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, text, ARRAYSIZE(text))) return false;
    const std::wstring marker = std::wstring(L"Pulse.FolderLink.") + text;
    if (!SetPropW(dialog, marker.c_str(), reinterpret_cast<HANDLE>(1))) return false;
    auto record = std::make_unique<RecoveryRecord>();
    LASTINPUTINFO input{sizeof(input), 0};
    const bool valid = GetLastInputInfo(&input) &&
        !wcscpy_s(record->original_text, previous.c_str()) &&
        !wcscpy_s(record->attempted_text, attempted.c_str());
    if (valid) {
        record->pid = identity.process; record->thread = identity.thread; record->created = identity.process_created;
        record->dialog = identity.window; record->input_tick = input.dwTime;
        record->band = reinterpret_cast<uintptr_t>(band);
        record->toolbar = reinterpret_cast<uintptr_t>(toolbar);
        record->edit = reinterpret_cast<uintptr_t>(edit);
        InterlockedExchange(&record->stage, stage);
        RecoverInterrupted(marker, record.get(), true);
    }
    if (GetPropW(dialog, marker.c_str()) == reinterpret_cast<HANDLE>(1)) RemovePropW(dialog, marker.c_str());
    return valid;
}
#endif

int NativeDialogFolderLinkSupervisor(HANDLE parent, HANDLE helper, HANDLE heartbeat, HANDLE ready,
                                     HANDLE done, const wchar_t* marker) {
    TraceFolderLink(L"supervisor_start");
    const DWORD owner = parent ? GetProcessId(parent) : 0;
    const DWORD worker = helper ? GetProcessId(helper) : 0;
    const std::wstring name = marker ? marker : L"";
    GUID marker_id{};
    DWORD flags = 0;
    if (!owner || !worker || owner == worker || !GetHandleInformation(heartbeat, &flags) ||
        !GetHandleInformation(ready, &flags) || !GetHandleInformation(done, &flags) ||
        WaitForSingleObject(parent, 0) != WAIT_TIMEOUT || WaitForSingleObject(helper, 0) != WAIT_TIMEOUT ||
        !IsActualParent(owner) || !IsChildOf(helper, owner) || !SameExecutable(parent) ||
        !SameExecutable(helper) || !SameSecurity(owner) || !SameSecurity(worker) ||
        !name.starts_with(L"Pulse.FolderLink.") || FAILED(CLSIDFromString(name.c_str() + 17, &marker_id))) {
        TraceFolderLink(L"supervisor_identity_rejected");
        return 2;
    }
    auto* record = static_cast<RecoveryRecord*>(MapViewOfFile(heartbeat, FILE_MAP_ALL_ACCESS, 0, 0,
                                                             sizeof(RecoveryRecord)));
    if (!record) { TraceFolderLink(L"supervisor_mapping_failed", GetLastError()); return 2; }
    record->supervisor_pid = GetCurrentProcessId();
    record->supervisor_created = ProcessCreated(GetCurrentProcess());
    if (!record->supervisor_created || !SetEvent(ready)) {
        TraceFolderLink(L"supervisor_ready_failed", GetLastError()); UnmapViewOfFile(record); return 2;
    }
    TraceFolderLink(L"supervisor_ready");
    // Monitor both handles directly. After parent death its job terminates the
    // helper; if the kernel cannot confirm that within five seconds, retain
    // the marker and exit without touching the live window.
    HANDLE watched[] = {helper, parent};
    DWORD result = WaitForMultipleObjects(ARRAYSIZE(watched), watched, FALSE, INFINITE);
    if (result == WAIT_OBJECT_0 + 1) result = WaitForSingleObject(helper, 5000);
    TraceFolderLink(L"supervisor_helper_wait", result);
    if (result == WAIT_OBJECT_0 && InterlockedCompareExchange(&record->cleanup_claim, 1, 0) == 0) {
        HANDLE finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE watchdog = finished ? CreateThread(nullptr, 0, RecoveryWatchdog, finished, 0, nullptr) : nullptr;
        if (!watchdog) { if (finished) CloseHandle(finished); UnmapViewOfFile(record); return 3; }
        RecoverInterrupted(name, record);
        CleanupMarker(name);
        InterlockedExchange(&record->cleanup_claim, 2);
        SetEvent(done);
        SetEvent(finished);
        WaitForSingleObject(watchdog, 100);
        CloseHandle(watchdog);
        CloseHandle(finished);
    }
    UnmapViewOfFile(record);
    TraceFolderLink(L"supervisor_exit", result);
    return result == WAIT_OBJECT_0 ? 0 : 3;
}

int NativeDialogFolderLinkHelper(HANDLE parent, HANDLE stop_event, HANDLE heartbeat, HANDLE ready, const wchar_t* marker) {
    TraceFolderLink(L"helper_start");
    DWORD flags = 0;
    const DWORD parent_pid = parent ? GetProcessId(parent) : 0;
    const std::wstring marker_value = marker ? marker : L"";
    GUID marker_id{};
    if (!parent_pid || parent_pid == GetCurrentProcessId() ||
        !GetHandleInformation(parent, &flags) || !GetHandleInformation(stop_event, &flags) ||
        !GetHandleInformation(heartbeat, &flags) || !GetHandleInformation(ready, &flags) ||
        WaitForSingleObject(parent, 0) != WAIT_TIMEOUT || WaitForSingleObject(stop_event, 0) != WAIT_TIMEOUT ||
        !IsActualParent(parent_pid) || !SameExecutable(parent) || !SameSecurity(parent_pid) ||
        !marker_value.starts_with(L"Pulse.FolderLink.") ||
        FAILED(CLSIDFromString(marker_value.c_str() + 17, &marker_id))) {
        TraceFolderLink(L"helper_identity_rejected"); return 2;
    }
    auto shared = std::make_shared<NativeDialogFolderLink::Shared>();
    auto* record = static_cast<RecoveryRecord*>(MapViewOfFile(heartbeat, FILE_MAP_WRITE, 0, 0, sizeof(RecoveryRecord)));
    if (!record) { TraceFolderLink(L"helper_mapping_failed", GetLastError()); return 2; }
    HANDLE ready_checks[] = {parent, stop_event, ready};
    const DWORD ready_result = WaitForMultipleObjects(ARRAYSIZE(ready_checks), ready_checks, FALSE, 5000);
    if (ready_result != WAIT_OBJECT_0 + 2) {
        TraceFolderLink(L"helper_ready_failed", ready_result);
        UnmapViewOfFile(record); return 2;
    }
    HANDLE supervisor = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, record->supervisor_pid);
    if (!supervisor || WaitForSingleObject(supervisor, 0) != WAIT_TIMEOUT ||
        !record->supervisor_created || ProcessCreated(supervisor) != record->supervisor_created ||
        !IsChildOf(supervisor, parent_pid) || !SameExecutable(supervisor) || !SameSecurity(record->supervisor_pid) ||
        WaitForSingleObject(parent, 0) != WAIT_TIMEOUT || WaitForSingleObject(stop_event, 0) != WAIT_TIMEOUT) {
        TraceFolderLink(L"helper_supervisor_rejected");
        CloseOwned(supervisor); UnmapViewOfFile(record); return 2;
    }
    volatile LONG64* deadline = &record->deadline;
    shared->owner_pid = parent_pid;
    shared->owner = parent;
    shared->stop_event = stop_event;
    shared->supervisor = supervisor;
    shared->deadline = deadline;
    shared->recovery = record;
    shared->marker = marker_value;
    MSG message{};
    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    HANDLE finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!finished) { TraceFolderLink(L"helper_finished_event_failed", GetLastError()); CloseOwned(supervisor); UnmapViewOfFile(record); return 3; }
    ParentWait wait{parent, stop_event, supervisor, finished, GetCurrentThreadId(), deadline};
    HANDLE waiter = CreateThread(nullptr, 0, WaitForParent, &wait, 0, nullptr);
    if (!waiter) { TraceFolderLink(L"helper_watchdog_failed", GetLastError()); CloseHandle(finished); CloseOwned(supervisor); UnmapViewOfFile(record); return 3; }
    TraceFolderLink(L"helper_ready");
    InterlockedExchange64(deadline, static_cast<LONG64>(GetTickCount64() + 5000));
    ThreadMain(new std::shared_ptr<NativeDialogFolderLink::Shared>(shared));
    SetEvent(finished);
    SetEvent(stop_event);
    WaitForSingleObject(waiter, INFINITE);
    CloseHandle(waiter);
    CloseHandle(finished);
    CloseOwned(supervisor);
    UnmapViewOfFile(record);
    TraceFolderLink(L"helper_exit");
    return 0;
}

NativeDialogFolderLink::NativeDialogFolderLink() {
    TraceFolderLink(L"parent_start");
    GUID marker_id{};
    wchar_t marker_text[64]{};
    if (FAILED(CoCreateGuid(&marker_id)) || !StringFromGUID2(marker_id, marker_text, ARRAYSIZE(marker_text))) {
        TraceFolderLink(L"parent_marker_failed"); return;
    }
    marker_ = std::wstring(L"Pulse.FolderLink.") + marker_text;
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    stop_event_ = CreateEventW(&security, TRUE, FALSE, nullptr);
    ready_event_ = CreateEventW(&security, TRUE, FALSE, nullptr);
    heartbeat_mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0, sizeof(RecoveryRecord), nullptr);
    if (heartbeat_mapping_)
        recovery_view_ = MapViewOfFile(heartbeat_mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RecoveryRecord));
    if (recovery_view_) deadline_ = &static_cast<RecoveryRecord*>(recovery_view_)->deadline;
    HANDLE parent = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, TRUE, GetCurrentProcessId());
    job_ = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!stop_event_ || !ready_event_ || !heartbeat_mapping_ || !deadline_ || !parent || !job_ ||
        !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        TraceFolderLink(L"parent_resources_failed", GetLastError());
        CloseOwned(parent); CloseOwned(stop_event_); CloseOwned(job_); return;
    }
    wchar_t executable[32768]{};
    const DWORD size = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
    if (!size || size >= ARRAYSIZE(executable)) {
        TraceFolderLink(L"parent_executable_failed", GetLastError());
        CloseOwned(parent); CloseOwned(stop_event_); CloseOwned(job_); return;
    }
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
    std::vector<BYTE> storage(bytes);
    auto* attributes = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!bytes || !InitializeProcThreadAttributeList(attributes, 2, 0, &bytes)) {
        TraceFolderLink(L"parent_attributes_failed", GetLastError());
        CloseOwned(parent); CloseOwned(stop_event_); CloseOwned(job_); return;
    }
    HANDLE inherited[] = {parent, stop_event_, heartbeat_mapping_, ready_event_};
    const bool configured = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                       inherited, sizeof(inherited), nullptr, nullptr) &&
        UpdateProcThreadAttribute(attributes, 0, kJobListAttribute, &job_, sizeof(job_), nullptr, nullptr);
    PROCESS_INFORMATION process{};
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    // The helper never reads stdin or writes to the parent's console.
    startup.StartupInfo.hStdInput = nullptr;
    startup.StartupInfo.hStdOutput = nullptr;
    startup.StartupInfo.hStdError = nullptr;
    startup.lpAttributeList = attributes;
    std::wstring command = L"\"" + std::wstring(executable) + L"\" --native-folder-link-helper " +
        std::to_wstring(reinterpret_cast<uintptr_t>(parent)) + L" " +
        std::to_wstring(reinterpret_cast<uintptr_t>(stop_event_)) + L" " +
        std::to_wstring(reinterpret_cast<uintptr_t>(heartbeat_mapping_)) + L" " +
        std::to_wstring(reinterpret_cast<uintptr_t>(ready_event_)) + L" " + marker_;
    const bool created = configured && CreateProcessW(executable, command.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr,
        &startup.StartupInfo, &process);
    DeleteProcThreadAttributeList(attributes);
    if (!created) { TraceFolderLink(L"parent_helper_create_failed", GetLastError()); CloseOwned(parent); CloseOwned(stop_event_); CloseOwned(job_); return; }
    cleanup_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!cleanup_event_ ||
        !StartSupervisor(parent, process.hProcess, heartbeat_mapping_, ready_event_, cleanup_event_, marker_, supervisor_) ||
        !StartFallback(process.hProcess, supervisor_, heartbeat_mapping_, cleanup_event_, marker_) ||
        ResumeThread(process.hThread) == DWORD(-1)) {
        TraceFolderLink(L"parent_supervisor_or_resume_failed", GetLastError());
        TerminateProcess(process.hProcess, 1); // child just created by this instance
        CloseHandle(process.hThread); CloseHandle(process.hProcess);
        CloseOwned(parent); CloseOwned(supervisor_);
        CloseOwned(cleanup_event_); CloseOwned(stop_event_); CloseOwned(job_); return;
    }
    CloseOwned(parent);
    CloseHandle(process.hThread);
    process_ = process.hProcess;
    TraceFolderLink(L"parent_children_started");
}
NativeDialogFolderLink::~NativeDialogFolderLink() {
    if (stop_event_) SetEvent(stop_event_);
    CloseOwned(job_); // kill-on-close ends even a blocked helper
    if (cleanup_event_) WaitForSingleObject(cleanup_event_, 200);
    CloseOwned(cleanup_event_);
    CloseOwned(supervisor_);
    CloseOwned(process_);
    CloseOwned(stop_event_);
    CloseOwned(ready_event_);
    if (recovery_view_) UnmapViewOfFile(recovery_view_);
    CloseOwned(heartbeat_mapping_);
}
bool NativeDialogFolderLink::Stop() noexcept {
    if (!process_) return true;
    if (!stop_started_) {
        stop_started_ = GetTickCount64();
        if (!stop_started_) stop_started_ = 1;
        SetEvent(stop_event_);
    }
    if (WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) {
        if (GetTickCount64() - stop_started_ >= 1000 && job_) {
            TraceFolderLink(L"parent_helper_termination");
            TerminateJobObject(job_, 1);
        }
        return false;
    }
    if (supervisor_ && WaitForSingleObject(supervisor_, 0) != WAIT_OBJECT_0) return false;
    if (cleanup_event_ && WaitForSingleObject(cleanup_event_, 0) != WAIT_OBJECT_0) return false;
    CloseOwned(process_); CloseOwned(stop_event_); CloseOwned(job_);
    CloseOwned(cleanup_event_);
    CloseOwned(supervisor_); CloseOwned(ready_event_);
    return true;
}
bool NativeDialogFolderLink::IsStopping() noexcept {
    if (!stop_started_ && process_ && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
        if (!unexpected_exit_reported_) {
            DWORD code = 0;
            GetExitCodeProcess(process_, &code);
            TraceFolderLink(L"parent_helper_unexpected_exit", code);
            unexpected_exit_reported_ = true;
        }
        // Unexpected exit disables this instance until explicitly restarted;
        // this avoids a process respawn loop after repeated UIA failures.
        // The dedicated cleanup task watches the process handle directly.
        // Keep this failed instance inert until explicit stop/restart.
        return false;
    }
    if (!stop_started_ && deadline_) {
        const LONG64 deadline = InterlockedCompareExchange64(deadline_, 0, 0);
        if (deadline > 0 && GetTickCount64() >= static_cast<ULONGLONG>(deadline)) Stop();
    }
    return stop_started_ != 0;
}
} // namespace pulse::app
