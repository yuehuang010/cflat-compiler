#pragma once

namespace cpppickfr {

struct PickNC { PickNC() = default; PickNC(const PickNC&) = delete; };
namespace detail {
template<class T> void helper(const T& value, int) { T copy(value); (void)copy; }
}
// Free-function tie: the non-template wins on the exact int, then its body copies.
inline void fq(const PickNC& value, int) { detail::helper(value, 0); }
template<class U> int fq(U, long) { return 3; }
// Class-template member: the body fails only when instantiated (clang oracle: same diagnostic).
template<class T> struct MemberTieT {
    int q(const T& value, int) { T copy(value); (void)copy; return 1; }
    template<class U> int q(U, long) { return 3; }
    static int sq(const T& value, int) { T copy(value); (void)copy; return 51; }
    template<class U> static int sq(U, long) { return 52; }
};

}
