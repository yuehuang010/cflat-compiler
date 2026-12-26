// C++ side of the dynamic file-scope initializer legs in test_operators.cb.
#pragma once
namespace dyncxx {
inline int ticks = 0;
inline int tick() { return ++ticks; }
struct Ticked { int v; Ticked() : v(tick()) {} int get() const { return v; } };
struct Pointed { int v; int* p; Pointed() : v(42), p(&v) {} int read() const { return *p; } };
struct Doubling { int v; Doubling() : v(42) {} operator int() const { return v * 2; } };
inline Doubling makeDoubling() { return Doubling(); }
struct Dying { int v = 5; ~Dying() { v = 0; } };
inline Dying* sharedDying() { static Dying d; return &d; }
}
