#pragma once
// ANONSMAMB: a header reached through two import groups; each group owns its own copy of these
// anonymous-namespace class statics. A CFlat access to the member is ambiguous across groups.
namespace anonsmamb_nn { namespace { struct AnonSmambNc { static inline int s = 20; static int f() { return 3; } static const int c = 4; struct In { static inline int t = 3; }; }; } }
namespace { struct AnonSmambTs { static inline int s = 20; static int f() { return 3; } static const int c = 4; }; }
namespace { struct AnonSmambTo { struct Ti { static inline int u = 4; }; }; }
