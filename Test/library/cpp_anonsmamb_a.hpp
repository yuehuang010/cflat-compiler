#pragma once
#include "cpp_anonsmamb_sm.hpp"
inline void anonsmambWriteA(int v) { anonsmamb_nn::AnonSmambNc::s = v; AnonSmambTs::s = v; }
inline int anonsmambReadA() { return anonsmamb_nn::AnonSmambNc::s * 100 + AnonSmambTs::s; }
