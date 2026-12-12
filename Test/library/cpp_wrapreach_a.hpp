// cpp-wrapper-request-group-omits-type-dependencies: an unconstrained template in its own import
// line. err_cpp_wrapper_outside_request_includes.cb pairs it with cpp_wrapreach_b.hpp.
#pragma once
namespace wreach {
template <class T> int pick(T) { return 1; }
}
