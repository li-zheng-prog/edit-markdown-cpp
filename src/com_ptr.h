// ============================================================================
// @file    src/com_ptr.h
// @module  platform.com_ptr
// @layer   Platform
// @brief   Lightweight intrusive COM smart pointer compatible with MSVC and MinGW.
// @deps    C++17 STL (<utility>)
// @exports moying::ComPtr
// @invariants
//   - Avoids MSVC-only <wrl.h> so both MSVC and MinGW-w64 static builds compile cleanly.
//   - put() releases any previously owned interface before returning the address for out-params.
// ============================================================================

#pragma once
#include <utility>

namespace moying {

// Minimal intrusive COM smart pointer; put() releases any existing interface before out-param write.
template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr& other) : ptr_(other.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    ComPtr& operator=(const ComPtr& other) {
        if (this != &other) {
            if (other.ptr_) other.ptr_->AddRef();
            reset();
            ptr_ = other.ptr_;
        }
        return *this;
    }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }
    void reset(T* p = nullptr) {
        T* old = ptr_;
        ptr_ = p;
        if (old) old->Release();
    }
    T* get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }
    T** put() {
        reset();
        return &ptr_;
    }

private:
    T* ptr_ = nullptr;
};

} // namespace moying
