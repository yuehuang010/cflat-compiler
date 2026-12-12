#pragma once
// Class-scope allocation functions (legs 3350-3366). Every class-level operator new / delete /
// new[] / delete[] counts its calls, so an allocation that bypasses it (the global operator) or a
// free through the wrong family shows up as an exact count. The global replacements that count
// ::operator new[] / delete[] live in cpp_interop_unwind.cpp.
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <cstdio>
namespace cppon {
struct Cnt
{
    inline static int clsNew = 0, clsDel = 0, clsNewArr = 0, clsDelArr = 0, live = 0, dtors = 0;
};
// No class-level operators: the global ones apply.
struct Plain
{
    int v;
    Plain() : v(7) { ++Cnt::live; }
    ~Plain() { --Cnt::live; ++Cnt::dtors; }
    int get() const { return v; }
};
// Class-level operator new / delete (unsized); `new Cls[n]` still uses ::operator new[].
struct Cls
{
    int v;
    Cls() : v(7) { ++Cnt::live; }
    Cls(int x) : v(x) { if (x < 0) throw -x; ++Cnt::live; }
    ~Cls() { --Cnt::live; ++Cnt::dtors; }
    int get() const { return v; }
    static void* operator new(std::size_t n) { ++Cnt::clsNew; return std::malloc(n); }
    static void operator delete(void* p) { ++Cnt::clsDel; std::free(p); }
};
inline Cls* makeBorrowedCls(int x) { return new Cls(x); }
// Inherits Cls's operators through name lookup.
struct ClsDerived : Cls { ClsDerived(int x) : Cls(x) {} };
// Only the SIZED class delete: the size must be sizeof(Sized), else the count jumps by 100.
struct Sized
{
    int v;
    long long pad;
    Sized(int x) : v(x), pad(0) { ++Cnt::live; }
    ~Sized() { --Cnt::live; ++Cnt::dtors; }
    int get() const { return v; }
    static void* operator new(std::size_t n) { ++Cnt::clsNew; return std::malloc(n); }
    static void operator delete(void* p, std::size_t n)
    { Cnt::clsDel += n == sizeof(Sized) ? 1 : 100; std::free(p); }
};
// Class-level array operators; the sized delete[] checks the size is a whole number of elements.
struct Arr
{
    int v;
    Arr() : v(3) { ++Cnt::live; }
    ~Arr() { --Cnt::live; ++Cnt::dtors; }
    int get() const { return v; }
    static void* operator new(std::size_t n) { ++Cnt::clsNew; return std::malloc(n); }
    static void operator delete(void* p) { ++Cnt::clsDel; std::free(p); }
    static void* operator new[](std::size_t n) { ++Cnt::clsNewArr; return std::malloc(n); }
    static void operator delete[](void* p, std::size_t n)
    { Cnt::clsDelArr += n % sizeof(Arr) == 0 ? 1 : 100; std::free(p); }
};
// Polymorphic: `delete base` goes through the deleting destructor, which calls Poly's delete.
struct Poly
{
    int v;
    Poly() : v(1) { ++Cnt::live; }
    Poly(int x) : v(x) { ++Cnt::live; }
    virtual ~Poly() { --Cnt::live; ++Cnt::dtors; }
    virtual int get() const { return v; }
    static void* operator new(std::size_t n) { ++Cnt::clsNew; return std::malloc(n); }
    static void operator delete(void* p) { ++Cnt::clsDel; std::free(p); }
};
struct PolyDerived : Poly
{
    PolyDerived(int x) : Poly(x) {}
    ~PolyDerived() override { ++Cnt::dtors; }
    int get() const override { return v * 2; }
};
// Trivial (no user constructor) with class operators; the class new POISONS the block, so a
// field reading 0 proves CFlat's zeroed `new` storage survived the switch to the class new.
struct Triv
{
    int a;
    int b;
    static void* operator new(std::size_t n)
    { ++Cnt::clsNew; void* p = std::malloc(n); std::memset(p, 0x5a, n); return p; }
    static void operator delete(void* p) { ++Cnt::clsDel; std::free(p); }
};
struct PrivateNew
{
    explicit PrivateNew(int x) : v(x) {}
    int v;
private:
    static void* operator new(std::size_t);
};
struct PrivateDelete
{
    explicit PrivateDelete(int x) : v(x) {}
    int v;
    static void* operator new(std::size_t);
private:
    static void operator delete(void*);
};
// Over-aligned, no class operators: the aligned global forms.
struct alignas(64) Wide
{
    int v;
    Wide() : v(6) { ++Cnt::live; }
    ~Wide() { --Cnt::live; ++Cnt::dtors; }
    int get() const { return v; }
};
// `this` escape (legs 3613-3619): an unclaimed `(new Esc(x))->m()` receiver is freed at the end
// of the full expression only when m's body provably does not retain `this`.
struct Esc;
inline Esc* escKept = nullptr;
inline int escRead(const Esc* p) noexcept;
int escOpaque(const Esc* p);   // defined in cpp_interop_unwind.cpp: no body visible here
struct Esc
{
    int v;
    Esc(int x) : v(x) { ++Cnt::live; }
    ~Esc() { --Cnt::live; ++Cnt::dtors; }
    static void* operator new(std::size_t n) { ++Cnt::clsNew; return std::malloc(n); }
    static void operator delete(void* p) { ++Cnt::clsDel; std::free(p); }
    int get() const { return v; }
    int bump() { v += 1; return v; }
    int keep() { escKept = this; return v; }
    Esc* self() { return this; }
    int viaHelper() const { return get() + escRead(this); }
    int viaKeep() { return keep() + 1; }
    int outOfLine() const { return escOpaque(this); }
};
inline int escRead(const Esc* p) noexcept { return p->v; }
inline int escKeepArg(Esc* p) noexcept { escKept = p; return p->v; }
inline int escThrow(Esc* p, int value) { if (value != 0) throw value; return p->v; }
inline int escThrowKeep(Esc* p, int value)
{ if (p != nullptr) escKept = p; throw value; }
inline Esc* escTake() noexcept { Esc* p = escKept; escKept = nullptr; return p; }
// T245: an int* argument (`&(new Esc(x))->v`) parked in a global by one callee and only read by another.
inline int* escIntKept = nullptr;
inline void escKeepIntArg(int* p) noexcept { escIntKept = p; }
inline int escReadIntArg(int* p) noexcept { return *p; }
inline int* escIntTake() noexcept { int* p = escIntKept; escIntKept = nullptr; return p; }
// T236: a constructor that RETAINS its pointer argument (escKept) and records the pointee's value.
struct EscHolder
{
    int v;
    EscHolder(Esc* p, int t) : v(p == nullptr ? -1 : p->v + t) { escKept = p; }
};
// T236 round 2: Base sits at a non-zero offset (X is the first base); Hb takes the Base pointer.
struct T236X { int pad = 100; };
struct T236Base { int b = 7; };
struct T236D : T236X, T236Base { int d = 9; };
struct T236Hb
{
    int r;
    T236Hb(T236Base* p, int t) : r(p == nullptr ? -1 : p->b + t) {}
};
struct EscPoly
{
    int v;
    EscPoly(int x) : v(x) { ++Cnt::live; }
    virtual ~EscPoly() { --Cnt::live; ++Cnt::dtors; }
    virtual int vget() const { return v; }
    static void* operator new(std::size_t n) { ++Cnt::clsNew; return std::malloc(n); }
    static void operator delete(void* p) { ++Cnt::clsDel; std::free(p); }
};
inline void reset() noexcept
{ Cnt::clsNew = Cnt::clsDel = Cnt::clsNewArr = Cnt::clsDelArr = Cnt::live = Cnt::dtors = 0; }
inline int clsNew() noexcept { return Cnt::clsNew; }
inline int clsDel() noexcept { return Cnt::clsDel; }
inline int clsNewArr() noexcept { return Cnt::clsNewArr; }
inline int clsDelArr() noexcept { return Cnt::clsDelArr; }
inline int live() noexcept { return Cnt::live; }
inline int dtors() noexcept { return Cnt::dtors; }
}

// Member-typedef fixture (WRAPGRP r3): a pointer typedef over a class template specialization.
namespace cppon {
template <class T> struct Later { int v = 7; };
template <class T> struct LaterBox { typedef Later<T>* later_ptr; };
}
// TMPLHDR: pointer typedefs over class template specializations that no CFlat spelling publishes
// (an inline body instantiating Later<T> does not count); the binding requests the pointee.
namespace cppon {
template <class T> struct LaterOuter { template <class U> struct Inner { int w = 9; }; };
template <class T> struct LaterBox2
{
    typedef Later<T>* later_ptr;
    typedef const Later<T>* later_cptr;
    typedef Later<T>** later_pp;
    typedef typename LaterOuter<T>::template Inner<T>* inner_ptr;
    later_ptr mkl() { static Later<T> s; return &s; }
    inner_ptr mki() { static typename LaterOuter<T>::template Inner<T> s; return &s; }
};
template <class T> struct LaterBox4 { typedef typename LaterBox2<T>::later_ptr lp2; };
inline int useLaterL(Later<long>* l) { return l ? l->v : 0; }
inline int useLaterS(Later<short>* l) { return l ? l->v + 100 : 100; }
inline int useLaterInner(LaterOuter<long>::Inner<long>* p) { return p ? p->w : 0; }
inline LaterOuter<int>::Inner<int>* mkLaterInner() { static LaterOuter<int>::Inner<int> s; s.w = 12; return &s; }
}
// C++17 elision (legs 4001-4002): `new T(mk())` builds the result in the block. The move
// constructor is deleted, so any selected move would be a compile error in clang.
namespace cppon {
struct ElideNM
{
    int v;
    explicit ElideNM(int x) : v(x) { ++Cnt::live; }
    ElideNM(ElideNM&&) = delete;
    ~ElideNM() { --Cnt::live; ++Cnt::dtors; }
};
inline ElideNM mkElideNM(int x) { return ElideNM(x); }
struct ElideNV
{
    int v;
    explicit ElideNV(int x) : v(x) {}
    ElideNV(ElideNV&&) = delete;
};
inline ElideNV mkElideNV(int x) { return ElideNV(x); }
// Legs 4003-4005: a counting move constructor, a receiver method and a clang-matching move count.
inline int elideMoves = 0;
struct ElideMV
{
    int v;
    explicit ElideMV(int x) : v(x) { ++Cnt::live; }
    ElideMV(ElideMV&& o) noexcept : v(o.v) { ++elideMoves; ++Cnt::live; }
    int val() const { return v; }
    ~ElideMV() { --Cnt::live; ++Cnt::dtors; }
};
inline ElideMV mkElideMV(int x) { return ElideMV(x); }
inline int elideMoveCount() noexcept { return elideMoves; }
inline void elideMoveReset() noexcept { elideMoves = 0; }
}
// Newelide (legs 4007-4013): prvalues that C++17 elides straight into a `new` block. The move
// constructor of NM is deleted, so a selected move is a compile error in clang.
namespace cppne {
inline int live = 0, dtors = 0, copies = 0, ctors = 0, allocs = 0, frees = 0;
inline void reset() noexcept { live = dtors = copies = ctors = allocs = frees = 0; }
inline int nCtors() noexcept { return ctors; }
inline int nCopies() noexcept { return copies; }
inline int nDtors() noexcept { return dtors; }
inline int nLive() noexcept { return live; }
inline int nAllocs() noexcept { return allocs; }
inline int nFrees() noexcept { return frees; }
struct NM
{
    int v;
    NM() : v(0) { ++ctors; ++live; }
    explicit NM(int x) : v(x) { ++ctors; ++live; }
    NM(const NM& o) : v(o.v) { ++copies; ++live; }
    NM(NM&&) = delete;
    ~NM() { --live; ++dtors; }
};
inline NM mkNM(int x) { return NM(x); }
struct MO
{
    int v;
    explicit MO(int x) : v(x) { ++ctors; ++live; }
    MO(const MO&) = delete;
    MO(MO&&) = delete;
    ~MO() { --live; ++dtors; }
};
struct ConvU { int v; explicit ConvU(int x) : v(x) {} };
struct ConvV
{
    int v;
    ConvV(const ConvU& x) : v(x.v + 100) { ++ctors; ++live; }
    ~ConvV() { --live; ++dtors; }
};
inline ConvU mkConvU(int x) { return ConvU(x); }
struct Sx
{
    int v;
    explicit Sx(int x) : v(x) { ++ctors; ++live; }
    Sx(const Sx& o) : v(o.v) { ++copies; ++live; }
    Sx m() const { return Sx(v); }
    ~Sx() { --live; ++dtors; }
};
inline Sx f(Sx x) { return x; }
inline Sx sretPass(Sx x) { return x; }
inline Sx mkSx(int x) { return Sx(x); }
struct Base
{
    int b;
    explicit Base(int x) : b(x) { ++ctors; ++live; }
    Base(const Base& o) : b(o.b) { ++copies; ++live; }
    virtual ~Base() { --live; ++dtors; }
};
struct Derived : Base
{
    int d;
    explicit Derived(int x) : Base(x), d(x + 1) {}
};
struct Conv
{
    int v;
    explicit Conv(int x) : v(x) { ++ctors; ++live; }
    ~Conv() { --live; ++dtors; }
};
struct Tk
{
    int v;
    Tk(Conv c) : v(c.v + 1) { ++ctors; ++live; }
    ~Tk() { --live; ++dtors; }
};
// Throws before the count and the class new / delete pair are balanced: allocs == frees on any path.
struct Thr
{
    int v;
    explicit Thr(int x) : v(x) { if (x < 0) throw -x; ++ctors; ++live; }
    ~Thr() { --live; ++dtors; }
    static void* operator new(size_t n) { ++allocs; return ::operator new(n); }
    static void operator delete(void* p) noexcept { ++frees; ::operator delete(p); }
};
inline Thr mkThr(int x) { return Thr(x); }
typedef int (*NeCb)(int);
inline int neGuarded(NeCb f, int x) { try { return f(x); } catch (int e) { return -e; } }
inline void neShow(int row, int v)
{
    std::printf("row %d v=%d ctors=%d copies=%d dtors=%d live=%d allocs=%d frees=%d\n", row, v,
        ctors, copies, dtors, live, allocs, frees);
}
}
// Declnest collision (leg 4025): a class and free functions of the same spelling. `X(X(4))` calls
// the function X(int), which returns an lvalue, so the outer copy constructor must still run.
namespace cppnecol {
inline int copies = 0;
inline void reset() noexcept { copies = 0; }
inline int nCopies() noexcept { return copies; }
struct X
{
    int v;
    explicit X(int x) : v(x) {}
    X(const X& x) : v(x.v) { ++copies; }
};
inline struct X& X(int n) { static struct X x(n); return x; }
inline struct X& X(const struct X& x) { return X(x.v); }
}
