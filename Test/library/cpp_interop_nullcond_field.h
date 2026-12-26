#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// Counted classes for the `?.` C++ field legs (NCCXX). `p?.c` names the live field, or a default
// object when p is null: a read copies nothing, a taken value is copied once from a live field and
// default-constructed for a null p, as clang++ -std=c++20 does for `C d = p ? p->c : C();`.
namespace nullcnt
{
    inline int live = 0;
    inline int copies = 0;
    inline int moves = 0;
    inline void reset() { live = 0; copies = 0; moves = 0; }
    struct Counted
    {
        int v = 0;
        std::string s;
        Counted() : s("0123456789012345678901234567") { ++live; }
        Counted(int a) : v(a), s("0123456789012345678901234567") { ++live; }
        Counted(const Counted& o) : v(o.v), s(o.s) { ++live; ++copies; }
        Counted(Counted&& o) : v(o.v), s(std::move(o.s)) { ++live; ++moves; }
        Counted& operator=(const Counted& o) { v = o.v; s = o.s; return *this; }
        ~Counted() { --live; }
        int get() const { return s.size() == 28 ? v : -7; }
        int fail() const { throw 5; }
        bool operator==(const Counted& o) const { return v == o.v && s == o.s; }
    };
    struct Holder
    {
        Counted c;
        Holder() : c(3) {}
    };
    struct Unique
    {
        std::unique_ptr<int> p;
        Unique() : p(std::make_unique<int>(4)) {}
        int get() const { return *p; }
    };
    struct NoDefault
    {
        Counted c;
        NoDefault(int x) : c(x) {}
        int get() const { return c.v; }
        explicit operator bool() const { return c.v != 0; }
    };
    struct Private
    {
        std::string s = "0123456789012345678901234567";
        Private() {}
        ~Private() {}
        int size() const { return (int)s.size(); }
    private:
        Private(const Private&) = default;
    };
    struct Mixed
    {
        Counted c{3};
        Unique u;
        NoDefault n{7};
        Private r;
        std::unique_ptr<int> up = std::make_unique<int>(8);
        std::function<int(int)> fn = [](int a) { return a + 1; };
        std::vector<std::unique_ptr<int>> vu;
        std::vector<int> vec{1, 2, 3};
        Mixed() { vu.push_back(std::make_unique<int>(6)); }
    };
    // A class whose first member is not the one a `(p?.a).x` leg reads.
    struct Inner
    {
        std::string name = "x";
        int n = 4;
        Counted c{6};
        Counted arr[2] = {Counted(1), Counted(2)};
        std::vector<int> w{10, 20, 30};
    };
    struct Outer
    {
        Inner a;
        Outer* next = nullptr;
    };
    inline const Counted& pass(const Counted& c) { return c; }
    inline int steal(Counted&& c) { Counted d(std::move(c)); return d.get(); }
    inline int byRef(const Counted& c) { return c.get(); }
    inline int byRefUnique(const Unique& u) { return u.get(); }
    inline int byValue(Counted a, Counted b) { return a.get() * 10 + b.get(); }
    inline int guarded(int (*f)(Mixed*, Mixed*), Mixed* p, Mixed* q)
    {
        try { return f(p, q); } catch (int e) { return e; }
    }
}
