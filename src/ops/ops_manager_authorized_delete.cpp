#include "ops_manager.h"
#include "elevated_delete.h"
#include "elevated_transfer_client.h"
#include "transfer_rate_estimator.h"
#include "../common/localization.h"
#include "../common/runtime_log.h"
#include <sherrors.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <thread>
#include <vector>

namespace pulse::ops {
namespace {
constexpr ULONGLONG kStatusPublishIntervalMs = 80;

bool HasNonReparseDirectory(const std::vector<std::wstring>& sources) {
    for (const auto& source : sources) {
        const DWORD attrs = GetFileAttributesW(source.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES &&
            (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
            (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
            return true;
        }
    }
    return false;
}

std::wstring ExtendedPath(const std::wstring& path) {
    if (path.starts_with(L"\\\\?\\") || path.starts_with(L"\\??\\")) return path;
    if (path.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + path.substr(2);
    return L"\\\\?\\" + path;
}

std::wstring ExtendedSearchPattern(const std::wstring& dir) {
    std::wstring pattern = ExtendedPath(dir);
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/')
        pattern.push_back(L'\\');
    pattern.push_back(L'*');
    return pattern;
}

std::wstring JoinChildPath(const std::wstring& dir, const wchar_t* name) {
    std::wstring child = dir;
    if (!child.empty() && child.back() != L'\\' && child.back() != L'/')
        child.push_back(L'\\');
    child += name;
    return child;
}

// Mirrors Files' FileSizeCalculator: enumerates non-reparse directory trees
// concurrently in the background while IFileOperation deletes them.
class DeleteItemCounter {
public:
    ~DeleteItemCounter() { Stop(); }

    void Start(const std::vector<std::wstring>& sources) {
        Stop();
        min_items_.store(static_cast<uint64_t>(sources.size()), std::memory_order_relaxed);
        counted_items_.store(0, std::memory_order_relaxed);
        completed_.store(false, std::memory_order_release);
        cancel_.store(false, std::memory_order_release);
        active_.store(true, std::memory_order_release);
        worker_ = std::thread([this, sources] { Run(sources); });
    }

    void Stop() {
        cancel_.store(true, std::memory_order_release);
        if (worker_.joinable()) worker_.join();
    }

    bool Active() const noexcept { return active_.load(std::memory_order_acquire); }
    bool Completed() const noexcept { return completed_.load(std::memory_order_acquire); }
    uint64_t Count() const noexcept {
        return (std::max)(counted_items_.load(std::memory_order_relaxed),
                          min_items_.load(std::memory_order_relaxed));
    }

private:
    void Run(const std::vector<std::wstring>& sources) {
        std::deque<std::wstring> queue;
        for (const auto& source : sources) {
            if (cancel_.load(std::memory_order_relaxed)) return;
            const DWORD attrs = GetFileAttributesW(ExtendedPath(source).c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES ||
                (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                counted_items_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            queue.push_back(source);
            while (!queue.empty() && !cancel_.load(std::memory_order_relaxed)) {
                std::wstring dir = std::move(queue.front());
                queue.pop_front();
                WIN32_FIND_DATAW data{};
                const HANDLE find = FindFirstFileExW(
                    ExtendedSearchPattern(dir).c_str(), FindExInfoBasic, &data,
                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (find == INVALID_HANDLE_VALUE) {
                    counted_items_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                bool has_children = false;
                do {
                    if (data.cFileName[0] == L'.' &&
                        (data.cFileName[1] == L'\0' ||
                         (data.cFileName[1] == L'.' && data.cFileName[2] == L'\0'))) {
                        continue;
                    }
                    has_children = true;
                    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                        (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
                        queue.push_back(JoinChildPath(dir, data.cFileName));
                    } else {
                        counted_items_.fetch_add(1, std::memory_order_relaxed);
                    }
                } while (!cancel_.load(std::memory_order_relaxed) && FindNextFileW(find, &data));
                FindClose(find);
                if (!has_children && !cancel_.load(std::memory_order_relaxed))
                    counted_items_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (!cancel_.load(std::memory_order_relaxed))
            completed_.store(true, std::memory_order_release);
    }

    std::atomic<uint64_t> counted_items_{0};
    std::atomic<uint64_t> min_items_{0};
    std::atomic<bool> completed_{false};
    std::atomic<bool> cancel_{false};
    std::atomic<bool> active_{false};
    std::thread worker_;
};
bool PermissionFailure(HRESULT hr) {
    return hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_PRIVILEGE_NOT_HELD) ||
        hr == HRESULT_FROM_WIN32(ERROR_ELEVATION_REQUIRED) ||
        hr == static_cast<HRESULT>(0x80270021L) || hr == static_cast<HRESULT>(0x80270022L);
}
// Localized text for the failures users actually hit; the elevated helper
// has no localization and FormatMessage knows nothing about COPYENGINE_E_*.
std::wstring KnownDeleteError(HRESULT hr) {
    switch (static_cast<uint32_t>(hr)) {
    case 0x80070005u:  // E_ACCESSDENIED
    case 0x80270021u:  // COPYENGINE_E_ACCESS_DENIED_SRC
    case 0x80270022u:  // COPYENGINE_E_ACCESS_DENIED_DEST
        return l10n::Pick(L"访问被拒绝。该项目可能受系统保护、权限设置不允许删除，或正被其他程序使用。",
                          L"Access denied. The item may be protected, its permissions may not allow deletion, or another program may be using it.");
    case 0x80070020u:  // ERROR_SHARING_VIOLATION
    case 0x80070021u:  // ERROR_LOCK_VIOLATION
    case 0x80270027u:  // COPYENGINE_E_SHARING_VIOLATION_SRC
    case 0x80270028u:  // COPYENGINE_E_SHARING_VIOLATION_DEST
        return l10n::Pick(L"该项目正被其他程序使用。关闭相关程序后重试。",
                          L"The item is in use by another program. Close it and try again.");
    case static_cast<uint32_t>(COPYENGINE_E_RECYCLE_BIN_NOT_FOUND):
        return l10n::Pick(L"此位置无法安全地移到回收站，项目未被删除。",
                          L"This location cannot be safely sent to the Recycle Bin. The item was not deleted.");
    default:
        return {};
    }
}
std::wstring DeleteError(const ShellTransferResult& result) {
    if (auto known = KnownDeleteError(result.hr); !known.empty()) return known;
    if (!result.error.empty()) return result.error;
    if (result.hr == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        return l10n::Pick(L"未获得管理员权限。可以重试授权，或跳过当前项。",
                         L"Administrator permission was not granted. Retry or skip this item.");
    wchar_t* text = nullptr;
    std::wstring error;
    if (FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(result.hr), 0,
            reinterpret_cast<LPWSTR>(&text), 0, nullptr) && text) error = text;
    if (text) LocalFree(text);
    if (!error.empty()) return error;
    wchar_t code[16];
    swprintf_s(code, L"0x%08X", static_cast<unsigned>(result.hr));
    return std::wstring(l10n::Pick(L"无法删除当前项（错误 ", L"Could not delete this item (error ")) + code +
           l10n::Pick(L"）。", L").");
}
}

void OpsManager::RunAuthorizedDelete(const OpRequest& req, uint64_t task_id) {
    transfer_cancel_.store(shell_cancel_requested_.load());
    transfer_pause_.store(false);
    transfer_active_.store(true);
    SetStatus([](OpStatus& status) { status.can_pause = false; });
    const bool permanent = req.type == OpType::RealDelete;
    std::vector<std::wstring> completed;
    size_t skipped = 0;
    HRESULT failure = S_OK;
    std::wstring error;
    bool defer_authorization = false;
    std::wstring authorization_error;
    const auto started = GetTickCount64();
    TransferRateEstimator rate;
    rate.SetEtaFloor(0.0);
    rate.Reset(started, 0);
    DeleteItemCounter counter;
    if (permanent && HasNonReparseDirectory(req.sources))
        counter.Start(req.sources);
    const bool deep_counting = counter.Active();
    uint64_t prior_deleted_items = 0;
    uint64_t current_source_deleted_items = 0;
    float max_task_percent = -1.0f;
    ULONGLONG last_status_publish = 0;
    for (size_t source_index = 0; source_index < req.sources.size(); ++source_index) {
        const auto& source = req.sources[source_index];
        if (transfer_cancel_.load()) break;
        current_source_deleted_items = 0;
        SetStatus([&](OpStatus& status) {
            status.current_item = source;
            status.last_error.clear();
            status.phase = OpPhase::Running;
            if (deep_counting) {
                const uint64_t discovered = counter.Count();
                status.total_items = (std::max)(discovered, prior_deleted_items + 1);
            }
        });
        // After "Retry", stay on the authorization view until the attempt
        // actually deletes something or ends; the helper's "ready" signal and
        // its initial 0% progress otherwise flash the progress/estimate view
        // just before the same error brings the authorization view back.
        bool retrying = false;
        ElevatedTransferCallbacks callbacks;
        callbacks.authorization = [&](bool awaiting) {
            if (retrying && !awaiting) return;
            SetStatus([&](OpStatus& status) {
                status.authorization = awaiting ? AuthorizationState::Requesting : AuthorizationState::None;
                status.authorization_retrying = false;
                status.summary = awaiting
                    ? l10n::Pick(L"正在请求管理员授权…", L"Requesting administrator permission…")
                    : l10n::Pick(L"正在删除…", L"Deleting…");
            });
        };
        auto publish_progress = [&](const std::wstring& item, float shell_percent,
                                    uint64_t source_deleted_items, bool from_elevated,
                                    bool force_publish) {
            bool left_retrying = false;
            if (retrying) {
                if (!force_publish && shell_percent <= 0 && source_deleted_items == 0) return;
                retrying = false;
                left_retrying = true;
            }
            const ULONGLONG now = GetTickCount64();
            if (!force_publish && !left_retrying && last_status_publish != 0 &&
                now - last_status_publish < kStatusPublishIntervalMs) {
                return;
            }
            last_status_publish = now;
            const uint64_t done_items = (deep_counting && !from_elevated)
                ? (prior_deleted_items + source_deleted_items)
                : static_cast<uint64_t>(completed.size());
            const bool more_sources_pending = !force_publish || (source_index + 1 < req.sources.size());
            uint64_t total_items = 0;
            if (deep_counting) {
                const uint64_t discovered = counter.Count();
                total_items = (std::max)(discovered, more_sources_pending ? done_items + 1 : done_items);
            } else {
                total_items = req.sources.size() > skipped
                    ? static_cast<uint64_t>(req.sources.size() - skipped) : 0;
            }
            float computed_percent = -1.0f;
            if (deep_counting && counter.Completed() && total_items > 0 && done_items > 0) {
                computed_percent = static_cast<float>(std::clamp(
                    static_cast<double>(done_items) * 100.0 / static_cast<double>(total_items),
                    0.0, 99.5));
            } else if (shell_percent >= 0.0f && req.sources.size() > skipped) {
                const double remaining_sources = static_cast<double>(req.sources.size() - skipped);
                const double source_frac = std::clamp(static_cast<double>(shell_percent), 0.0, 100.0) / 100.0;
                computed_percent = static_cast<float>(std::clamp(
                    ((static_cast<double>(completed.size()) + source_frac) / remaining_sources) * 100.0,
                    0.0, 99.5));
            }
            if (computed_percent >= 0.0f)
                max_task_percent = (std::max)(max_task_percent, computed_percent);
            rate.Observe(now, done_items, total_items);
            SetStatus([&](OpStatus& status) {
                status.authorization = AuthorizationState::None;
                status.authorization_retrying = false;
                status.current_item = item.empty() ? source : item;
                status.total_items = total_items;
                status.completed_items = (std::min)(done_items, total_items);
                status.percent = max_task_percent;
                status.items_per_second = rate.speed();
                status.peak_items_per_second = (std::max)(status.peak_items_per_second,
                                                        status.items_per_second);
                status.eta_seconds = (!deep_counting || counter.Completed())
                    ? rate.eta_seconds() : 0;
                status.speed_basis = (done_items > 0 || max_task_percent >= 0.0f)
                    ? OpSpeedBasis::Items : SpeedBasisFor(req.type);
                if (deep_counting && total_items > 1) {
                    status.summary = l10n::Pick(L"正在删除 ", L"Deleting ") +
                        std::to_wstring(total_items) + l10n::Pick(L" 个项目", L" items");
                }
            });
        };
        auto token_progress = [&](const DeleteProgressSnapshot& snap) {
            current_source_deleted_items = (std::max)(current_source_deleted_items, snap.completed_items);
            publish_progress(snap.current_item, snap.percent, current_source_deleted_items, false, false);
        };
        callbacks.progress = [&](const OpStatus& status) {
            publish_progress(status.current_item, status.percent, 0, true, false);
        };
        bool authorized = NeedsShellTransfer({source}, L"", true);
        ShellTransferResult result;
        for (;;) {
            if (authorized && defer_authorization) {
                const auto choice = WaitForAuthorization(task_id, authorization_error, source);
                if (choice == AuthorizationChoice::Cancel) break;
                if (choice == AuthorizationChoice::Skip) { ++skipped; result = ShellTransferResult{}; break; }
                defer_authorization = false;
            }
            result = authorized
                ? DeleteWithElevatedHelper({source}, permanent, UiWindow(), transfer_cancel_, callbacks)
                : DeleteWithCurrentToken({source}, permanent, UiWindow(), transfer_cancel_, token_progress);
            if (!authorized && !result.mutated && PermissionFailure(result.hr) && !transfer_cancel_.load()) {
                authorized = true;
                continue;
            }
            if (SUCCEEDED(result.hr) || result.mutated || transfer_cancel_.load() || !authorized) break;
            authorization_error = DeleteError(result);
            const auto choice = WaitForAuthorization(task_id, authorization_error, source);
            if (choice == AuthorizationChoice::Retry) { retrying = true; continue; }
            if (choice == AuthorizationChoice::Skip) {
                ++skipped;
                defer_authorization = true;
                result = ShellTransferResult{};
            }
            break;
        }
        completed.insert(completed.end(), result.sources.begin(), result.sources.end());
        if (!result.sources.empty()) {
            prior_deleted_items += deep_counting
                ? (std::max)(current_source_deleted_items, static_cast<uint64_t>(result.sources.size()))
                : static_cast<uint64_t>(result.sources.size());
        }
        current_source_deleted_items = 0;
        publish_progress(source, -1.0f, 0, authorized, true);
        if (result.mutated && (FAILED(result.hr) || result.cancelled)) {
        CompletedOperation refresh;
        refresh.task_id = task_id;
            refresh.type = req.type;
            refresh.sources = {source};
            refresh.refresh_only = true;
            std::lock_guard lock(mutex_);
            completions_.push_back(std::move(refresh));
        }
        if (result.cancelled && !PermissionFailure(result.hr)) transfer_cancel_.store(true);
        if (FAILED(result.hr)) { failure = result.hr; error = DeleteError(result); break; }
    }
    if (!completed.empty()) {
        OpRequest finished = req;
        finished.sources = completed;
        PushUndo(finished, task_id);
    }
    counter.Stop();
    const bool cancelled = transfer_cancel_.load();
    const auto lock_report = FAILED(failure) && !cancelled ? ProbeLock(req, task_id, failure, error) : LockReport{};
    diagnostics::runtime::Event("file_delete_result", {{"task", task_id}, {"permanent", permanent},
        {"hresult", static_cast<uint32_t>(failure)}, {"cancelled", cancelled},
        {"completed", completed.size()}, {"skipped", skipped}, {"elapsed_ms", GetTickCount64() - started}});
    SetStatus([&](OpStatus& status) {
        status.active = false;
        status.authorization = AuthorizationState::None;
        status.can_skip_authorization = false;
        status.can_pause = false;
        ++status.completed_ops;
        const uint64_t final_items = deep_counting
            ? (std::max)(prior_deleted_items, static_cast<uint64_t>(completed.size()))
            : static_cast<uint64_t>(completed.size());
        status.bytes_per_second = 0;
        status.items_per_second = 0;
        status.eta_seconds = 0;
        status.locked_path = lock_report.path;
        status.lock_owners = lock_report.owners;
        if (cancelled || FAILED(failure)) {
            if (deep_counting) {
                status.total_items = (std::max)(counter.Count(), final_items);
                status.completed_items = (std::min)(final_items, status.total_items);
            } else {
                status.completed_items = final_items;
            }
            status.phase = OpPhase::Failed;
            status.last_error = cancelled ? l10n::Pick(L"已取消", L"Canceled") : error;
            status.summary = status.last_error;
        } else {
            if (deep_counting) status.total_items = final_items;
            status.completed_items = final_items;
            status.phase = OpPhase::Completed;
            status.percent = 100.0f;
            status.last_error.clear();
            status.summary = skipped ? l10n::Pick(L"删除结束，已跳过 ", L"Deletion finished; skipped ") + std::to_wstring(skipped)
                                     : l10n::Pick(L"删除完成", L"Deletion completed");
        }
    });
    transfer_active_.store(false);
}
}
