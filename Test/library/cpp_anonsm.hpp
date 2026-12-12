#pragma once
namespace ansmA { namespace { struct Ns { static inline int s = 20; }; } }
namespace ansmB { namespace { struct Ns { static inline int s = 20; }; } }
namespace ansmC { struct P { int x; }; namespace { struct Ns { static inline P p = {7}; }; } }
namespace ansmD { namespace { namespace { struct Ns { static inline int s = 20; }; } } }
namespace ansmE { struct Ns { static inline int s = 20; }; }
inline int ansmGetA() { return ansmA::Ns::s; }
