#pragma once
namespace tp
{
    template <class T> struct TT
    {
        static int f() { return 7; }
        struct In
        {
            static int h() { return 8; }
            static inline int d = 9;
            static int o(int x) { return 31; }
            static int o(double x) { return 32; }
            struct Deep { static int z() { return 10; } };
        };
    };
    template <class A, class B> struct TT2
    {
        struct In
        {
            static int h() { return 18; }
            static inline int d = 19;
            struct Deep { static int z() { return 20; } };
        };
    };
}
namespace ns { struct X { int v; }; struct Y { int v; }; struct A { struct B { static int h() { return 41; } }; }; }
namespace tpd
{
    template <class T> struct TD
    {
        struct In
        {
            struct R { int v; };
            static int h() { return 50; }
            static inline int d = 51;
            static inline const int cd = 52;
            static constexpr int ce = 53;
            static R mk() { return R{54}; }
        };
    };
}
