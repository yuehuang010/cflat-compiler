// CXXCRASH: C variadic templates, members and constructors with a class in the `...` tail.
// A trivially copyable class passes through `...` (clang accepts); a non-trivial one is clang's
// default error "cannot pass object of non-trivial type ... through variadic", never a run-time trap.
#pragma once
#include <cstdarg>

namespace vtt {
struct Plain { int value; };
struct Counted {
    int value;
    Counted(int n) : value(n) {}
    Counted(const Counted& other) : value(other.value) {}
    ~Counted() {}
};
template <class T> inline int lead(T first, int n, ...) {
    va_list ap; va_start(ap, n); int tail = va_arg(ap, int); va_end(ap);
    return first.value * 100 + n * 10 + tail;
}
template <class T> inline int tail_of(int n, ...) {
    va_list ap; va_start(ap, n); T tail = va_arg(ap, T); va_end(ap);
    return n * 10 + tail.value;
}
struct Holder {
    int k = 1;
    template <class T> int member(T first, ...) {
        va_list ap; va_start(ap, first); int tail = va_arg(ap, int); va_end(ap);
        return k + first.value + tail;
    }
    template <class T> static int stat(T first, ...) {
        va_list ap; va_start(ap, first); int tail = va_arg(ap, int); va_end(ap);
        return first.value + tail;
    }
};
struct Build {
    int sum;
    Build(int n, ...) { va_list ap; va_start(ap, n); sum = n + va_arg(ap, int); va_end(ap); }
};
template <class T> struct BuildT {
    int sum;
    BuildT(int n, ...) { va_list ap; va_start(ap, n); sum = n + va_arg(ap, int); va_end(ap); }
};
}
