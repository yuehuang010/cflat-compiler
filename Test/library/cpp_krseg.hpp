#pragma once
#include <initializer_list>
namespace cpp_krseg {
struct KrsegRef { int v; KrsegRef(int& x, std::initializer_list<int> il) { x = 6; v = (int)il.size() + x; } };
struct KrsegConst { int v; KrsegConst(const int& x, std::initializer_list<int> il) { v = x + (int)il.size(); } };
struct KrsegField { int f; };
struct KrsegDouble { int v; KrsegDouble(double& x, std::initializer_list<int> il) { x = 6.0; v = (int)il.size(); } };
struct KrsegMulti { int v; KrsegMulti(int& x, std::initializer_list<int> il) { x = 6; v = (int)il.size(); } KrsegMulti(int a, int b, int c) { v = a + b + c; } };
enum KrsegEnum { KE0, KE1, KE7 = 7 };
enum class KrsegScoped { C0, C7 = 7 };
struct KrsegEnumRef { int v; KrsegEnumRef(KrsegEnum& x, std::initializer_list<int> il) { x = KE0; v = (int)il.size(); } };
struct KrsegScopedRef { int v; KrsegScopedRef(KrsegScoped& x, std::initializer_list<int> il) { x = KrsegScoped::C0; v = (int)il.size(); } };
struct KrsegEnumInt { int v; KrsegEnumInt(int& x, std::initializer_list<int> il) { x = 0; v = (int)il.size(); } };
struct KrsegRV { int v; KrsegRV(int& x, std::initializer_list<int> il) { x = 6; v = (int)il.size() + x; } KrsegRV(int x, std::initializer_list<int> il) { v = (int)il.size() + x + 100; } };
struct KrsegVal { int v; KrsegVal(int x, std::initializer_list<int> il) { v = (int)il.size() + x; } };
enum KrsegE1 { KA0, KA7 = 7 };
enum KrsegE2 { KB0, KB7 = 7 };
enum class KrsegEC8 : unsigned char { KC0, KC7 = 7 };
struct KrsegP { int v; KrsegP(KrsegE1& x, std::initializer_list<int>) : v(1) { x = KA0; } KrsegP(KrsegE2& x, std::initializer_list<int>) : v(2) { x = KB0; } };
struct KrsegRL2 { int v; KrsegRL2(KrsegE1& x, std::initializer_list<int>) : v(1) { x = KA0; } KrsegRL2(int, std::initializer_list<int>) : v(2) {} };
struct KrsegSC { int v; KrsegSC(KrsegEC8& x, std::initializer_list<int>) : v(1) { x = KrsegEC8::KC0; } };
struct KrsegNest { int v; KrsegNest(std::initializer_list<int> a, std::initializer_list<int> b) { v = (int)(a.size() * 10 + b.size()); } };
struct KrsegDtor { int* t; int v; KrsegDtor(int& x, std::initializer_list<int> il) : t(&x) { x = 6; v = (int)il.size() + x; } ~KrsegDtor() { *t += 100; } };
struct KrsegRLC { int v; KrsegRLC(KrsegEC8& x, std::initializer_list<int>) : v(1) { x = KrsegEC8::KC0; } KrsegRLC(int, std::initializer_list<int>) : v(2) {} };
struct KrsegReverse { int v; KrsegReverse(std::initializer_list<int> il, int& x) { x = 6; v = (int)il.size() + x; } };
}
