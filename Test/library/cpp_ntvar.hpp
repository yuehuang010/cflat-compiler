#pragma once
#include <cstdarg>
namespace ntvar_test {
inline int copies = 0;
inline int moves = 0;
inline int dtors = 0;
inline int sides = 0;
inline void reset() { copies = moves = dtors = sides = 0; }
inline int copy_count() { return copies; }
inline int move_count() { return moves; }
inline int dtor_count() { return dtors; }
inline int side() { return ++sides; }
struct Event {
    int value;
    Event(int n) : value(n) {}
    Event(const Event& other) : value(other.value) { ++copies; }
    Event(Event&& other) : value(other.value) { ++moves; }
    ~Event() { ++dtors; }
};
struct Base { int value; Base(int n) : value(n) {} };
struct Derived : Base { Derived(int n) : Base(n) {} };
struct Trivial { int value; };
inline int free_var(Event e, int k, ...) {
    va_list args;
    va_start(args, k);
    int tail = va_arg(args, int);
    va_end(args);
    return e.value * 100 + k * 10 + tail;
}
inline int free_pick(Event e, int k, ...) { return e.value * 100 + k * 10 + 2; }
inline int free_pick(const Event* e, int k, ...) { return e->value * 100 + k * 10 + 3; }
inline int free_base_var(Event e, Base b, int k, ...) {
    va_list args;
    va_start(args, k);
    int tail = va_arg(args, int);
    va_end(args);
    return e.value * 100 + b.value * 10 + k + tail;
}
inline int free_tail(int k, ...) { return k; }
inline int free_trivial(Trivial value, int k, ...) {
    va_list args;
    va_start(args, k);
    int tail = va_arg(args, int);
    va_end(args);
    return value.value * 100 + k * 10 + tail;
}
inline int free_trivial_tail(int k, ...) {
    va_list args;
    va_start(args, k);
    Trivial value = va_arg(args, Trivial);
    va_end(args);
    return value.value * 100 + k;
}
extern "C" inline int ntvar_ecd(int a, int b = side()) { return a * 10 + b; }
inline int free_d2(Event e, int y, int z = side()) { return e.value * 100 + y * 10 + z; }
inline int free_d2_over(Event e, int y, int z = side()) { return e.value * 100 + y * 10 + z; }
inline int free_d2_over(Event e, double y) { return 900 + e.value * 100 + (int)y; }
inline int free_var_default(int a, int b = side(), ...) { return a * 10 + b; }
inline int free_var_default(double a, int b = side(), ...) { return 1000 + (int)a * 10 + b; }
struct VarPt { int x; int y; };
inline VarPt mk_var_pt() { return VarPt{side(), 7}; }
inline int class_var_default(int a, VarPt p = mk_var_pt(), ...) { return a * 100 + p.x * 10 + p.y; }
extern "C" inline int ntvar_ecd_var(int a, int b = side(), ...) { return a * 10 + b; }
struct Host {
    int member(Event e, int k, ...);
    int member_var_default(int a, int b = side(), ...);
    int member_var_default(double a, int b = side(), ...);
    static int stat(Event e, int k, ...);
    static int stat_var_default(int a, int b = side(), ...);
    static int stat_var_default(double a, int b = side(), ...);
};
inline int Host::member(Event e, int k, ...) {
    va_list args;
    va_start(args, k);
    int tail = va_arg(args, int);
    va_end(args);
    return e.value * 100 + k * 10 + tail;
}
inline int Host::stat(Event e, int k, ...) {
    va_list args;
    va_start(args, k);
    int tail = va_arg(args, int);
    va_end(args);
    return e.value * 100 + k * 10 + tail;
}
inline int Host::member_var_default(int a, int b, ...) { return 100 + a * 10 + b; }
inline int Host::member_var_default(double a, int b, ...) { return 1100 + (int)a * 10 + b; }
inline int Host::stat_var_default(int a, int b, ...) { return 200 + a * 10 + b; }
inline int Host::stat_var_default(double a, int b, ...) { return 2200 + (int)a * 10 + b; }
extern "C" inline int c_var(Event e, int k, ...) {
    va_list args;
    va_start(args, k);
    int tail = va_arg(args, int);
    va_end(args);
    return e.value * 100 + k * 10 + tail;
}
extern "C" inline int c_trivial_tail(int k, ...) {
    va_list args;
    va_start(args, k);
    Trivial value = va_arg(args, Trivial);
    va_end(args);
    return value.value * 100 + k;
}
}
