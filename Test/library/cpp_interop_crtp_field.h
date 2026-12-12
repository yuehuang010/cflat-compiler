#pragma once
#include <memory>
#include <vector>
#include <map>
#include <utility>

// A CRTP base whose member templates read and write the derived class's fields by name.
namespace cppi_crtpf {
template<class D> struct Base : std::enable_shared_from_this<D> {
    std::vector<std::shared_ptr<D>> makev() { return {this->shared_from_this()}; }
    std::map<int, D> makem() { std::map<int, D> m; m.try_emplace(2); m.at(2).value = 73; return m; }
    std::pair<D, D> makep() { std::pair<D, D> p; p.first.value = 83; p.second.value = 89; return p; }
    // nslookup r4: clang's own size and offset of the derived class's `c` member.
    int self_size() { return (int)sizeof(D); }
    int c_offset() { D* self = static_cast<D*>(this); return (int)((char*)&self->c - (char*)self); }
};
// Free helpers for a [cpp] struct that has no CRTP base: clang's sizeof and offset of `c`.
template<class T> int cxx_size_of() { return (int)sizeof(T); }
template<class T> int cxx_c_offset() {
    alignas(64) unsigned char buf[sizeof(T)];
    T* self = reinterpret_cast<T*>(buf);
    return (int)((char*)&self->c - (char*)self);
}
}

// nslookup2: global classes named like [cpp] structs of Test/test_cpp_interop_template.cb, one
// declared before this import and one after; each coexists with its generated namesake.
struct CrtpGlobalSelf { int value; };
struct CrtpGlobalFirst { int value; };
namespace cppi_crtpf {
inline int tick_dtors = 0;
struct Tick { Tick() {} Tick(const Tick&) {} ~Tick() { ++tick_dtors; } };
inline int tick_count() { return tick_dtors; }
}
inline CrtpGlobalSelf cppi_make_global_self(int v) { CrtpGlobalSelf g; g.value = v; return g; }
inline int cppi_global_self_value(CrtpGlobalSelf g) { return g.value; }
inline CrtpGlobalFirst cppi_make_global_first(int v) { CrtpGlobalFirst g; g.value = v; return g; }
inline int cppi_global_first_value(const CrtpGlobalFirst& g) { return g.value; }
inline std::vector<CrtpGlobalSelf> cppi_global_self_vec(int v)
{
    std::vector<CrtpGlobalSelf> out(2);
    out[0].value = v;
    out[1].value = v + 1;
    return out;
}
inline int cppi_global_self_sum(const std::vector<CrtpGlobalSelf>& v)
{
    int sum = 0;
    for (const auto& g : v) sum += g.value;
    return sum;
}
