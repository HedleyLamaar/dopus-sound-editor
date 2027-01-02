#include "viewer/ole_drag_drop.h"

#include <windows.h>
#include <objidl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <memory>
#include <string>
#include <vector>

namespace viewer {

namespace {

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

class OleInitGuard {
public:
    OleInitGuard() noexcept {
        hr_ = ::OleInitialize(nullptr);
        shouldUninit_ = (hr_ == S_OK || hr_ == S_FALSE);
    }

    ~OleInitGuard() noexcept {
        if (shouldUninit_) {
            ::OleUninitialize();
        }
    }

    OleInitGuard(const OleInitGuard&) = delete;
    OleInitGuard& operator=(const OleInitGuard&) = delete;

    [[nodiscard]] bool Succeeded() const noexcept {
        return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT hr_ = E_FAIL;
    bool shouldUninit_ = false;
};

struct PidlDeleter {
    void operator()(PIDLIST_ABSOLUTE pidl) const noexcept {
        if (pidl != nullptr) {
            ::ILFree(pidl);
        }
    }
};

using UniquePidl = std::unique_ptr<ITEMIDLIST_ABSOLUTE, PidlDeleter>;

struct KernelHandleDeleter {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h);
        }
    }
};

using UniqueKernelHandle = std::unique_ptr<void, KernelHandleDeleter>;

[[nodiscard]] std::wstring ToLowerCopy(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] std::wstring GetParentDir(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) {
        return {};
    }
    if (slash == 2 && path.size() >= 3 && path[1] == L':') {
        return std::wstring(path.substr(0, 3));
    }
    return std::wstring(path.substr(0, slash));
}

[[nodiscard]] DragDropTargetKind DetectDropTargetKindAtCursor() noexcept {
    POINT pt{};
    if (!::GetCursorPos(&pt)) {
        return DragDropTargetKind::Unknown;
    }
    HWND hitHwnd = ::WindowFromPoint(pt);
    if (hitHwnd == nullptr) {
        return DragDropTargetKind::Unknown;
    }

    HWND rootHwnd = ::GetAncestor(hitHwnd, GA_ROOT);
    if (rootHwnd == nullptr) {
        rootHwnd = hitHwnd;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(rootHwnd, &pid);
    if (pid != 0) {
        UniqueKernelHandle proc(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
        if (proc) {
            wchar_t exePath[MAX_PATH * 2]{};
            DWORD len = static_cast<DWORD>(std::size(exePath));
            if (::QueryFullProcessImageNameW(proc.get(), 0, exePath, &len)) {
                const std::wstring lower = ToLowerCopy(std::wstring_view(exePath, len));
                if (lower.find(L"ableton live") != std::wstring::npos ||
                    lower.find(L"\\live.exe") != std::wstring::npos) {
                    return DragDropTargetKind::AbletonLive;
                }
                if (lower.find(L"explorer.exe") != std::wstring::npos ||
                    lower.find(L"dopus.exe") != std::wstring::npos) {
                    return DragDropTargetKind::FolderOrDesktop;
                }
            }
        }
    }

    wchar_t cls[128]{};
    if (::GetClassNameW(rootHwnd, cls, static_cast<int>(std::size(cls))) > 0) {
        const std::wstring lowerCls = ToLowerCopy(cls);
        if (lowerCls == L"progman" || lowerCls == L"workerw" ||
            lowerCls == L"cabinetwclass" || lowerCls == L"explorewclass" ||
            lowerCls.find(L"dopus") != std::wstring::npos) {
            return DragDropTargetKind::FolderOrDesktop;
        }
    }

    wchar_t title[256]{};
    if (::GetWindowTextW(rootHwnd, title, static_cast<int>(std::size(title))) > 0) {
        const std::wstring lowerTitle = ToLowerCopy(title);
        if (lowerTitle.find(L"ableton live") != std::wstring::npos) {
            return DragDropTargetKind::AbletonLive;
        }
    }

    return DragDropTargetKind::Unknown;
}

HGLOBAL CreateHDropGlobal(const std::vector<std::wstring>& filePaths) noexcept {
    // DROPFILES header followed by null-separated UTF-16 paths and a final null terminator.
    size_t charCount = 1; // trailing double-null terminator
    for (const auto& path : filePaths) {
        charCount += path.size() + 1;
    }
    const size_t totalBytes = sizeof(DROPFILES) + charCount * sizeof(wchar_t);

    HGLOBAL hMem = ::GlobalAlloc(GHND | GMEM_SHARE, totalBytes);
    if (hMem == nullptr) {
        return nullptr;
    }

    void* ptr = ::GlobalLock(hMem);
    if (ptr == nullptr) {
        ::GlobalFree(hMem);
        return nullptr;
    }

    auto* df = static_cast<DROPFILES*>(ptr);
    df->pFiles = sizeof(DROPFILES);
    df->pt = POINT{0, 0};
    df->fNC = FALSE;
    df->fWide = TRUE;

    auto* dst = reinterpret_cast<wchar_t*>(static_cast<BYTE*>(ptr) + sizeof(DROPFILES));
    size_t offset = 0;
    for (const auto& path : filePaths) {
        if (!path.empty()) {
            std::memcpy(dst + offset, path.data(), path.size() * sizeof(wchar_t));
            offset += path.size();
        }
        dst[offset++] = L'\0';
    }
    dst[offset] = L'\0';

    ::GlobalUnlock(hMem);
    return hMem;
}

HRESULT CopyStgMedium(const FORMATETC& fmt, const STGMEDIUM& src, STGMEDIUM& dst) noexcept {
    std::memset(&dst, 0, sizeof(STGMEDIUM));
    if (src.tymed == TYMED_HGLOBAL && src.hGlobal != nullptr) {
        HGLOBAL dup = static_cast<HGLOBAL>(::OleDuplicateData(src.hGlobal, fmt.cfFormat, GMEM_MOVEABLE | GMEM_SHARE));
        if (dup == nullptr) {
            return E_OUTOFMEMORY;
        }
        dst.tymed = TYMED_HGLOBAL;
        dst.hGlobal = dup;
        dst.pUnkForRelease = nullptr;
        return S_OK;
    }
    return DV_E_TYMED;
}

class FileDropDataObject final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IDataObject> {
public:
    explicit FileDropDataObject(std::vector<std::wstring> filePaths)
        : filePaths_(std::move(filePaths)) {}

    ~FileDropDataObject() override {
        for (auto& entry : extraFormats_) {
            ::ReleaseStgMedium(&entry.medium);
        }
    }

    // IDataObject
    IFACEMETHODIMP GetData(FORMATETC* pFormatEtc, STGMEDIUM* pMedium) override {
        if (pFormatEtc == nullptr || pMedium == nullptr) {
            return E_INVALIDARG;
        }
        std::memset(pMedium, 0, sizeof(STGMEDIUM));

        if (IsHDropFormat(*pFormatEtc)) {
            HGLOBAL hDrop = CreateHDropGlobal(filePaths_);
            if (hDrop == nullptr) {
                return E_OUTOFMEMORY;
            }
            pMedium->tymed = TYMED_HGLOBAL;
            pMedium->hGlobal = hDrop;
            pMedium->pUnkForRelease = nullptr;
            return S_OK;
        }

        for (const auto& entry : extraFormats_) {
            if (MatchesFormat(entry.fmt, *pFormatEtc)) {
                return CopyStgMedium(entry.fmt, entry.medium, *pMedium);
            }
        }

        return DV_E_FORMATETC;
    }

    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP QueryGetData(FORMATETC* pFormatEtc) override {
        if (pFormatEtc == nullptr) {
            return E_INVALIDARG;
        }
        if (IsHDropFormat(*pFormatEtc)) {
            return S_OK;
        }
        for (const auto& entry : extraFormats_) {
            if (MatchesFormat(entry.fmt, *pFormatEtc)) {
                return S_OK;
            }
        }
        return DV_E_FORMATETC;
    }

    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* pFormatEtcOut) override {
        if (pFormatEtcOut != nullptr) {
            pFormatEtcOut->ptd = nullptr;
        }
        return DATA_S_SAMEFORMATETC;
    }

    IFACEMETHODIMP SetData(FORMATETC* pFormatEtc, STGMEDIUM* pMedium, BOOL fRelease) override {
        if (pFormatEtc == nullptr || pMedium == nullptr) {
            return E_INVALIDARG;
        }
        STGMEDIUM stored{};
        if (fRelease) {
            stored = *pMedium;
        } else {
            const HRESULT hr = CopyStgMedium(*pFormatEtc, *pMedium, stored);
            if (FAILED(hr)) {
                return hr;
            }
        }

        for (auto& entry : extraFormats_) {
            if (entry.fmt.cfFormat == pFormatEtc->cfFormat &&
                entry.fmt.dwAspect == pFormatEtc->dwAspect &&
                entry.fmt.lindex == pFormatEtc->lindex) {
                ::ReleaseStgMedium(&entry.medium);
                entry.fmt = *pFormatEtc;
                entry.fmt.ptd = nullptr;
                entry.medium = stored;
                return S_OK;
            }
        }

        StoredFormat entry{};
        entry.fmt = *pFormatEtc;
        entry.fmt.ptd = nullptr;
        entry.medium = stored;
        extraFormats_.push_back(entry);
        return S_OK;
    }

    IFACEMETHODIMP EnumFormatEtc(DWORD dwDirection, IEnumFORMATETC** ppEnumFormatEtc) override {
        if (ppEnumFormatEtc == nullptr) {
            return E_POINTER;
        }
        *ppEnumFormatEtc = nullptr;
        if (dwDirection != DATADIR_GET) {
            return E_NOTIMPL;
        }

        std::vector<FORMATETC> fmts;
        fmts.reserve(1 + extraFormats_.size());
        FORMATETC hdrop{};
        hdrop.cfFormat = CF_HDROP;
        hdrop.ptd = nullptr;
        hdrop.dwAspect = DVASPECT_CONTENT;
        hdrop.lindex = -1;
        hdrop.tymed = TYMED_HGLOBAL;
        fmts.push_back(hdrop);
        for (const auto& entry : extraFormats_) {
            fmts.push_back(entry.fmt);
        }
        return ::SHCreateStdEnumFmtEtc(static_cast<UINT>(fmts.size()), fmts.data(), ppEnumFormatEtc);
    }

    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    IFACEMETHODIMP DUnadvise(DWORD) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

private:
    struct StoredFormat {
        FORMATETC fmt{};
        STGMEDIUM medium{};
    };

    static bool IsHDropFormat(const FORMATETC& fmt) noexcept {
        return fmt.cfFormat == CF_HDROP &&
               (fmt.tymed & TYMED_HGLOBAL) != 0 &&
               (fmt.dwAspect == DVASPECT_CONTENT) &&
               (fmt.lindex == -1 || fmt.lindex == 0);
    }

    static bool MatchesFormat(const FORMATETC& stored, const FORMATETC& req) noexcept {
        return stored.cfFormat == req.cfFormat &&
               (stored.tymed & req.tymed) != 0 &&
               stored.dwAspect == req.dwAspect &&
               (stored.lindex == req.lindex || req.lindex == -1);
    }

    std::vector<std::wstring> filePaths_;
    std::vector<StoredFormat> extraFormats_;
};

class SimpleDropSource final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IDropSource> {
public:
    IFACEMETHODIMP QueryContinueDrag(BOOL fEscapePressed, DWORD grfKeyState) override {
        if (fEscapePressed) {
            return DRAGDROP_S_CANCEL;
        }
        if ((grfKeyState & MK_LBUTTON) == 0) {
            return DRAGDROP_S_DROP;
        }
        return S_OK;
    }

    IFACEMETHODIMP GiveFeedback(DWORD) override {
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }
};

[[nodiscard]] ComPtr<IDataObject> CreateShellDataObjectForFiles(const std::vector<std::wstring>& filePaths) {
    if (filePaths.empty()) {
        return nullptr;
    }

    const std::wstring parentDir = GetParentDir(filePaths.front());
    if (parentDir.empty()) {
        return nullptr;
    }

    for (size_t i = 1; i < filePaths.size(); ++i) {
        if (GetParentDir(filePaths[i]) != parentDir) {
            return nullptr;
        }
    }

    UniquePidl parentPidl(::ILCreateFromPathW(parentDir.c_str()));
    if (!parentPidl) {
        return nullptr;
    }

    std::vector<UniquePidl> itemPidls;
    std::vector<PCUITEMID_CHILD> childPidls;
    itemPidls.reserve(filePaths.size());
    childPidls.reserve(filePaths.size());

    for (const auto& path : filePaths) {
        UniquePidl fullPidl(::ILCreateFromPathW(path.c_str()));
        if (!fullPidl) {
            return nullptr;
        }
        PCUITEMID_CHILD child = ::ILFindLastID(fullPidl.get());
        if (child == nullptr) {
            return nullptr;
        }
        childPidls.push_back(child);
        itemPidls.push_back(std::move(fullPidl));
    }

    ComPtr<IDataObject> dataObject;
    const HRESULT hr = ::SHCreateDataObject(
        parentPidl.get(),
        static_cast<UINT>(childPidls.size()),
        childPidls.data(),
        nullptr,
        IID_PPV_ARGS(&dataObject));
    if (FAILED(hr)) {
        return nullptr;
    }
    return dataObject;
}

} // namespace

DragDropResult StartOleFilesDragDrop(const std::vector<std::wstring>& filePaths, bool copyOnly) {
    DragDropResult result{};
    if (filePaths.empty()) {
        return result;
    }

    OleInitGuard oleInit;
    if (!oleInit.Succeeded()) {
        return result;
    }

    ComPtr<IDataObject> dataObject = CreateShellDataObjectForFiles(filePaths);
    if (!dataObject) {
        dataObject = Make<FileDropDataObject>(filePaths);
    }
    ComPtr<IDropSource> dropSource = Make<SimpleDropSource>();
    if (!dataObject || !dropSource) {
        return result;
    }

    DWORD effect = DROPEFFECT_NONE;
    const DWORD allowedEffects = copyOnly
        ? DROPEFFECT_COPY
        : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
    const HRESULT hr = ::DoDragDrop(
        dataObject.Get(),
        dropSource.Get(),
        allowedEffects,
        &effect);

    if (hr == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE) {
        result.outcome = DragDropOutcome::Dropped;
        result.target = DetectDropTargetKindAtCursor();
        return result;
    }
    if (hr == DRAGDROP_S_CANCEL || hr == DRAGDROP_S_DROP) {
        result.outcome = DragDropOutcome::Cancelled;
        return result;
    }
    result.outcome = DragDropOutcome::Failed;
    return result;
}

DragDropOutcome StartOleFileDragDrop(std::wstring_view filePath) {
    if (filePath.empty()) {
        return DragDropOutcome::Failed;
    }
    std::vector<std::wstring> files;
    files.emplace_back(filePath);
    return StartOleFilesDragDrop(files).outcome;
}

} // namespace viewer
