struct CppBoolAndGlobalRI {
    int x;
    CppBoolAndGlobalRI(int value) : x(value) {}
    operator bool() const { return x != 0; }
};
inline bool operator&&(const CppBoolAndGlobalRI&, const CppBoolAndGlobalRI&) { return true; }
inline bool operator||(const CppBoolAndGlobalRI&, const CppBoolAndGlobalRI&) { return false; }
inline int cppBoolAndGlobalSe(int value) { return value; }
