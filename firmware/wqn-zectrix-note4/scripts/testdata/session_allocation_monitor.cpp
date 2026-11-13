// Separate translation unit: observe real global C++ allocations, including
// libstdc++ calls, without inlining replacement new/delete into host containers.
#include <cstddef>
#include <cstdlib>
extern bool measuring;
extern unsigned standard_allocations;
void* operator new(size_t size){
 if(measuring)++standard_allocations;
 void* p=std::malloc(size?size:1);if(!p)std::abort();return p;
}
void* operator new[](size_t size){return ::operator new(size);}
void operator delete(void* p) noexcept {std::free(p);}
void operator delete[](void* p) noexcept {std::free(p);}
void operator delete(void* p,size_t) noexcept {std::free(p);}
void operator delete[](void* p,size_t) noexcept {std::free(p);}
