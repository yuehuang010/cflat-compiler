#pragma once

namespace cpppick {

struct PickNC { PickNC() = default; PickNC(const PickNC&) = delete; };
namespace detail {
template<class T> void helper(const T& value, int) { T copy(value); (void)copy; }
}
struct MemberTie {
    void q(const PickNC& value, int) { detail::helper(value, 0); }
    template<class U> int q(U, long) { return 3; }
};

}
