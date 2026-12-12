namespace cppms
{
    class Value
    {
    public:
        explicit Value(int v) : value(v) {}
        int get() const { return value; }
        int value;
    };

    inline int get(Value item) { return item.get() + 900; }

    class ParenValue
    {
    public:
        explicit ParenValue(int v) : value(v) {}
        int get() const { return value; }
        int value;
    };

    struct Cell
    {
        int x;
        explicit Cell(int v) : x(v) {}
    };

    class Chain
    {
    public:
        explicit Chain(int v) : value(v) {}
        Cell get() const { return Cell(value); }
        int value;
    };

    struct Plain
    {
        int value;
        explicit Plain(int v) : value(v) {}
    };
}

namespace cppms::hidefld
{
    struct FieldBase { int q = 9; };
    struct MethodDerived : FieldBase { int q(int a, long) const { return 300 + a; } };
    struct MethodDerived2 : MethodDerived {};
    struct MethodBase
    {
        int q(int a) { return 100 + a; }
        int q(double a) { return 200 + (int)a; }
    };
    struct FieldDerived : MethodBase { int q = 11; };
    struct StaticDerived : FieldBase { static int q(int a) { return 500 + a; } };
    struct OverloadBase
    {
        int q(int a) { return 100 + a; }
        int q(double a) { return 200 + (int)(a * 10); }
    };
    struct OverloadDerived : OverloadBase { int q(double a) { return 300 + (int)(a * 10); } };
    struct UsingDerived : OverloadBase
    {
        using OverloadBase::q;
        int q(long a) { return 400 + (int)a; }
    };
    struct ConstDerived : FieldBase { int q(int a, long) const { return 500 + a; } };
    struct StaticDataDerived : MethodBase { static inline int q = 33; };
    struct NestedDerived : FieldBase { struct q { int marker; }; };
    struct UnrelatedNC { int v = 4; UnrelatedNC() {} UnrelatedNC(const UnrelatedNC&) = delete; };
    struct MT
    {
        int q(const UnrelatedNC& n, int) { return 100 + n.v; }
        template<class U> int q(U, long) { return 200; }
    };
}

inline int size(cppms::Plain item) { return item.value + 5; }
