#pragma once
// C++ reference and pointer members whose referent class is first read through the member.
#include <string>
#include <vector>
#include <functional>

namespace refmemread
{
struct Cs { const std::string& s; int k; };
struct Cv { const std::vector<int>& v; int k; };
struct Cf { const std::function<int(int)>& f; int k; };
struct Ms { std::string& s; int k; };
struct Cp { std::string* p; int k; };

struct FnHold { std::function<int(int)> f; };
inline std::string gStr = "abc";
inline std::vector<int> gVec = {1, 2, 3};
inline FnHold gFh = { [](int y) { return y + 3; } };

inline Cs mkCs() { return Cs{ gStr, 2 }; }
inline Cf mkCf() { return Cf{ gFh.f, 3 }; }
inline int strLen(const std::string& x) { return (int)x.size(); }

// Reference-to-std::function members passed on as arguments (round 2).
struct Ctk { int k; int take(std::function<int(int)> g) const { return g(4) + k; } };
struct Wrap { std::function<int(int)> f; Wrap(std::function<int(int)> g) : f(g) {} };
struct Pf { const std::function<int(int)>* p; int k; };
inline int valFn(std::function<int(int)> g) { return g(4); }
inline int cref(const std::function<int(int)>& g) { return g(4); }
inline std::function<int(int)> retFn(Cf c) { return c.f; }
template <typename F> int tmplFn(F g) { return g(4); }

// A pointer member keeps its pointee const when its class is first named by the read.
template <typename T> struct Sel { T n; T s() { return 1; } T s() const { return 2; } void put(T x) { n = x; } };
struct Osl { const Sel<int>* p; const Sel<int>& r; Sel<int>* w; };
inline Sel<int> gSel = { 5 };
inline Osl mkOsl() { return Osl{ &gSel, gSel, &gSel }; }

// Pointer and reference types inside the referent's template arguments.
inline int gFive = 5;
inline std::vector<int*> gPtrs = { &gFive };
inline std::function<int(int*)> gDeref = [](int* p) { return *p; };
struct Rta { const std::vector<int*>& v; std::function<int(int*)>& f; };
inline Rta mkRta() { return Rta{ gPtrs, gDeref }; }

// A std::function signature with a reference parameter has no CFlat name, alone or inside a template.
inline std::function<int(const std::string&)> gLen = [](const std::string& s) { return (int)s.size(); };
inline std::vector<std::function<int(const std::string&)>> gLens = { gLen };
struct Rsig { const std::function<int(const std::string&)>& f; const std::vector<std::function<int(const std::string&)>>& v; };
inline Rsig mkRsig() { return Rsig{ gLen, gLens }; }
}
