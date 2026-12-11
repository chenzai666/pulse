#include "elevated_delete.h"
#include "../common/path_utils.h"
#include <shobjidl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <sherrors.h>
#include <wrl/client.h>
#include <new>

namespace pulse::ops {
namespace {
using Microsoft::WRL::ComPtr;
constexpr HRESULT kCancelled = HRESULT_FROM_WIN32(ERROR_CANCELLED);
constexpr ULONGLONG kDeleteProgressIntervalMs = 80;
std::wstring ItemPath(IShellItem* item) {
    PWSTR raw = nullptr;
    if (!item || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw))) return {};
    std::wstring path;
    try { if (raw) path = raw; }
    catch (...) { CoTaskMemFree(raw); throw; }
    CoTaskMemFree(raw); return path;
}
bool Missing(const std::wstring& item) {
    if (GetFileAttributesW(item.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}
std::wstring ErrorText(HRESULT hr) {
    PWSTR text = nullptr;
    const DWORD count = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(hr), 0, reinterpret_cast<LPWSTR>(&text), 0, nullptr);
    std::wstring message;
    if (count && text) message.assign(text, count);
    if (text) LocalFree(text);
    // No system text (e.g. COPYENGINE_E_*): leave it empty so the UI side can
    // describe the HRESULT in the user's language.
    return message;
}
// RecycleItem has a recycle-only contract. Unlike a generic DeleteItem request,
// failure is never interpreted here as permission to invoke permanent deletion.
class RecycleSink final : public ITransferAdviseSink {
public:
    RecycleSink(const std::wstring& source, std::atomic<bool>& cancel, const DeleteProgressCallback& progress)
        : source_(source), cancel_(cancel), progress_(progress) {}
    HRESULT failure = S_OK;
    IFACEMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_ITransferAdviseSink) return E_NOINTERFACE;
        *out = static_cast<ITransferAdviseSink*>(this); AddRef(); return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    IFACEMETHODIMP_(ULONG) Release() override { const ULONG refs = --refs_; if (!refs) delete this; return refs; }
    IFACEMETHODIMP UpdateProgress(ULONGLONG done, ULONGLONG total, int, int, int, int) override {
        try {
            if (progress_) {
                const ULONGLONG now = GetTickCount64();
                if (last_emit_tick_ == 0 || now - last_emit_tick_ >= kDeleteProgressIntervalMs) {
                    last_emit_tick_ = now;
                    const float pct = total
                        ? static_cast<float>(100.0 * static_cast<double>(done) / static_cast<double>(total))
                        : -1.0f;
                    progress_(DeleteProgressSnapshot{source_, pct, 0});
                }
            }
        }
        catch (...) { return Fail(E_FAIL); }
        return cancel_.load() ? kCancelled : S_OK;
    }
    IFACEMETHODIMP UpdateTransferState(TRANSFER_ADVISE_STATE) override { return cancel_.load() ? kCancelled : S_OK; }
    IFACEMETHODIMP ConfirmOverwrite(IShellItem*, IShellItem*, LPCWSTR) override { return Fail(E_ACCESSDENIED); }
    IFACEMETHODIMP ConfirmEncryptionLoss(IShellItem*) override { return Fail(E_ACCESSDENIED); }
    IFACEMETHODIMP FileFailure(IShellItem*, LPCWSTR, HRESULT hr, LPWSTR, ULONG) override { return Fail(hr); }
    IFACEMETHODIMP SubStreamFailure(IShellItem*, LPCWSTR, HRESULT hr) override { return Fail(hr); }
    IFACEMETHODIMP PropertyFailure(IShellItem*, const PROPERTYKEY*, HRESULT hr) override { return Fail(hr); }
private:
    HRESULT Fail(HRESULT hr) { if (SUCCEEDED(hr)) hr = E_FAIL; if (SUCCEEDED(failure)) failure = hr; return hr; }
    std::atomic<ULONG> refs_{1};
    const std::wstring& source_;
    std::atomic<bool>& cancel_;
    const DeleteProgressCallback& progress_;
    ULONGLONG last_emit_tick_ = 0;
};
HRESULT RecycleOnly(const std::wstring& source, std::atomic<bool>& cancel,
                    ShellTransferResult& result, const DeleteProgressCallback& progress) {
    ComPtr<IShellItem> item, parent, bin;
    HRESULT hr = SHCreateItemFromParsingName(path::StripExtendedPathPrefix(source).c_str(), nullptr, IID_PPV_ARGS(&item));
    if (FAILED(hr)) return hr;
    hr = item->GetParent(&parent);
    if (FAILED(hr)) return hr;
    ComPtr<ITransferSource> transfer;
    hr = parent->BindToHandler(nullptr, BHID_Transfer, IID_PPV_ARGS(&transfer));
    if (FAILED(hr)) return hr;
    hr = SHGetKnownFolderItem(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&bin));
    if (FAILED(hr)) return hr;
    ComPtr<RecycleSink> sink;
    sink.Attach(new (std::nothrow) RecycleSink(source, cancel, progress));
    if (!sink) return E_OUTOFMEMORY;
    DWORD cookie = 0;
    hr = transfer->Advise(sink.Get(), &cookie);
    if (FAILED(hr)) return hr;
    ComPtr<IShellItem> recycled;
    bool attempted = false;
    if (cancel.load()) hr = kCancelled;
    else {
        if (progress) progress(DeleteProgressSnapshot{source, -1.0f, 0});
        if (cancel.load()) hr = kCancelled;
        else {
            attempted = true;
            hr = transfer->RecycleItem(item.Get(), bin.Get(), TSF_NORMAL, &recycled);
        }
    }
    transfer->Unadvise(cookie);
    const DWORD attributes = GetFileAttributesW(source.c_str());
    const DWORD source_error = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    const bool missing = attributes == INVALID_FILE_ATTRIBUTES &&
        (source_error == ERROR_FILE_NOT_FOUND || source_error == ERROR_PATH_NOT_FOUND);
    // A returned recycled object proves a change even if the original path was
    // recreated concurrently. Unknown source state after the call cannot be
    // treated as proof of no mutation and must not enable replay.
    if (recycled || (attempted && attributes == INVALID_FILE_ATTRIBUTES)) result.mutated = true;
    if ((hr == S_OK || hr == COPYENGINE_S_DONT_PROCESS_CHILDREN) && recycled && missing) {
        result.sources.push_back(source);
        const HRESULT outcome = FAILED(sink->failure) ? sink->failure : S_OK;
        if (SUCCEEDED(outcome) && progress) progress(DeleteProgressSnapshot{source, 100.0f, 1});
        return outcome;
    }
    if (FAILED(hr)) return hr;
    if (FAILED(sink->failure)) return sink->failure;
    // Skipped/pending results and a missing output object are not completion.
    return E_FAIL;
}
class DeleteSink final : public IFileOperationProgressSink {
public:
    DeleteSink(const std::wstring& original, IShellItem* root_item, std::atomic<bool>& cancel,
               ShellTransferResult& result, const DeleteProgressCallback& progress)
        : original_(original), root_item_(root_item), cancel_(cancel), result_(result), progress_(progress) {
        const DWORD attributes = GetFileAttributesW(original.c_str());
        directory_ = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        canonical_original_ = ItemPath(root_item);
        if (canonical_original_.empty())
            canonical_original_ = path::StripExtendedPathPrefix(original_);
        if (root_item_) root_item_->QueryInterface(IID_PPV_ARGS(&root_identity_));
    }
    bool DeferredDirectory() const { return deferred_directory_; }
    uint64_t DeletedItems() const noexcept { return deleted_items_; }
    IFACEMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_IFileOperationProgressSink) return E_NOINTERFACE;
        *out = static_cast<IFileOperationProgressSink*>(this); AddRef(); return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    IFACEMETHODIMP_(ULONG) Release() override { const ULONG refs = --refs_; if (!refs) delete this; return refs; }
    HRESULT Cancel() const { return cancel_.load() ? kCancelled : S_OK; }
    IFACEMETHODIMP StartOperations() override { return Cancel(); }
    IFACEMETHODIMP FinishOperations(HRESULT hr) override {
        NoteFailure(hr);
        try {
            if (deleted_items_ > 0 || last_percent_ >= 0.0f) EmitProgress(true);
        } catch (...) { NoteFailure(E_FAIL); }
        return S_OK;
    }
    IFACEMETHODIMP PreDeleteItem(DWORD, IShellItem* item) override {
        if (FAILED(Cancel())) return kCancelled;
        try {
            current_ = ItemPath(item);
            if (!root_identity_ && IsRoot(item, current_))
                item->QueryInterface(IID_PPV_ARGS(&root_identity_));
            EmitProgress(last_emit_tick_ == 0);
        } catch (...) { NoteFailure(E_OUTOFMEMORY); return E_OUTOFMEMORY; }
        return Cancel();
    }
    IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem* item, HRESULT hr, IShellItem*) override {
        NoteFailure(hr);
        try {
            const auto from = ItemPath(item);
            const bool root = IsRoot(item, from);
            // The filesystem provider reports NOT_HANDLED for a directory
            // before deleting its children. It is not a completion callback;
            // only the final successful operation plus absence can confirm it.
            if (directory_ && root && hr == COPYENGINE_S_NOT_HANDLED)
                deferred_directory_ = true;
            // Ignore skip/pending codes; only actual delete completion counts.
            const bool completed_status = hr == S_OK || hr == COPYENGINE_S_DONT_PROCESS_CHILDREN;
            if (completed_status) {
                result_.mutated = true;
                ++deleted_items_;
                if (!from.empty()) current_ = from;
                if (root && Missing(original_)) {
                    if (result_.sources.empty() || result_.sources.back() != original_)
                        result_.sources.push_back(original_);
                }
                EmitProgress(false);
            }
        } catch (...) { NoteFailure(E_OUTOFMEMORY); return E_OUTOFMEMORY; }
        return Cancel();
    }
    IFACEMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return E_ACCESSDENIED; }
    IFACEMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return E_ACCESSDENIED; }
    IFACEMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return E_ACCESSDENIED; }
    IFACEMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return E_ACCESSDENIED; }
    IFACEMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return E_ACCESSDENIED; }
    IFACEMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return E_ACCESSDENIED; }
    IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return E_ACCESSDENIED; }
    IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return E_ACCESSDENIED; }
    IFACEMETHODIMP UpdateProgress(UINT total, UINT done) override {
        try {
            if (total > 0)
                last_percent_ = static_cast<float>(100.0 * static_cast<double>(done) / static_cast<double>(total));
            EmitProgress(false);
        }
        catch (...) { NoteFailure(E_FAIL); return E_FAIL; }
        return Cancel();
    }
    IFACEMETHODIMP ResetTimer() override { return S_OK; }
    IFACEMETHODIMP PauseTimer() override { return S_OK; }
    IFACEMETHODIMP ResumeTimer() override { return S_OK; }
private:
    void NoteFailure(HRESULT hr) { if (FAILED(hr) && SUCCEEDED(result_.hr)) result_.hr = hr; }
    bool IsRoot(IShellItem* item, const std::wstring& item_path) const {
        if (!item_path.empty() &&
            (path::EqualInsensitive(path::StripExtendedPathPrefix(original_), item_path) ||
             path::EqualInsensitive(canonical_original_, item_path))) {
            return true;
        }
        if (!item) return false;
        ComPtr<IUnknown> identity;
        if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&identity))) &&
            root_identity_ && identity.Get() == root_identity_.Get()) {
            return true;
        }
        int order = 1;
        return root_item_ && SUCCEEDED(root_item_->Compare(item, SICHINT_CANONICAL, &order)) && order == 0;
    }
    void EmitProgress(bool force) {
        if (!progress_) return;
        const ULONGLONG now = GetTickCount64();
        if (!force && last_emit_tick_ != 0 && now - last_emit_tick_ < kDeleteProgressIntervalMs) return;
        last_emit_tick_ = now;
        progress_(DeleteProgressSnapshot{current_, last_percent_, deleted_items_});
    }
    std::atomic<ULONG> refs_{1};
    const std::wstring& original_;
    std::wstring canonical_original_;
    ComPtr<IShellItem> root_item_;
    bool directory_ = false;
    bool deferred_directory_ = false;
    std::atomic<bool>& cancel_;
    ShellTransferResult& result_;
    const DeleteProgressCallback& progress_;
    std::wstring current_;
    ComPtr<IUnknown> root_identity_;
    uint64_t deleted_items_ = 0;
    float last_percent_ = -1.0f;
    ULONGLONG last_emit_tick_ = 0;
};
}
ShellTransferResult DeleteWithCurrentToken(const std::vector<std::wstring>& sources,
    bool permanent, HWND owner, std::atomic<bool>& cancel, DeleteProgressCallback progress) {
    ShellTransferResult result;
    for (const auto& source : sources) {
        if (cancel.load()) { result.hr = kCancelled; result.cancelled = true; break; }
        if (!permanent) {
            const auto plain = path::StripExtendedPathPrefix(source);
            wchar_t volume[32768]{};
            if (plain.starts_with(L"\\\\")) {
                result.hr = COPYENGINE_E_RECYCLE_BIN_NOT_FOUND;
                result.error = L"This location cannot be safely sent to the Recycle Bin. The item was not deleted.";
                break;
            }
            if (!GetVolumePathNameW(source.c_str(), volume, 32768)) {
                result.hr = HRESULT_FROM_WIN32(GetLastError());
                break;
            }
            if (GetDriveTypeW(volume) != DRIVE_FIXED) {
                result.hr = COPYENGINE_E_RECYCLE_BIN_NOT_FOUND;
                result.error = L"This location cannot be safely sent to the Recycle Bin. The item was not deleted.";
                break;
            }
            result.hr = RecycleOnly(source, cancel, result, progress);
            result.cancelled = cancel.load() || result.hr == kCancelled || result.hr == E_ABORT || result.hr == COPYENGINE_E_USER_CANCELLED;
            if (result.cancelled && SUCCEEDED(result.hr)) result.hr = kCancelled;
            if (FAILED(result.hr) || result.cancelled) break;
            continue;
        }
        ComPtr<IFileOperation> operation;
        result.hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&operation));
        if (FAILED(result.hr)) break;
        result.hr = operation->SetOwnerWindow(owner);
        if (FAILED(result.hr)) break;
        result.hr = operation->SetOperationFlags(FOF_NO_UI | FOF_NO_CONNECTED_ELEMENTS | FOFX_EARLYFAILURE | FOFX_NOCOPYHOOKS);
        if (FAILED(result.hr)) break;
        ComPtr<IShellItem> item;
        result.hr = SHCreateItemFromParsingName(path::StripExtendedPathPrefix(source).c_str(), nullptr, IID_PPV_ARGS(&item));
        if (FAILED(result.hr)) break;
        ComPtr<DeleteSink> sink;
        sink.Attach(new (std::nothrow) DeleteSink(source, item.Get(), cancel, result, progress));
        if (!sink) { result.hr = E_OUTOFMEMORY; break; }
        DWORD cookie = 0;
        result.hr = operation->Advise(sink.Get(), &cookie);
        if (FAILED(result.hr)) break;
        result.hr = operation->DeleteItem(item.Get(), nullptr);
        if (SUCCEEDED(result.hr)) {
            const HRESULT performed = operation->PerformOperations();
            if (FAILED(performed) && SUCCEEDED(result.hr)) result.hr = performed;
            BOOL aborted = FALSE;
            const HRESULT queried = operation->GetAnyOperationsAborted(&aborted);
            if (FAILED(queried) && SUCCEEDED(result.hr)) result.hr = queried;
            if (aborted && SUCCEEDED(result.hr)) result.hr = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
            const bool source_missing = Missing(source);
            if (source_missing) result.mutated = true;
            if (SUCCEEDED(result.hr) && !aborted && sink->DeferredDirectory() && source_missing &&
                (result.sources.empty() || result.sources.back() != source)) {
                result.sources.push_back(source);
                if (sink->DeletedItems() == 0 && progress)
                    progress(DeleteProgressSnapshot{source, 100.0f, 1});
            }
        }
        operation->Unadvise(cookie);
        result.cancelled = cancel.load() || result.hr == kCancelled || result.hr == E_ABORT || result.hr == COPYENGINE_E_USER_CANCELLED;
        if (result.cancelled && SUCCEEDED(result.hr)) result.hr = kCancelled;
        if (FAILED(result.hr) || result.cancelled) break;
        if (result.sources.empty() || result.sources.back() != source) {
            // No completion callback must never become a fabricated success.
            result.hr = E_FAIL; break;
        }
    }
    if (FAILED(result.hr) && !result.cancelled && result.error.empty()) result.error = ErrorText(result.hr);
    return result;
}
ShellTransferResult DeleteWithCurrentToken(const std::vector<std::wstring>& sources,
    bool permanent, HWND owner, std::atomic<bool>& cancel, ShellTransferProgress progress) {
    DeleteProgressCallback forwarded;
    if (progress) {
        forwarded = [cb = std::move(progress)](const DeleteProgressSnapshot& snap) {
            cb(snap.current_item, snap.percent);
        };
    }
    return DeleteWithCurrentToken(sources, permanent, owner, cancel, std::move(forwarded));
}
}
