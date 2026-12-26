// Templates that take two closures and return one: the result has that closure's class.
#pragma once
#include <functional>
namespace lamgen_pick {
template <class F, class G> G second(F, G g) { return g; }
template <class It, class F, class G> G each_two(It a, It b, F f, G g) { for (; a != b; ++a) { f(*a); g(*a); } return g; }
template <class F, class G> auto compose(F f, G g) { return [f, g](int x) { return g(f(x)); }; }
template <class F, class G> std::function<int(int)> composed(F f, G g) { return [f, g](int x) { return g(f(x)); }; }
}
