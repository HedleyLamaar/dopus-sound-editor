#pragma once

#include <windows.h>
#include <avrt.h>
#include <combaseapi.h>

#include <utility>

namespace ableton_core {

// RAII wrapper for Win32 HANDLEs that treats both nullptr and INVALID_HANDLE_VALUE as empty.
class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE handle) noexcept : handle_(Normalize(handle)) {}

    ~UniqueHandle() noexcept { Reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            Reset(std::exchange(other.handle_, nullptr));
        }
        return *this;
    }

    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

    void Reset(HANDLE newHandle = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::CloseHandle(handle_);
        }
        handle_ = Normalize(newHandle);
    }

    [[nodiscard]] HANDLE Release() noexcept {
        return std::exchange(handle_, nullptr);
    }

private:
    static HANDLE Normalize(HANDLE h) noexcept {
        return (h == INVALID_HANDLE_VALUE) ? nullptr : h;
    }

    HANDLE handle_ = nullptr;
};

// RAII wrapper for CoTaskMemAlloc/CoTaskMemFree pointers (e.g., WAVEFORMATEX from WASAPI).
template <typename T>
class CoTaskMemPtr {
public:
    CoTaskMemPtr() noexcept = default;
    explicit CoTaskMemPtr(T* ptr) noexcept : ptr_(ptr) {}

    ~CoTaskMemPtr() noexcept { Reset(); }

    CoTaskMemPtr(const CoTaskMemPtr&) = delete;
    CoTaskMemPtr& operator=(const CoTaskMemPtr&) = delete;

    CoTaskMemPtr(CoTaskMemPtr&& other) noexcept
        : ptr_(std::exchange(other.ptr_, nullptr)) {}

    CoTaskMemPtr& operator=(CoTaskMemPtr&& other) noexcept {
        if (this != &other) {
            Reset(std::exchange(other.ptr_, nullptr));
        }
        return *this;
    }

    [[nodiscard]] T* Get() const noexcept { return ptr_; }
    [[nodiscard]] T** Put() noexcept {
        Reset();
        return &ptr_;
    }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

    void Reset(T* newPtr = nullptr) noexcept {
        if (ptr_ != nullptr) {
            ::CoTaskMemFree(ptr_);
        }
        ptr_ = newPtr;
    }

private:
    T* ptr_ = nullptr;
};

// RAII wrapper for MMCSS thread characteristics (avrt.lib).
class AvrtTaskGuard {
public:
    AvrtTaskGuard() noexcept = default;
    explicit AvrtTaskGuard(HANDLE taskHandle) noexcept : taskHandle_(taskHandle) {}

    ~AvrtTaskGuard() noexcept { Reset(); }

    AvrtTaskGuard(const AvrtTaskGuard&) = delete;
    AvrtTaskGuard& operator=(const AvrtTaskGuard&) = delete;

    AvrtTaskGuard(AvrtTaskGuard&& other) noexcept
        : taskHandle_(std::exchange(other.taskHandle_, nullptr)) {}

    AvrtTaskGuard& operator=(AvrtTaskGuard&& other) noexcept {
        if (this != &other) {
            Reset(std::exchange(other.taskHandle_, nullptr));
        }
        return *this;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return taskHandle_ != nullptr; }

    void Reset(HANDLE newHandle = nullptr) noexcept {
        if (taskHandle_ != nullptr) {
            ::AvRevertMmThreadCharacteristics(taskHandle_);
        }
        taskHandle_ = newHandle;
    }

private:
    HANDLE taskHandle_ = nullptr;
};

// Scoped COM initializer that matches CoInitializeEx / CoUninitialize safely on the calling thread.
class CoInitGuard {
public:
    explicit CoInitGuard(DWORD coInitFlags) noexcept {
        hr_ = ::CoInitializeEx(nullptr, coInitFlags);
        shouldUninit_ = (hr_ == S_OK || hr_ == S_FALSE);
    }

    ~CoInitGuard() noexcept {
        if (shouldUninit_) {
            ::CoUninitialize();
        }
    }

    CoInitGuard(const CoInitGuard&) = delete;
    CoInitGuard& operator=(const CoInitGuard&) = delete;

    [[nodiscard]] HRESULT Result() const noexcept { return hr_; }
    [[nodiscard]] bool Succeeded() const noexcept {
        return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT hr_ = E_FAIL;
    bool shouldUninit_ = false;
};

} // namespace ableton_core
