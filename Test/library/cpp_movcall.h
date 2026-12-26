// MOVCALL: C++ values that are moved inside a later argument of the call that borrows them.
#pragma once
#include <string>
#include <vector>
namespace mvcl {
struct Buf {
    int* p;
    Buf(int v) : p(new int(v)) {}
    Buf(const Buf& o) : p(new int(o.p ? *o.p : 0)) {}
    Buf(Buf&& o) : p(o.p) { o.p = nullptr; }
    ~Buf() { delete p; }
    int get() const { return p ? *p : 0; }
    int add(int n) const { return get() * 10 + n; }
};
struct Holder { int v; Holder(const Buf& b, int n) : v(b.get() * 10 + n) {} };
inline int see(const Buf& b, int n) { return b.get() * 10 + n; }
inline int val(Buf b, int n) { return b.get() * 10 + n; }
inline int eat(Buf b) { return b.get(); }
inline int eatr(Buf&& b) { return b.get(); }
inline int sv(const std::string& s, int n) { return (int)s.size() * 10 + n; }
inline int se(std::string s) { return (int)s.size(); }
}
