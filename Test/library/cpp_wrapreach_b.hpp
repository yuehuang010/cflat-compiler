// A more constrained overload of wreach::pick in ANOTHER import line, plus a class whose use
// makes a request of cpp_wrapreach_a.hpp's group include this header in that group's TU.
#pragma once
namespace wreach {
template <class T> requires (sizeof(T) == 8) int pick(T) { return 100; }
}
namespace wreachq {
struct Leaf { int v; Leaf(int x) : v(x) {} };
}
