#pragma once

namespace cppunreqptr {
template<class T> struct Box { T v; };
struct O { Box<int>* nul(); Box<int>* ptr(); Box<long>* wide(); };
inline Box<int> intBox{37};
inline Box<long> longBox{73};
inline Box<int>* O::nul() { return nullptr; }
inline Box<int>* O::ptr() { return &intBox; }
inline Box<long>* O::wide() { return &longBox; }
template<class T> struct Pair { T v; T w; };
struct Q { Pair<int>* arr(); };
inline Pair<int> pairs[2] = {{37,38},{39,40}};
inline Pair<int>* Q::arr() { return &pairs[0]; }
}
