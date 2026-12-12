#include <compare>

namespace spaceqne_fixne {
struct DeletedEq {
    int value;
    DeletedEq(int x) : value(x) {}
    bool operator==(const DeletedEq&) const = delete;
};

struct NoViableEq {
    int value;
    bool operator==(const NoViableEq&) const = default;
};
inline NoViableEq makeNoViableEq() { return {}; }

struct NoEquality {
    int value;
    explicit NoEquality(int x) : value(x) {}
};

struct GeneratedDeletedEq {
    NoEquality value;
    GeneratedDeletedEq(int x) : value(x) {}
    auto operator<=>(const GeneratedDeletedEq&) const = default;
};

struct FreeDeletedEq {
    int value;
    FreeDeletedEq(int x) : value(x) {}
};
bool operator==(const FreeDeletedEq&, const FreeDeletedEq&) = delete;

struct NoOp {
    int value;
    NoOp(int x) : value(x) {}
};
}
