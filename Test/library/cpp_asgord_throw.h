#pragma once
// A destination call that throws after the right side ran, and a catcher for it.
inline int asgOrdThrow(int x) { if (x) throw x; return 0; }
inline int asgOrdGuard(int (*fn)()) { try { return fn(); } catch (int e) { return -e; } }
