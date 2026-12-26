// CONSTAUTO: an `auto z = 65;` local is an i8 in CFlat; every C++ use still reads the literal's int.
#pragma once
#include <sstream>
#include <string>
#include <type_traits>

namespace autolit {
inline int pick(int) { return 1; }
inline int pick(char) { return 2; }
inline int pick(signed char) { return 3; }
inline int pick(short) { return 4; }
inline int pick(long) { return 5; }
inline int pick(double) { return 6; }
inline int wide(long) { return 1; }
inline int wide(double) { return 2; }
inline int ref(const int& p) { return p; }
inline void setNarrow(signed char& p) { p = 77; }
inline void setShort(short& p) { p = 1234; }
inline void setBool(bool& p) { p = !p; }
template <class T> int kind(T) { return std::is_same_v<T, int> ? 1 : std::is_same_v<T, long> ? 2 : 0; }
template <class... A> std::string cat(A&&... a) { std::ostringstream o; ((o << a << ","), ...); return o.str(); }
struct Num {
    int from;
    Num(char) : from(1) {}
    Num(int) : from(2) {}
    Num(bool) : from(3) {}
    int operator*(signed char) const { return 1; }
    int operator*(int) const { return 2; }
    int operator%(const int& r) const { return r; }
    bool operator==(const int& r) const { return from == r; }
};
}
