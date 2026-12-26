#pragma once
// VIRTBRACE fixtures: a C++ member call inside a brace list (or a nested, return, new or
// array brace) must reach the same callee as the direct call: a virtual method through its
// vtable slot, a base subobject through its `this` offset. Used by test_cpp_interop_bridge.cb.
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace cppvirt
{
    struct [[clang::trivial_abi]] T
    {
        int v;
        T(int x) : v(x) {}
        T(const T& o) : v(o.v) {}
        ~T() {}
    };

    inline int live = 0;
    struct N
    {
        int v;
        N() : v(0) { ++live; }
        N(int x) : v(x) { ++live; }
        N(const N& o) : v(o.v) { ++live; }
        ~N() { --live; }
    };

    struct Arg { int v; };

    struct Other
    {
        int tagO = 42;
        virtual ~Other() {}
        virtual int o() { return 1; }
        int getTag() const { return tagO; }
        N gn() { return N(tagO); }
        virtual N on() { return N(1); }
    };

    struct Base
    {
        int tag = 1;
        virtual ~Base() {}
        virtual std::string s() { return "base"; }
        virtual N n() { return N(3); }
        virtual T t() { return T(3); }
        virtual std::unique_ptr<int> u() { return std::make_unique<int>(3); }
        virtual std::vector<int> w() { return std::vector<int>{ 3 }; }
        virtual int i() { return 3; }
        virtual int byval(Arg a, int k = 5) { return a.v + k; }
        virtual int byref(const Arg& a) { return a.v; }
        virtual int cm() const { return 5; }
        virtual N cn() const { return N(5); }
        virtual N na(Arg a, int k = 5) { return N(a.v + k); }
        virtual N nr(const Arg& a) { return N(a.v); }
        virtual int po(Other* o) { return o->getTag(); }
        virtual int pro(const Other& o) { return o.getTag(); }
        N cg() const { return N(8); }
        virtual Base* self() { return this; }
    };

    struct Der : Base, Other
    {
        std::string s() override { return "der"; }
        N n() override { return N(4); }
        T t() override { return T(4); }
        std::unique_ptr<int> u() override { return std::make_unique<int>(4); }
        std::vector<int> w() override { return std::vector<int>{ 4 }; }
        int i() override { return 4; }
        int byval(Arg a, int k = 5) override { return a.v + k + 100; }
        int byref(const Arg& a) override { return a.v + 100; }
        int cm() const override { return 6; }
        N cn() const override { return N(6); }
        N na(Arg a, int k = 5) override { return N(a.v + k + 100); }
        N nr(const Arg& a) override { return N(a.v + 100); }
        int po(Other* o) override { return o->getTag() + 1000; }
        int pro(const Other& o) override { return o.getTag() + 1000; }
        Der* self() override { return this; }
        int o() override { return 2; }
        N on() override { return N(22); }
    };

    struct VBase
    {
        int vtag = 7;
        virtual ~VBase() {}
        virtual int vf() { return 1; }
        virtual N vn() { return N(9); }
    };
    struct VDer : virtual VBase
    {
        int vf() override { return 2; }
        N vn() override { return N(10); }
    };

    struct Abs
    {
        virtual ~Abs() {}
        virtual int pv() = 0;
        virtual N pn() = 0;
    };
    struct Impl : Abs
    {
        int pv() override { return 7; }
        N pn() override { return N(7); }
    };

    struct Wrap : Base { int wv = 0; };

    inline Der* derObj() { static Der d; return &d; }
    inline Base* der() { return derObj(); }
    inline Other* otherp() { return derObj(); }
    inline VBase* vbase() { static VDer d; return &d; }
    inline Abs* abs() { static Impl d; return &d; }
    inline std::unique_ptr<Base> up() { return std::make_unique<Der>(); }

    // A derived pointer argument reaches a second base: the callee reads Other::otag.
    struct ArgOther { int otag = 42; virtual ~ArgOther() {} };
    struct ArgBase
    {
        int btag = 1;
        virtual ~ArgBase() {}
        virtual N vp(ArgOther* o) { return N(o->otag); }
        N np(ArgOther* o) { return N(o->otag); }
        virtual N vr(const ArgOther& o) { return N(o.otag); }
    };
    struct ArgDer : ArgBase, ArgOther
    {
        N vp(ArgOther* o) override { return N(o->otag + 1000); }
    };
    inline ArgDer* argDer() { static ArgDer d; return &d; }
    inline N argFree(ArgOther* o) { return N(o ? o->otag : -7); }

    struct HS { std::string t; int k; };
    struct HN { N t; int k; };
    struct HT { T t; int k; };
    struct HU { std::unique_ptr<int> t; int k; };
    struct HW { std::vector<int> t; int k; };
    struct HP { Base* t; int k; };
    struct HI { int t; int k; };
}
