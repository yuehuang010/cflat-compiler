#pragma once
#include "cpp_anonsmamb_sm.hpp"
inline void anonsmambWriteB(int v) { anonsmamb_nn::AnonSmambNc::s = v; AnonSmambTs::s = v; }
inline int anonsmambReadB() { return anonsmamb_nn::AnonSmambNc::s * 100 + AnonSmambTs::s; }
