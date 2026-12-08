#pragma once
#include <memory>
#include <type_traits>
#include "esp_heap_caps.h"

namespace wqn {
struct BoundedSessionDeleter {
    template<class T> void operator()(T* p) const {
        static_assert(std::is_trivially_destructible_v<T>, "Only fixed native scratch storage may be freed without destruction");
        heap_caps_free(p);
    }
};
template<class T> using BoundedSessionOwner = std::unique_ptr<T,BoundedSessionDeleter>;
} // namespace wqn
