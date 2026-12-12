namespace cppbooland {
struct CppBoolAndRI {
    int x;
    CppBoolAndRI(int value) : x(value) {}
    operator bool() const { return x != 0; }
};
inline bool operator&&(const CppBoolAndRI&, const CppBoolAndRI&) { return true; }
inline bool operator||(const CppBoolAndRI&, const CppBoolAndRI&) { return false; }

struct CppBoolAndExplicitRI {
    int x;
    CppBoolAndExplicitRI(int value) : x(value) {}
    explicit operator bool() const { return x != 0; }
};
inline bool operator&&(const CppBoolAndExplicitRI&, const CppBoolAndExplicitRI&) { return true; }
inline bool operator||(const CppBoolAndExplicitRI&, const CppBoolAndExplicitRI&) { return false; }

struct CppBoolAndRINum {
    int x;
    CppBoolAndRINum(int value) : x(value) {}
    operator int() const { return x; }
};
inline bool operator<(const CppBoolAndRINum&, const CppBoolAndRINum&) { return true; }
inline bool operator==(const CppBoolAndRINum&, const CppBoolAndRINum&) { return true; }
inline int operator+(const CppBoolAndRINum&, const CppBoolAndRINum&) { return 77; }

inline int se(int value) { return value; }

struct CppBoolAndExactAnd {
    int x;
    CppBoolAndExactAnd(int value) : x(value) {}
    operator bool() const { return x != 0; }
};
inline bool operator&&(const CppBoolAndExactAnd&, int) { return true; }

struct CppBoolAndExactOr {
    int x;
    CppBoolAndExactOr(int value) : x(value) {}
    operator bool() const { return x != 0; }
};
inline bool operator||(const CppBoolAndExactOr&, int) { return false; }

struct CppBoolAndBoolOnly {
    operator bool() const { return true; }
};

struct CppBoolAndExplicitOnly {
    explicit operator bool() const { return true; }
};

struct CppBoolAndLessExact {
    int x;
    CppBoolAndLessExact(int value) : x(value) {}
    operator int() const { return x; }
};
inline bool operator<(const CppBoolAndLessExact&, int) { return true; }

struct CppBoolAndEqualExact {
    int x;
    CppBoolAndEqualExact(int value) : x(value) {}
    operator int() const { return x; }
};
inline bool operator==(const CppBoolAndEqualExact&, int) { return true; }

struct CppBoolAndPlusExact {
    int x;
    CppBoolAndPlusExact(int value) : x(value) {}
    operator int() const { return x; }
};
inline int operator+(const CppBoolAndPlusExact&, int) { return 77; }

struct CppBoolAndNumOnly {
    int x;
    CppBoolAndNumOnly(int value) : x(value) {}
    operator int() const { return x; }
};
}
