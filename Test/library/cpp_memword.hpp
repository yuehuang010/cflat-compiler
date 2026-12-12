namespace {
struct TS {
    static inline int s = 1;
    static int f() { return 2; }
    static int pick(int x) { return x + 100; }
    static int pick(long x) { return x + 200; }
    int g() { return 3; }
    int fld = 4;
};
}
namespace nm {
struct TS {
    static inline int s = 1;
    static int f() { return 2; }
    static int pick(int x) { return x + 100; }
    static int pick(long x) { return x + 200; }
    int g() { return 3; }
    int fld = 4;
    struct In { static inline int s = 3; };
};
}
