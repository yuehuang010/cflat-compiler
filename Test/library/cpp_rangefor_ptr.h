// Range-for over C++ containers whose iterator operator* returns a reference to a pointer
// element (T*&): the loop variable must be the pointer, not the address of its slot.
#pragma once
#include <vector>
#include <list>
#include <deque>
#include <array>

namespace cpprfp
{
    struct R { int id; explicit R(int i) : id(i) {} };

    // Static storage so the legs leak nothing; every factory resets the ids.
    inline R* slot(int i)
    {
        static R a(1);
        static R b(2);
        a.id = 1;
        b.id = 2;
        return i == 0 ? &a : &b;
    }
    inline std::vector<R*> vec() { return { slot(0), slot(1) }; }
    inline std::vector<const R*> cvec() { return { slot(0), slot(1) }; }
    inline std::list<R*> lst() { return { slot(0), slot(1) }; }
    inline std::deque<R*> deq() { return { slot(0), slot(1) }; }
    inline std::array<R*, 2> arr() { return { slot(0), slot(1) }; }
    inline std::vector<int*> ivec()
    {
        static int a = 0;
        static int b = 0;
        a = 1;
        b = 2;
        return { &a, &b };
    }
    inline std::vector<R**> pvec()
    {
        static R* a = nullptr;
        static R* b = nullptr;
        a = slot(0);
        b = slot(1);
        return { &a, &b };
    }

    struct RefIt
    {
        R** p;
        R*& operator*() const { return *p; }
        RefIt& operator++() { ++p; return *this; }
        bool operator!=(const RefIt& o) const { return p != o.p; }
    };
    struct ValIt
    {
        R** p;
        R* operator*() const { return *p; }
        ValIt& operator++() { ++p; return *this; }
        bool operator!=(const ValIt& o) const { return p != o.p; }
    };
    struct RefBox
    {
        R* items[2];
        RefIt begin() { return RefIt{ items }; }
        RefIt end() { return RefIt{ items + 2 }; }
    };
    struct ValBox
    {
        R* items[2];
        ValIt begin() { return ValIt{ items }; }
        ValIt end() { return ValIt{ items + 2 }; }
    };
    inline RefBox refbox() { RefBox b; b.items[0] = slot(0); b.items[1] = slot(1); return b; }

    // Function-pointer elements: operator* returns Fn& (vector) and const Fn& (FnBox).
    inline int add1(int x) { return x + 1; }
    inline int add2(int x) { return x + 2; }
    typedef int (*Fn)(int);
    inline std::vector<Fn> fvec() { return { &add1, &add2 }; }
    struct FnIt
    {
        const Fn* p;
        const Fn& operator*() const { return *p; }
        FnIt& operator++() { ++p; return *this; }
        bool operator!=(const FnIt& o) const { return p != o.p; }
    };
    struct FnBox
    {
        Fn items[2];
        FnIt begin() const { return FnIt{ items }; }
        FnIt end() const { return FnIt{ items + 2 }; }
    };
    inline FnBox fnbox() { FnBox b; b.items[0] = &add1; b.items[1] = &add2; return b; }
    inline ValBox valbox() { ValBox b; b.items[0] = slot(0); b.items[1] = slot(1); return b; }
}
