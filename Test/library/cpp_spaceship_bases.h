#pragma once
// Builtin pointer `<=>` across a non-primary base: both sides must name the same subobject.
namespace cppss
{
    struct A { long a = 0; };
    struct B { int b = 0; };
    struct M : A, B { int m = 0; };
    inline B* base(M* p) { return p; }
}
namespace moveopcpp {
inline int copies = 0;
inline int dtors = 0;
inline int moves = 0;
inline void reset() { copies = 0; dtors = 0; moves = 0; }
inline int copyCount() { return copies; }
inline int dtorCount() { return dtors; }
inline int moveCount() { return moves; }
struct Counted {
    int v;
    Counted(int value = 0) : v(value) {}
    Counted(const Counted& other) : v(other.v) { ++copies; }
    Counted(Counted&& other) noexcept : v(other.v) { other.v = -1; ++moves; }
    ~Counted() { ++dtors; }
};
}
