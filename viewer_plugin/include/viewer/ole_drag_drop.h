#pragma once

#include <string_view>

namespace viewer {

enum class DragDropOutcome {
    Dropped,
    Cancelled,
    Failed
};

// Initiates a standard Windows OLE Drag-and-Drop operation (CF_HDROP via IDataObject + IDropSource)
// for a single file on disk so it can be dropped directly onto an Ableton Live 12 Audio Track,
// Simpler, Drum Rack pad, or any Directory Opus lister folder.
[[nodiscard]] DragDropOutcome StartOleFileDragDrop(std::wstring_view filePath);

} // namespace viewer
