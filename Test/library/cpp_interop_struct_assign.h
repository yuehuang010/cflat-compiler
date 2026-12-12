#pragma once
// Fixture for [cpp] struct assignment (CPPASSIGN): every counted special member bumps an inline counter.
namespace cppsa {
inline int copyCtors = 0;
inline int copyAssigns = 0;
inline int moveAssigns = 0;
inline int dtors = 0;
inline void reset() { copyCtors = 0; copyAssigns = 0; moveAssigns = 0; dtors = 0; }
inline int copy_ctor_count() { return copyCtors; }
inline int copy_assign_count() { return copyAssigns; }
inline int move_assign_count() { return moveAssigns; }
inline int dtor_count() { return dtors; }

// A user-declared destructor and copy assignment: no implicit move members, so `move` copies.
class Pub
{
public:
    int v = 1;
    Pub() {}
    Pub(const Pub& o) : v(o.v) { ++copyCtors; }
    Pub& operator=(const Pub& o) { v = o.v + 100; ++copyAssigns; return *this; }
    ~Pub() { ++dtors; }
};

// Copy assignment is protected: reachable from a derived class's implicit assignment only.
class Prot
{
public:
    int v = 1;
    Prot() {}
    Prot(const Prot& o) : v(o.v) {}
protected:
    Prot& operator=(const Prot& o) { v = o.v + 100; ++copyAssigns; return *this; }
};

// Move assignment is the only usable one; copy assignment is deleted.
class MoveOnly
{
public:
    int v = 1;
    MoveOnly() {}
    MoveOnly(MoveOnly&& o) : v(o.v) {}
    MoveOnly& operator=(MoveOnly&& o) { v = o.v + 50; ++moveAssigns; return *this; }
    MoveOnly& operator=(const MoveOnly&) = delete;
};

// An empty base (EBO: alloc size 1, no data): a derived field shares its offset 0.
class Empty
{
public:
    Empty() {}
    Empty(const Empty&) {}
    Empty& operator=(const Empty&) { ++copyAssigns; return *this; }
};
}
