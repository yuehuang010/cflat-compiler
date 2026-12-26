#pragma once

namespace cppownmethod
{
    class ProtectedBase
    {
    protected:
        int prot() { return 3; }
    };
}

// T164 DTORORDER: construction/destruction ordinal log for C++ class members held by CFlat values.
// E's id is its construction ordinal (1-based), so a destruction sequence reads back as digits.
// C++ destroys members and array elements in reverse construction order; the legs assert that.
namespace dtororder {
struct Boom { int at; };
inline int& nseq() { static int v = 0; return v; }
inline unsigned& ctor_seq() { static unsigned v = 0; return v; }
inline unsigned& dtor_seq() { static unsigned v = 0; return v; }
inline int& throw_at() { static int v = -1; return v; }
inline int& first_dtor() { static int v = 0; return v; }
inline int& last_dtor() { static int v = 0; return v; }
inline int& dtor_seen() { static int v = 0; return v; }
inline int& dtor_out_of_order() { static int v = 0; return v; }
inline void reset()
{
    nseq() = 0; ctor_seq() = 0; dtor_seq() = 0; throw_at() = -1;
    first_dtor() = 0; last_dtor() = 0; dtor_seen() = 0; dtor_out_of_order() = 0;
}
inline void throw_at_ordinal(int n) { throw_at() = n; }
inline int ctor_log() { return static_cast<int>(ctor_seq() % 1000000000u); }
inline int dtor_log() { return static_cast<int>(dtor_seq() % 1000000000u); }
// Summary of the destruction order of a run of E's: first destroyed id, last destroyed id, and
// the count of destructions that did not step down by one. Reverse order gives out_of_order 0.
inline int dtor_summary() { return first_dtor() * 100 + last_dtor() + dtor_out_of_order() * 10000; }
inline void note(int k) { dtor_seq() = dtor_seq() * 10u + static_cast<unsigned>(k); }
struct E {
    int id;
    E() : id(0)
    {
        ++nseq();
        if (nseq() == throw_at()) throw Boom{nseq()};
        id = nseq();
        ctor_seq() = ctor_seq() * 10u + static_cast<unsigned>(id);
    }
    ~E()
    {
        dtor_seq() = dtor_seq() * 10u + static_cast<unsigned>(id);
        if (dtor_seen() == 0) first_dtor() = id;
        else if (id != last_dtor() - 1) dtor_out_of_order()++;
        last_dtor() = id;
        dtor_seen()++;
    }
};
inline int guard(int (*f)())
{
    try { return f(); } catch (Boom&) { return -1; }
}
}

// FLDBYTES: a self-referential C++ member (its address is its identity) with a live count, so a
// bit-copied or leaked object shows as a wrong ok() or a nonzero live().
#include <list>
namespace fldbytes {
inline int& live() { static int n = 0; return n; }
inline int& badDtors() { static int n = 0; return n; }
struct Self {
    Self* me;
    int v;
    Self() : me(this), v(7) { ++live(); }
    Self(int a) : me(this), v(a) { ++live(); }
    Self(const Self& o) : me(this), v(o.v) { ++live(); }
    Self(Self&& o) : me(this), v(o.v) { ++live(); }
    ~Self() { if (me != this) ++badDtors(); --live(); }
    int ok() const { return me == this ? v : -777; }
};
struct Chain { Self mk(int a) const { return Self(a + 1); } };
inline Chain chain() { return Chain(); }
inline Self make(int a) { return Self(a); }
inline Self make_or_throw(int a) { if (a < 0) throw dtororder::Boom{a}; return Self(a); }
inline std::list<int> one(int a) { std::list<int> l; l.push_back(a); return l; }
inline int suml(const std::list<int>& l) { int s = 0; for (int x : l) s += x; return s; }
inline Self operator-(const Self& a) { return Self(a.v + 40); }
struct Held { Self s; int n; };
inline Held held(int a) { return Held{ Self(a), a }; }
struct Two { Self e[2]; Self& operator[](int i) { return e[i]; } };
inline Two two(int a) { return Two{ { Self(a), Self(a + 1) } }; }
}
