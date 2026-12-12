#include "cpp_opaqueptr_never.hpp"
// Storage only: the record is defined in no TU that CFlat parses.
static int opq_never_storage[1] = {5};
OpqNeverDefined* opq_never_make() { return reinterpret_cast<OpqNeverDefined*>(opq_never_storage); }
OpqNeverDefined* opq_never_null() { return nullptr; }
int opq_never_pick(OpqNeverDefined* p) { return p ? *reinterpret_cast<int*>(p) : -1; }
