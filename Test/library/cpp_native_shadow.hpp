#pragma once
// Same name and parameters as a CFlat function in the importing file (C6): C++ code keeps its own.
inline int cxxShadowArea(int a, int b) { return a * b; }
inline int cxxShadowCall() { return cxxShadowArea(3, 4); }
inline int cxxShadowProto(int a, int b) { return a * b; }
