#pragma once
#include <initializer_list>
#include <string>

namespace cpppick {

template<class A> int tl(A&) { return 2; }
inline int tl(long) { return 1; }

enum Ce : int { CRed = 3 };
inline int enum_ref(int&) { return 2; }
inline int enum_ref(long) { return 1; }
inline int enum_rv(const int&) { return 2; }
inline int enum_rv(int&&) { return 1; }

struct E { int value; E(int v) : value(v) {} };

struct NonBraceBase { int m(int x, int k) { return 1000 + x + k; } };
struct NonBrace : NonBraceBase {
    using NonBraceBase::m;
    int m(double x, int k) { return 2000 + (int)x + k; }
};

struct UsingBase { int m(std::initializer_list<long>, int k) { return 100 + k; } };
struct UsingDerived : UsingBase {
    using UsingBase::m;
    int m(std::initializer_list<E> values, int k)
    { return 300 + (int)values.size() * 10 + k; }
};

struct WorseBase {
    int m(std::initializer_list<long> values, int k)
    { return 400 + (int)values.size() * 10 + k; }
};
struct WorseDerived : WorseBase {
    using WorseBase::m;
    int m(std::initializer_list<int> values, int k)
    { return 500 + (int)values.size() * 10 + k; }
};

struct IntBase {
    int m(std::initializer_list<int> values, int k)
    { return 600 + (int)values.size() * 10 + k; }
};
struct LongBase {
    int m(std::initializer_list<long> values, int k)
    { return 700 + (int)values.size() * 10 + k; }
};
struct TwoBases : IntBase, LongBase {
    using IntBase::m;
    using LongBase::m;
    int m(std::initializer_list<long double> values, int k)
    { return 800 + (int)values.size() * 10 + k; }
};

struct TemplateBase {
    template<class T> int m(std::initializer_list<T>, int k) { return 900 + k; }
};
struct TemplateDerived : TemplateBase {
    using TemplateBase::m;
    int m(std::initializer_list<double> values, int k)
    { return 1000 + (int)values.size() * 10 + k; }
};

struct V { int value; V(int v) : value(v) {} };

struct MemberRank {
    int equal(int, int) { return 107; }
    template<class U> int equal(U, int) { return 207; }
    int template_better(int, long) { return 408; }
    template<class U> int template_better(U, int) { return 407; }
    int non_template_better(int, int) { return 507; }
    template<class U> int non_template_better(U, long) { return 508; }
    int class_tie(const V&, int);
    template<class U> int class_tie(U, long) { return 704; }
};

inline int MemberRank::class_tie(const V&, int) { return 703; }

inline int free_equal(int, int) { return 1007; }
template<class U> inline int free_equal(U, int) { return 1107; }
inline int free_template_better(int, long) { return 1308; }
template<class U> inline int free_template_better(U, int) { return 1307; }
inline int free_non_template_better(int, int) { return 1407; }
template<class U> inline int free_non_template_better(U, long) { return 1408; }

}

// LITARG: unsigned literal arguments that fit the parameter.
inline unsigned char litargCppU8(unsigned char value) { return value; }
inline unsigned short litargCppU16(unsigned short value) { return value; }

// WIDEID: a wide unsigned literal picks the unsigned long long overload (exact match).
inline int cpp_wideid_pick(long long) { return 1; }
inline int cpp_wideid_pick(unsigned long long) { return 2; }
inline int cf(unsigned long) { return 3; }
inline int cf(unsigned long long) { return 8; }
