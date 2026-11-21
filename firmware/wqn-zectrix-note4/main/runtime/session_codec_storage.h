#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace wqn::storage_codec {
// Fixed scratch types for the shared native codec. They never allocate or
// throw. Oversized operations are rejected/latched, never truncated silently.
template<size_t N> class Text {
public:
    bool assign(const char* bytes, size_t size) {
        if (size > N) return false;
        std::memcpy(bytes_.data(), bytes, size); bytes_[size] = '\0'; size_ = size;
        return true;
    }
    size_t size() const { return size_; }
    const char* data() const { return bytes_.data(); }
    bool empty() const { return size_ == 0; }
private:
    std::array<char, N+1> bytes_{};
    size_t size_ = 0;
};
template<class T, size_t N> class Vector {
public:
    void clear() { size_=0; complete_=true; }
    void reserve(size_t n) { if (n > N) complete_ = false; }
    void push_back(const T& value) {
        if (size_ == N) { complete_ = false; return; }
        values_[size_++] = value;
    }
    size_t size() const { return size_; }
    T* begin() { return values_.data(); }
    T* end() { return values_.data()+size_; }
    T& operator[](size_t at) { return values_[at]; }
    bool empty() const { return size_==0; }
    const T* begin() const { return values_.data(); }
    const T* end() const { return values_.data()+size_; }
    const T& operator[](size_t at) const { return values_[at]; }
    bool complete() const { return complete_; }
private:
    std::array<T,N> values_{};
    size_t size_ = 0;
    bool complete_ = true;
};
template<class T, class A> bool Complete(const std::vector<T,A>&) { return true; }
template<class T, size_t N> bool Complete(const Vector<T,N>& values) { return values.complete(); }
template<size_t N> std::string_view View(const Text<N>& text) { return {text.data(),text.size()}; }
inline std::string_view View(const std::string& text) { return {text.data(),text.size()}; }
template<size_t N> std::string_view View(const char (&text)[N]) {
    size_t size=0; while (size<N && text[size]!='\0') ++size;
    return {text,size};
}
// Compares the actual encoder's output with retained bytes without allocating
// an output vector. It never reads past the supplied payload, even on mismatch.
class Comparator {
public:
    Comparator(const uint8_t* bytes, size_t size) : bytes_(bytes), size_(size) {}
    void clear() { at_=0; equal_=true; }
    void reserve(size_t) {}
    void Append(const void* bytes, size_t size) {
        if (size>size_-at_) { equal_=false; at_=size_; return; }
        if (size!=0 && std::memcmp(bytes_+at_,bytes,size)!=0) equal_=false;
        at_+=size;
    }
    size_t size() const { return at_; }
    bool matches() const { return equal_ && at_==size_; }
private:
    const uint8_t* bytes_;
    size_t size_,at_=0;
    bool equal_=true;
};
} // namespace wqn::storage_codec
