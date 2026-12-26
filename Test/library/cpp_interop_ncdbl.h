#pragma once

#include <functional>
#include <list>

// NCDBL: an ordinary C++ class (user copy, move and destructor, heap block) returned through a hidden
// pointer. Counts are pinned to clang++ -std=c++20 on the same statements.
namespace ncdbl
{
    struct Ord
    {
        int* p;
        static inline int copies = 0;
        static inline int moves = 0;
        static inline int dtors = 0;
        static inline int live = 0;
        Ord(int v) : p(new int(v)) { ++live; }
        Ord(const Ord& o) : p(new int(*o.p)) { ++copies; ++live; }
        Ord(Ord&& o) : p(o.p) { o.p = nullptr; ++moves; ++live; }
        ~Ord() { ++dtors; --live; delete p; }
        int val() const { return p ? *p : -1; }
        Ord plus(int k) const { return Ord(val() + k); }
    };
    // copies * 1000 + moves * 100 + dtors * 10 + live
    inline void reset() { Ord::copies = 0; Ord::moves = 0; Ord::dtors = 0; }
    inline int counts() { return Ord::copies * 1000 + Ord::moves * 100 + Ord::dtors * 10 + Ord::live; }
    // Holds a pointer to itself: a bitwise relocation reads back -777.
    struct Slf
    {
        Slf* self;
        int v;
        static inline int live = 0;
        Slf(int a) : self(this), v(a) { ++live; }
        Slf(const Slf& o) : self(this), v(o.val()) { ++live; }
        Slf(Slf&& o) : self(this), v(o.val()) { ++live; }
        ~Slf() { --live; }
        int val() const { return self == this ? v : -777; }
    };
    // The same without a destructor: nothing to own, and still not relocatable.
    struct Plain
    {
        Plain* self;
        int v;
        Plain(int a) : self(this), v(a) {}
        Plain(const Plain& o) : self(this), v(o.val()) {}
        int val() const { return self == this ? v : -777; }
    };
    struct Imm
    {
        Imm* self;
        int v;
        Imm(int a) : self(this), v(a) {}
        Imm(const Imm&) = delete;
        ~Imm() {}
        int val() const { return self == this ? v : -777; }
    };
    struct Mk
    {
        int id;
        Mk(int i) : id(i) {}
        Mk* self() { return this; }
        Ord m(int x) const { return Ord(x + id); }
        Slf s(int x) const { return Slf(x + id); }
        Imm im(int x) const { return Imm(x + id); }
        Plain pl(int x) const { return Plain(x + id); }
        int k(int x) const { return x + id; }
        std::list<int> li(int x) const { return { x + id, x + id }; }
        std::function<int()> fn(int x) const { int r = x + id; return [r] { return r; }; }
    };
    inline Mk* mkptr(int c) { static Mk one(1); return c ? &one : nullptr; }
    inline int take_val(Ord c) { return c.val(); }
    inline int take_ref(const Ord& c) { return c.val(); }
    inline int take_two(Ord a, Ord b) { return a.val() * 10 + b.val(); }
    struct Pair { Ord c; int k; Pair(Ord a, int b) : c(static_cast<Ord&&>(a)), k(b) {} };
    struct Holder { Ord c; int k; };
    // A later argument that throws: the Ord argument before it is already built.
    inline int throw_if_neg(int x) { if (x < 0) throw x; return x; }
    inline int take_then_throw(Ord a, int x) { return a.val() + throw_if_neg(x); }
    inline Slf slf(int v) { return Slf(v); }
    inline int slf_ref(const Slf& s) { return s.val(); }
    inline int slf_val(Slf s) { return s.val(); }
    inline int plain_val(Plain p) { return p.val(); }
    inline Imm imm(int v) { return Imm(v); }
    struct AggS { Slf c; int k; };
    struct AggI { Imm c; int k; };
    // A relocated list never reaches its own end node again, so the walk is bounded.
    inline int list_sum(const std::list<int>& l)
    {
        int t = 0, n = 0;
        for (int x : l) { t += x; if (++n > 4) return -777; }
        return t;
    }
    inline int list_val(std::list<int> l) { return list_sum(l); }
    inline int fn_ref(const std::function<int()>& f) { return f(); }
    inline int fn_val(std::function<int()> f) { return f(); }
    using Callback = int (*)();
    inline int guard(Callback fn) { try { return fn(); } catch (...) { return -1; } }
}
