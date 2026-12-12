#pragma once
// ANONTPL: asTfxA is unnamed-namespace here and named in cpp_anontpl_y.hpp; asTfxB the other way round.
namespace { template<class T> int asTfxA(T x) { return (int)x + 50; } }
template<class T> int asTfxB(T x) { return (int)x + 5; }
