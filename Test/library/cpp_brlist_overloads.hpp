#pragma once
#include <initializer_list>
namespace brlist {
struct V { int v; V(int x) : v(x) {} };
struct W { int w; W(const V& x) : w(x.v) {} };
struct E { int v; explicit E(int x) : v(x) {} };
struct L { int v; L(int x) : v(x) {} L(std::initializer_list<int>) : v(100) {} };
enum Color { Red, Green, Blue };
struct EN { int v; EN(Color color) : v((int)color) {} };
inline int e(std::initializer_list<E>) { return 1; }
inline int e(std::initializer_list<V>) { return 2; }
inline int e1(std::initializer_list<E>) { return 1; }
inline int e1(std::initializer_list<int*>) { return 2; }
inline int l(std::initializer_list<L> xs) { int n = 0; for (const L& x : xs) n += x.v; return n; }
inline int l(std::initializer_list<int*>) { return -1; }
inline int en(std::initializer_list<EN>) { return 1; }
inline int en(std::initializer_list<V>) { return 2; }
inline int sum(std::initializer_list<V> xs) { int n = 0; for (const V& x : xs) n += x.v; return n; }
inline int sum(std::initializer_list<W> xs) { int n = 0; for (const W& x : xs) n += x.w; return n; }
inline int sum(std::initializer_list<int> xs) { int n = 0; for (int x : xs) n += x; return n; }
inline int sum(std::initializer_list<long> xs) { int n = 0; for (long x : xs) n += (int)x; return n; }
struct S {
  int m(std::initializer_list<V> xs, int) { return 1000 + sum(xs); }
  int m(std::initializer_list<int> xs, int) { return 2000 + sum(xs); }
  int n(std::initializer_list<V> xs) { return 3000 + sum(xs); }
  int n(std::initializer_list<long> xs) { return 4000 + sum(xs); }
  int p(std::initializer_list<int*> xs, int) { return 5000 + (int)xs.size(); }
  int p(std::initializer_list<V> xs, int) { return 6000 + sum(xs); }
  int r(std::initializer_list<W> xs, int) { return 7000 + sum(xs); }
  int r(std::initializer_list<V> xs, int) { return 8000 + sum(xs); }
  template<class T> int t(std::initializer_list<T> xs, int) { return 9000 + (int)xs.size(); }
  int t(std::initializer_list<V> xs, int) { return 10000 + sum(xs); }
  template<class T> int w(std::initializer_list<T>, int) { static_assert(sizeof(T) == 0, "boom"); return 0; }
  int w(std::initializer_list<V>, int) { return 10000; }
  int e1(std::initializer_list<E>) { return 1; }
  int e1(std::initializer_list<int*>) { return 2; }
};
inline int fm(std::initializer_list<V> xs, int) { return 1000 + sum(xs); }
inline int fm(std::initializer_list<int> xs, int) { return 2000 + sum(xs); }
inline int fn(std::initializer_list<V> xs) { return 3000 + sum(xs); }
inline int fn(std::initializer_list<long> xs) { return 4000 + sum(xs); }
inline int fp(std::initializer_list<int*> xs, int) { return 5000 + (int)xs.size(); }
inline int fp(std::initializer_list<V> xs, int) { return 6000 + sum(xs); }
inline int fr(std::initializer_list<W> xs, int) { return 7000 + sum(xs); }
inline int fr(std::initializer_list<V> xs, int) { return 8000 + sum(xs); }
}
