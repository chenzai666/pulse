#pragma once
#include "elevated_transfer.h"
#include <cstdint>
namespace pulse::ops {
struct DeleteProgressSnapshot {
    std::wstring current_item;
    float percent = -1.0f;
    uint64_t completed_items = 0; // confirmed deleted items (files + subdirectories) in this call
};
using DeleteProgressCallback = std::function<void(const DeleteProgressSnapshot&)>;

// STA worker only. Recycle uses ITransferSource::RecycleItem, never DeleteItem.
// Permanent deletion uses IFileOperation. Neither requests elevation or Shell UI.
ShellTransferResult DeleteWithCurrentToken(const std::vector<std::wstring>& sources,
    bool permanent, HWND owner, std::atomic<bool>& cancel, ShellTransferProgress progress = {});
ShellTransferResult DeleteWithCurrentToken(const std::vector<std::wstring>& sources,
    bool permanent, HWND owner, std::atomic<bool>& cancel, DeleteProgressCallback progress);
}
