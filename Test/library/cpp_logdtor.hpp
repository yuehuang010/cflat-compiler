#pragma once
namespace cpp_logdtor {
inline int side = 0;
inline int ctors = 0;
inline int dtors = 0;
inline int copies = 0;
inline int moves = 0;
inline int orCalls = 0;
inline int andCalls = 0;

inline void reset()
{
    side = ctors = dtors = copies = moves = orCalls = andCalls = 0;
}

struct RI
{
    int x;
    RI(int value) : x(value) { ++ctors; }
    RI(const RI& other) : x(other.x) { ++ctors; ++copies; }
    RI(RI&& other) : x(other.x) { ++ctors; ++moves; }
    ~RI() { ++dtors; }
    operator bool() const { return x != 0; }
};

inline RI operator||(const RI& left, const RI& right)
{
    ++orCalls;
    return RI(left.x + right.x + 2);
}

inline RI operator&&(const RI& left, const RI& right)
{
    ++andCalls;
    return RI(left.x * right.x + 1);
}

inline RI mkRI(int value)
{
    ++side;
    return RI(value);
}

struct Bool
{
    int x;
    Bool(int value) : x(value) { ++ctors; }
    Bool(const Bool& other) : x(other.x) { ++ctors; ++copies; }
    Bool(Bool&& other) : x(other.x) { ++ctors; ++moves; }
    ~Bool() { ++dtors; }
    operator bool() const { return x != 0; }
};

inline Bool mkBool(int value)
{
    ++side;
    return Bool(value);
}
}
