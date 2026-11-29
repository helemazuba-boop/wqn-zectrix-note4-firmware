// Separate translation unit: observe real global C++ allocations, including
// libstdc++ calls, without inlining replacement new/delete into host containers.
#include <cstddef>
#include <cstdlib>
#include <new>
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

// The actual NVS SDK also allocates with nothrow new[]. Keep those allocations
// paired with this TU's free-backed delete operators under ASan as well.
void* operator new(size_t size,const std::nothrow_t&) noexcept {
 if(measuring)++standard_allocations;
 return std::malloc(size?size:1);
}
void* operator new[](size_t size,const std::nothrow_t& tag) noexcept {return ::operator new(size,tag);}
void operator delete(void* p,const std::nothrow_t&) noexcept {std::free(p);}
void operator delete[](void* p,const std::nothrow_t&) noexcept {std::free(p);}
