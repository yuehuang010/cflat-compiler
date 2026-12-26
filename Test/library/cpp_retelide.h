// C++ fixture for return elision (RETELIDE): a counted value class returned by value, a branch
// between two named locals, a by-value parameter moved into a local, and a throw between the
// local's construction and its return. Header-only; counts are read back by test_cpp_interop_bridge.cb.
// Oracle: the same shapes in plain C++ under clang++ -std=c++20 (counts pinned by the legs).
#include <initializer_list>
#include <memory>
#include <string>
namespace retelide {
struct RS_Stats {
    inline static int ctor = 0;
    inline static int copy = 0;
    inline static int move = 0;
    inline static int dtor = 0;
    inline static int bad = 0;   // touches of a destroyed or never-built RS (magic poisoned by ~RS)
    static void reset() { ctor = copy = move = dtor = bad = 0; }
};

struct RS {
    int value;
    unsigned magic = 0xBEEF;
    RS() : value(0) { ++RS_Stats::ctor; }
    RS(int x) : value(x) { ++RS_Stats::ctor; }
    RS(const RS& other) : value(other.value) { if (other.magic != 0xBEEF) ++RS_Stats::bad; ++RS_Stats::copy; }
    RS(RS&& other) : value(other.value) { if (other.magic != 0xBEEF) ++RS_Stats::bad; ++RS_Stats::move; }
    ~RS() { if (magic != 0xBEEF) ++RS_Stats::bad; magic = 0xDEAD; ++RS_Stats::dtor; }
};

struct PV { int value; PV(int x) : value(x) {} ~PV() {} private: PV(const PV&); PV(PV&&); int get() const { return value; } };
struct PM { int value; PM(int x) : value(x) {} PM(const PM&) = delete; ~PM() {} private: PM(PM&&); };

inline void boom(int t) { if (t) throw 1; }

typedef int (*Cb)(int);
inline int guarded(Cb f, int x) { try { return f(x); } catch (int e) { return -e; } }
}

namespace retbrace {
struct Stats {
    inline static int ctor = 0;
    inline static int copy = 0;
    inline static int move = 0;
    inline static int dtor = 0;
    static void reset() { ctor = copy = move = dtor = 0; }
};
struct Pair {
    int value;
    Pair(int a, int b) : value(a + b) { ++Stats::ctor; }
    Pair(int a) : value(a) { ++Stats::ctor; }
    Pair(const Pair& other) : value(other.value) { ++Stats::copy; }
    Pair(Pair&& other) : value(other.value) { ++Stats::move; }
    ~Pair() { ++Stats::dtor; }
};
struct ExplicitPair {
    int value;
    explicit ExplicitPair(int a, int b) : value(a + b) {}
};
struct Aggregate { int first; int second; };
struct Inner { int value; Inner(int x) : value(x) {} };
struct Outer { int value; Outer(Inner x) : value(x.value + 10) {} };
struct CopyOnly {
    int value;
    CopyOnly(int x) : value(x) {}
    CopyOnly(const CopyOnly&) = default;
    CopyOnly(CopyOnly&&) = delete;
};
struct MoveOnly {
    int value;
    MoveOnly(int x) : value(x) {}
    MoveOnly(const MoveOnly&) = delete;
    MoveOnly(MoveOnly&&) = default;
};
struct Text { std::string value; Text(std::string text) : value(text) {} };
struct Throwing { int value; Throwing(int x) : value(x) { if (x < 0) throw x; } };
// CXXLIST3 (sole call element into a by-value class parameter; clang builds the call in the parameter).
struct Val { int value; Val(int n) : value(n) { ++Stats::ctor; } Val(const Val& o) : value(o.value) { ++Stats::copy; }
    Val(Val&& o) noexcept : value(o.value) { ++Stats::move; } ~Val() { ++Stats::dtor; } };
struct ValHolder { int value; ValHolder(Val v) : value(v.value) {} };
struct NoMove { int value; NoMove(int n) : value(n) { ++Stats::ctor; } NoMove(const NoMove&) = delete;
    NoMove(NoMove&&) = delete; ~NoMove() { ++Stats::dtor; } };
struct NoMoveHolder { int value; NoMoveHolder(NoMove n) : value(n.value) {} };
struct ExplicitValHolder { int value; explicit ExplicitValHolder(Val v) : value(v.value) {} };
struct ListValHolder { int value; ListValHolder(Val v) : value(v.value) {}
    ListValHolder(std::initializer_list<Val> l) : value(100 + (int)l.size()) {} };
struct UniqueHolder { int value; UniqueHolder(std::unique_ptr<int> p) : value(*p) {} };
struct ThrowValHolder { int value; ThrowValHolder(Val v) : value(v.value) { if (v.value < 0) throw 1; } };
inline Val val_make(int n) { return Val(n); }
// Neither copyable nor movable, buildable from a Val: a call returning it must land in the return slot.
struct FixedVal { int value; FixedVal(Val v) : value(v.value) {} FixedVal(const FixedVal&) = delete; FixedVal(FixedVal&&) = delete;
    ~FixedVal() {} };
// A C++ base whose static method is called unqualified from a derived struct.
struct FixedBase { int b = 0; static FixedVal mk(int n) { return FixedVal(Val(n + 80)); } virtual ~FixedBase() {} };
inline FixedVal fixed_make(int n) { return FixedVal(Val(n)); }
inline NoMove nomove_make(int n) { return NoMove(n); }
inline std::unique_ptr<int> unique_make(int n) { return std::make_unique<int>(n); }
}
