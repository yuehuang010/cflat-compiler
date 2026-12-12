#pragma once
namespace gidef2_fld {
inline int nextResourceId = 0;
inline bool releasedResources[4096] = {};
inline int rnCtors = 0;
inline int rnCopies = 0;
inline int rnMoves = 0;
inline int rnDtors = 0;
inline int rnLive = 0;
inline int rnDuplicateReleases = 0;
inline void resetRN() {
    rnCtors = rnCopies = rnMoves = rnDtors = rnLive = rnDuplicateReleases = 0;
}
inline int rnCtorCount() { return rnCtors; }
inline int rnCopyCount() { return rnCopies; }
inline int rnMoveCount() { return rnMoves; }
inline int rnDtorCount() { return rnDtors; }
inline int rnLiveCount() { return rnLive; }
inline int rnDuplicateReleaseCount() { return rnDuplicateReleases; }

struct RN {
    int value;
    int* resource;
    int resourceId;
    RN(int v) : value(v), resource(new int(v)), resourceId(nextResourceId++) {
        releasedResources[resourceId] = false;
        ++rnCtors;
        ++rnLive;
    }
    RN(const RN& other) : value(other.value), resource(new int(other.value)),
                          resourceId(nextResourceId++) {
        releasedResources[resourceId] = false;
        ++rnCtors;
        ++rnCopies;
        ++rnLive;
    }
    RN(RN&& other) noexcept : value(other.value), resource(other.resource),
                              resourceId(other.resourceId) {
        other.resource = nullptr;
        ++rnCtors;
        ++rnMoves;
        ++rnLive;
    }
    ~RN() {
        ++rnDtors;
        if (resource == nullptr) return;
        if (releasedResources[resourceId]) {
            ++rnDuplicateReleases;
            return;
        }
        releasedResources[resourceId] = true;
        delete resource;
        --rnLive;
    }
};

inline RN gRN(71);
inline RN moveFieldSource(83);
inline RN moveLocalSource(83);
inline RN makeRN() { return RN(73); }
inline RN* rnPtr() { return &gRN; }

struct Other { int value; };
inline Other other{103};
inline Other* otherPtr() { return &other; }
inline int fromCtors = 0;
inline int fromDtors = 0;
inline int fromLive = 0;
inline void resetFrom() { fromCtors = fromDtors = fromLive = 0; }
inline int fromCtorCount() { return fromCtors; }
inline int fromDtorCount() { return fromDtors; }
inline int fromLiveCount() { return fromLive; }
struct FromOther {
    int value;
    FromOther(const Other& source) : value(source.value) { ++fromCtors; ++fromLive; }
    ~FromOther() { ++fromDtors; --fromLive; }
};

struct Amb { int value; Amb(void*) : value(1) {} Amb(const char*) : value(2) {} };
struct ExplicitOnly { int value; explicit ExplicitOnly(void*) : value(3) {} };
struct NoMatch { int value; NoMatch(int) : value(4) {} };
inline void* nullPtr() { return nullptr; }
}
