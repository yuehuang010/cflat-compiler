// FORPTR: get() results that are C++ references; a for-in binds the element, not the address.
#pragma once
namespace fpref {
struct Const { int a = 300; int b = 2; int count() const { return 2; } const int& get(int i) const { return i == 0 ? a : b; } };
struct Slot { int v = 9; int* p = &v; int count() const { return 1; } int*& get(int) { return p; } };
}
// FORMOVE: owning get() results for a for-in over a C++ class. Live counts the objects.
#include <memory>
#include <string>
namespace fpown {
struct Live { static inline int live = 0; static inline int made = 0; int id = 0; Live(int i) : id(i) { ++live; ++made; } Live(const Live& o) : id(o.id) { ++live; ++made; } ~Live() { --live; id = -100; } };
struct UBag { int count() const { return 3; } std::unique_ptr<Live> get(int i) const { return std::make_unique<Live>(i); } };
struct SBag { int count() const { return 3; } std::string get(int i) const { return std::string(40, 'a' + i); } };
struct ZBag { std::size_t count() const { return 2; } std::string get(std::size_t i) const { return std::string(40, 'a' + (int)i); } };
inline ZBag mkz(Live) { return ZBag(); }
}
