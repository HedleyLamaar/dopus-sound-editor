#include "viewer/ole_drag_drop.h"

#include <windows.h>
#include <objidl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <cstring>
#include <string>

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

HGLOBAL CreateHDropGlobal(std::wstring_view filePath) noexcept {
    // DROPFILES header followed by double-null-terminated UTF-16 path.
    const size_t pathBytes = (filePath.size() + 2) * sizeof(wchar_t);
    const size_t totalBytes = sizeof(DROPFILES) + pathBytes;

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
    if (!filePath.empty()) {
        std::memcpy(dst, filePath.data(), filePath.size() * sizeof(wchar_t));
    }
    dst[filePath.size()] = L'\0';
    dst[filePath.size() + 1] = L'\0';

    ::GlobalUnlock(hMem);
    return hMem;
}

class FileDropDataObject final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IDataObject> {
public:
    explicit FileDropDataObject(std::wstring filePath)
        : filePath_(std::move(filePath)) {}

    // IDataObject
    IFACEMETHODIMP GetData(FORMATETC* pFormatEtc, STGMEDIUM* pMedium) override {
        if (pFormatEtc == nullptr || pMedium == nullptr) {
            return E_INVALIDARG;
        }
        std::memset(pMedium, 0, sizeof(STGMEDIUM));

        if (!IsSupportedFormat(*pFormatEtc)) {
            return DV_E_FORMATETC;
        }

        HGLOBAL hDrop = CreateHDropGlobal(filePath_);
        if (hDrop == nullptr) {
            return E_OUTOFMEMORY;
        }

        pMedium->tymed = TYMED_HGLOBAL;
        pMedium->hGlobal = hDrop;
        pMedium->pUnkForRelease = nullptr;
        return S_OK;
    }

    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP QueryGetData(FORMATETC* pFormatEtc) override {
        if (pFormatEtc == nullptr) {
            return E_INVALIDARG;
        }
        return IsSupportedFormat(*pFormatEtc) ? S_OK : DV_E_FORMATETC;
    }

    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* pFormatEtcOut) override {
        if (pFormatEtcOut != nullptr) {
            pFormatEtcOut->ptd = nullptr;
        }
        return E_NOTIMPL;
    }

    IFACEMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP EnumFormatEtc(DWORD dwDirection, IEnumFORMATETC** ppEnumFormatEtc) override {
        if (ppEnumFormatEtc == nullptr) {
            return E_POINTER;
        }
        *ppEnumFormatEtc = nullptr;
        if (dwDirection != DATADIR_GET) {
            return E_NOTIMPL;
        }

        FORMATETC fmt{};
        fmt.cfFormat = CF_HDROP;
        fmt.ptd = nullptr;
        fmt.dwAspect = DVASPECT_CONTENT;
        fmt.lindex = -1;
        fmt.tymed = TYMED_HGLOBAL;
        return ::SHCreateStdEnumFmtEtc(1, &fmt, ppEnumFormatEtc);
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
    static bool IsSupportedFormat(const FORMATETC& fmt) noexcept {
        return fmt.cfFormat == CF_HDROP &&
               (fmt.tymed & TYMED_HGLOBAL) != 0 &&
               (fmt.dwAspect == DVASPECT_CONTENT) &&
               (fmt.lindex == -1 || fmt.lindex == 0);
    }

    std::wstring filePath_;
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

} // namespace

DragDropOutcome StartOleFileDragDrop(std::wstring_view filePath) {
    if (filePath.empty()) {
        return DragDropOutcome::Failed;
    }

    OleInitGuard oleInit;
    if (!oleInit.Succeeded()) {
        return DragDropOutcome::Failed;
    }

    ComPtr<IDataObject> dataObject = Make<FileDropDataObject>(std::wstring(filePath));
    ComPtr<IDropSource> dropSource = Make<SimpleDropSource>();
    if (!dataObject || !dropSource) {
        return DragDropOutcome::Failed;
    }

    DWORD effect = DROPEFFECT_NONE;
    const HRESULT hr = ::DoDragDrop(
        dataObject.Get(),
        dropSource.Get(),
        DROPEFFECT_COPY,
        &effect);

    if (hr == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE) {
        return DragDropOutcome::Dropped;
    }
    if (hr == DRAGDROP_S_CANCEL || hr == DRAGDROP_S_DROP) {
        return DragDropOutcome::Cancelled;
    }
    return DragDropOutcome::Failed;
}

} // namespace viewer
