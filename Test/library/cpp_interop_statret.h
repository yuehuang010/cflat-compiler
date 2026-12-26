// STATRET: a returned static local of a C++ class is copied, never moved out.
#pragma once
namespace statret {
inline int copies = 0, moves = 0;
inline void reset() { copies = 0; moves = 0; }
struct Val {
    int v;
    Val(int a = 1) : v(a) {}
    Val(const Val& o) : v(o.v) { ++copies; }
    Val(Val&& o) : v(o.v) { o.v = -1; ++moves; }
    Val& operator=(const Val& o) { v = o.v; return *this; }
    ~Val() { v = -9; }
};
struct Only {
    int v = 3;
    Only() {}
    Only(const Only&) = delete;
    Only(Only&& o) : v(o.v) { o.v = -1; }
};
}
