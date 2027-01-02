#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace viewer {

enum class DragDropOutcome {
    Dropped,
    Cancelled,
    Failed
};

enum class DragDropTargetKind {
    Unknown,
    AbletonLive,
    FolderOrDesktop
};

struct DragDropResult {
    DragDropOutcome outcome = DragDropOutcome::Failed;
    DragDropTargetKind target = DragDropTargetKind::Unknown;
};

// Initiates a standard Windows OLE Drag-and-Drop operation (Shell IDataObject / CF_HDROP)
// for one or more files on disk so they can be dropped onto Ableton Live 12 (Arrangement
// or Session view), Desktop, Windows Explorer, or Directory Opus lister folders.
[[nodiscard]] DragDropResult StartOleFilesDragDrop(
    const std::vector<std::wstring>& filePaths,
    bool copyOnly = false);

// Convenience single-file wrapper.
[[nodiscard]] DragDropOutcome StartOleFileDragDrop(std::wstring_view filePath);

} // namespace viewer
