#pragma once

#include <memory>
#include <utility>

// Counted classes for the [cpp] struct constructor legs (CPPCTORARG r1). A CFlat constructor
// that takes one of these by value must hand over the caller's object once: no copy, one
// destruction. Every leg's encoded count is pinned to a clang++ -std=c++20 mirror of the same code.
namespace cppcb
{
    inline int copies = 0;
    inline int moves = 0;
    inline int dtors = 0;
    inline int live = 0;
    inline int structDtors = 0;
    inline void reset() { copies = moves = dtors = live = structDtors = 0; }
    inline void bump() { ++structDtors; }
    // One integer per leg: copies, moves, destructions, live objects, the struct's own dtor
    // calls, then the value read in the body.
    inline int enc(int v)
    {
        return ((((copies * 10 + moves) * 10 + dtors) * 10 + live) * 10 + structDtors) * 100 + v;
    }

    // Ordinary class with a heap block and user copy, move, assignment and destructor. Its
    // by-value parameters are non-trivial for the call on Itanium (passed by address).
    struct Ord
    {
        int* heap;
        Ord() : heap(new int(0)) { ++live; }
        Ord(int x) : heap(new int(x)) { if (x == 99) { delete heap; throw 2; } ++live; }
        Ord(const Ord& o) : heap(new int(*o.heap)) { ++copies; ++live; }
        Ord(Ord&& o) : heap(o.heap) { o.heap = nullptr; ++moves; ++live; }
        Ord& operator=(const Ord& o) { if (this != &o) { delete heap; heap = new int(*o.heap); ++copies; } return *this; }
        Ord& operator=(Ord&& o) { delete heap; heap = o.heap; o.heap = nullptr; ++moves; return *this; }
        ~Ord() { ++dtors; --live; delete heap; }
        int get() const { return heap ? *heap : -1; }
    };

    // Move-only: its copy constructor is deleted, so only the move constructor hands it over.
    struct Uni
    {
        std::unique_ptr<int> p;
        Uni(int x) : p(new int(x)) { ++live; }
        Uni(Uni&& o) : p(std::move(o.p)) { ++moves; ++live; }
        ~Uni() { ++dtors; --live; }
        int get() const { return p ? *p : -1; }
    };

    // trivial_abi: passed in a register on clang, the callee owns the destruction.
    struct [[clang::trivial_abi]] Tri
    {
        int v;
        Tri(int x) : v(x) { ++live; }
        Tri(const Tri& o) : v(o.v) { ++copies; ++live; }
        Tri(Tri&& o) : v(o.v) { ++moves; ++live; }
        ~Tri() { ++dtors; --live; }
        int get() const { return v; }
    };

    // Overloads unary &, so the hand-over must take the real address.
    struct Amp
    {
        int v;
        Amp(int x) : v(x) { ++live; }
        Amp(const Amp& o) : v(o.v) { ++copies; ++live; }
        ~Amp() { ++dtors; --live; }
        int* operator&() { return &v; }
        int get() const { return v; }
    };

    // Trivial to destroy, with no copy or move constructor to forward it through.
    struct Fix
    {
        int v;
        Fix(int x) : v(x) {}
        Fix(const Fix&) = delete;
        int get() const { return v; }
    };

    struct Vb { virtual ~Vb() = default; virtual int f() { return 0; } };

    inline Ord ordMake(int x) { return Ord(x); }
    inline void throwing() { throw 1; }
    inline int guard(void (*fn)()) { try { fn(); } catch (int) { return 1; } return 0; }
}
