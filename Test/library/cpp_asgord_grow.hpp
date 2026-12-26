#pragma once
// ASGCXX: right sides that move what the destination points into.
#include "cpp_asgord_class.h"
#include <string>
#include <vector>
namespace asgcxx {
inline C grow(std::vector<C>* v, int x) { for (int i = 0; i < 40; ++i) v->push_back(C(i)); v->shrink_to_fit(); return C(x); }
inline std::string growText(std::vector<std::string>* v, int n) { for (int i = 0; i < 40; ++i) v->push_back("a text that is too long for the small buffer"); return std::string(n, 'x'); }
inline int caught(int (*fn)()) { try { return fn(); } catch (int e) { return -e; } }
inline C& append(std::vector<C>& v) { v.emplace_back(); return v.back(); }
struct Box {
    std::vector<C> items;
    Box() { items.reserve(1); items.emplace_back(1); }
    C& at(int i) { return items[i]; }
    C& operator[](int i) { return items[i]; }
    C& operator*() { return items[0]; }
    C* operator->() { return &items[0]; }
};
struct Proxy { Box* box; int i; Proxy& operator=(const C& c) { box->items[i] = c; return *this; } };
struct ProxyBox { Box box; Proxy operator[](int i) { return Proxy{&box, i}; } };
}
