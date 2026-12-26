#pragma once

// `_ = c ? move a : move b;` over C++ classes. Counts are pinned to clang++ -std=c++20 running
// `T(c ? std::move(a) : std::move(b));`.
namespace cppdm
{
    inline int moves = 0;
    inline int copies = 0;
    inline int picks = 0;
    inline int dtors = 0;
    inline void reset() { moves = 0; copies = 0; picks = 0; dtors = 0; }
    inline int move_count() { return moves; }
    inline int copy_count() { return copies; }
    inline int pick_count() { return picks; }
    inline int dtor_count() { return dtors; }

    struct Counted
    {
        int value;
        Counted(int v = 0) : value(v) {}
        Counted(const Counted& o) : value(o.value) { ++copies; }
        Counted(Counted&& o) : value(o.value) { ++moves; }
        ~Counted() { ++dtors; }
    };

    // No move ctor: clang picks the forwarding template for an xvalue, never the copy ctors.
    struct Forwarding
    {
        int value;
        Forwarding(int v) : value(v) {}
        Forwarding(Forwarding& o) : value(o.value) { ++copies; }
        Forwarding(const Forwarding& o) : value(o.value) { ++copies; }
        template<class U> Forwarding(U&& o) : value(o.value) { ++picks; }
        ~Forwarding() { ++dtors; }
    };

    struct DeletedMove
    {
        int value;
        DeletedMove(int v) : value(v) {}
        DeletedMove(const DeletedMove& o) : value(o.value) { ++copies; }
        DeletedMove(DeletedMove&&) = delete;
        ~DeletedMove() { ++dtors; }
    };

    // Returned in a register: no temporary owns the result, the discarding statement does.
    struct [[clang::trivial_abi]] Registered
    {
        int value;
        Registered(int v = 0) : value(v) {}
        Registered(const Registered& o) : value(o.value) { ++copies; }
        Registered(Registered&& o) : value(o.value) { ++moves; }
        ~Registered() { ++dtors; }
    };
    inline Registered make_registered(int v) { return Registered(v); }
    struct RegisteredMaker
    {
        Registered make(int v) { return Registered(v); }
    };

    struct Shape
    {
        int sides = 1;
        virtual int area() = 0;
        virtual ~Shape() { ++dtors; }
    };
    struct Square : Shape
    {
        int area() override { return 4; }
    };
}
