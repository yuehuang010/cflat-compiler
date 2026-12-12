#pragma once

namespace tupjoin {
inline int eventOrder = 0;
inline int selected = 0;
inline int factoryCalls = 0;
inline void Push(int event) { eventOrder = eventOrder * 10 + event; }
inline void Reset() { eventOrder = selected = factoryCalls = 0; }
inline int Order() { return eventOrder; }
inline int Selected() { return selected; }
inline void Select(int value) { selected = value; }
inline void Factory() { Push(5); ++factoryCalls; }
inline int Factories() { return factoryCalls; }

class B {
public:
    static inline int ctors = 0, copies = 0, moves = 0, dtors = 0;
    static inline int copyAssigns = 0, moveAssigns = 0;
    inline explicit B(int value = 0) noexcept : v(value) { ++ctors; }
    inline B(const B& other) noexcept : v(other.v) { Push(1); ++copies; }
    inline B(B&& other) noexcept : v(other.v) { Push(3); other.v = -1; ++moves; }
    inline B& operator=(const B& other) noexcept { Push(1); v = other.v; ++copyAssigns; return *this; }
    inline B& operator=(B&& other) noexcept { Push(3); v = other.v; other.v = -1; ++moveAssigns; return *this; }
    inline ~B() noexcept { ++dtors; }
    inline static void ResetCounts() { ctors = copies = moves = dtors = copyAssigns = moveAssigns = 0; }
    int v;
};
class E {
public:
    static inline int ctors = 0, copies = 0, copyAttempts = 0, moves = 0, dtors = 0;
    static inline int copyAssigns = 0, moveAssigns = 0;
    inline explicit E(int value = 0) noexcept : v(value) { ++ctors; }
    inline E(const E& other) : v(other.v) {
        Push(2); ++copyAttempts; if (other.v < -1000) throw 7; ++copies;
    }
    inline E(E&& other) noexcept : v(other.v) { Push(4); other.v = -1; ++moves; }
    inline E& operator=(const E& other) {
        Push(2); ++copyAttempts; if (other.v < -1000) throw 7; v = other.v; ++copyAssigns; return *this;
    }
    inline E& operator=(E&& other) noexcept { Push(4); v = other.v; other.v = -1; ++moveAssigns; return *this; }
    inline ~E() noexcept { ++dtors; }
    inline static void ResetCounts() { ctors = copies = copyAttempts = moves = dtors = copyAssigns = moveAssigns = 0; }
    int v;
};
class Holder {
public:
    inline explicit Holder(int value = 0) : b(value), e(value) {}
    B b;
    E e;
};
class NestedHolder {
public:
    inline explicit NestedHolder(int value = 0) : inner(value) {}
    Holder inner;
};
inline Holder MkHolder(int value) { Factory(); return Holder(value); }
inline NestedHolder MkNestedHolder(int value) { Factory(); return NestedHolder(value); }
inline void ResetCounts() { B::ResetCounts(); E::ResetCounts(); }
inline int BCopies() { return B::copies; }
inline int BMoves() { return B::moves; }
inline int BDtors() { return B::dtors; }
inline int ECopies() { return E::copies; }
inline int ECopyAttempts() { return E::copyAttempts; }
inline int EMoves() { return E::moves; }
inline int EDtors() { return E::dtors; }
inline int BCtors() { return B::ctors; }
inline int BCopyAssigns() { return B::copyAssigns; }
inline int BMoveAssigns() { return B::moveAssigns; }
inline int ECtors() { return E::ctors; }
inline int ECopyAssigns() { return E::copyAssigns; }
inline int EMoveAssigns() { return E::moveAssigns; }
// PRVARR: a C++ class holder prvalue whose array element is moved out.
struct CA { B a[2]; };
inline CA MkCA(int v) { CA r; r.a[1].v = v; return r; }
}
