#pragma once
template<class T> int asTfxA(T x) { return (int)x + 5; }
namespace { template<class T> int asTfxB(T x) { return (int)x + 50; } }
