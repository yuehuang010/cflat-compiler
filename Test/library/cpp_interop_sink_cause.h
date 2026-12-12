#pragma once
// Two same-name, same-arity member templates whose bodies fail for different reasons: a stored
// refusal cause of one must never be printed for the other (err_cpp_struct_lvalue_sink.cb).
#include "cpp_interop_lvalue_sink.h"
class OtherSink
{
public:
    OtherSink() = default;
    OtherSink(const OtherSink&) = delete;
};
class ConstOnly
{
public:
    template <typename T> void add(const T& value) { T copy(value); (void)copy; }
    template <typename T> void add(T* value) { T copy(*value); (void)copy; }
};
// Same-name overloads print the same specialization name: OverloadBox::put2 fails in the long
// overload of cpsink::helper after put failed in the int one, so put2 still reports 'nosuch'.
class OverloadSink
{
public:
    OverloadSink() = default;
    OverloadSink(const OverloadSink&) = delete;
};
namespace cpsink
{
template <typename T> void helper(const T& t, int) { T copy(t); (void)copy; }
template <typename T> void helper(const T& t, long) { t.nosuch(); }
template <typename T> void other(const T& t) { t.alsonot(); }
}
class OverloadBox
{
public:
    template <typename T> void put(const T& t) { cpsink::helper(t, 0); }
    template <typename T> void put2(const T& t) { cpsink::helper(t, 0L); cpsink::other(t); }
};
// Both helper overloads fail with the same text and the same innermost note; only the error's
// location tells put2's own failure apart from put's (served by the cache on a warm compile).
namespace cpsink2
{
template <typename T> void helper(const T& t, int) { T copy(t); (void)copy; }
template <typename T> void helper(const T& t, long) { T other(t); (void)other; }
template <typename T> void other(const T& t) { t.alsonot(); }
}
class SameTextBox
{
public:
    template <typename T> void put(const T& t) { cpsink2::helper(t, 0); }
    template <typename T> void put2(const T& t) { cpsink2::helper(t, 0L); cpsink2::other(t); }
};
template <typename T> class SameTextVerdictBox
{
public:
    void put(const T& t) { cpsink2::helper(t, 0); }
};
class SameTextLiveBox
{
public:
    template <typename T> void put2(const T& t) { cpsink2::helper(t, 0L); cpsink2::other(t); }
};
// Each member template's local class prints as 'L': two specializations of cpsink3::f fail at one
// location with one text and one note, so only the instantiation itself tells them apart.
namespace cpsink3
{
template <typename T> void f(const T& t) { t.nosuch(); }
template <typename T> void other(const T& t) { t.alsonot(); }
}
class LocalTypeBox
{
public:
    template <typename T> void put(const T& t) { struct L { int a; }; cpsink3::f(L{}); }
    template <typename T> void put2(const T& t)
    {
        struct L { int a; };
        cpsink3::f(L{});
        cpsink3::other(t);
    }
};
// test.sh (15): one program's stored verdict for put(int) must lend no key to another program's
// put(long), whose cause has the same text, nor hide put3's own int-overload failure.
namespace cpsink4
{
template <typename T> void helper(const T& t, int) { T copy(t); (void)copy; }
template <typename T> void helper(const T& t, long) { T copy(t); (void)copy; }
template <typename T> void other(const T& t) { t.alsonot(); }
}
template <typename T> class SharedHelperBox
{
public:
    void put(const T& t, int) { cpsink4::helper(t, 0); }
    void put(const T& t, long) { cpsink4::helper(t, 0L); }
};
class SharedHelperLive
{
public:
    template <typename T> void put3(const T& t) { cpsink4::helper(t, 0); cpsink4::other(t); }
};
