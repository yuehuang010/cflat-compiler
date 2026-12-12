#pragma once
namespace { enum AsT { AsTA = 1, AsTB = 2 }; }
inline int asTake(AsT t) { return (int)t * 10; }
inline AsT asGet() { return AsTB; }
namespace { constexpr int AsK = 7; inline int asKv() { return AsK + 1; } }
