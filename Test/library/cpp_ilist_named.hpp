#pragma once
#include <initializer_list>
#include <string>

namespace ilnamed {
inline void clobber() {
    volatile int pad[128];
    for (int i = 0; i < 128; ++i) pad[i] = 9;
}
inline int sum_int(std::initializer_list<int> values) {
    int result = 0;
    for (int value : values) result = result * 10 + value;
    return result;
}
inline int pick(std::initializer_list<int> values) { return 100 + sum_int(values); }
inline long long sum_i64(std::initializer_list<long long> values) {
    long long result = 0;
    for (long long value : values) result = result * 10 + value;
    return result;
}
inline double sum_double(std::initializer_list<double> values) {
    double result = 0;
    for (double value : values) result = result * 10 + value;
    return result;
}
inline int pick(std::initializer_list<double> values) { return 200 + static_cast<int>(sum_double(values)); }
inline int sum_text(std::initializer_list<const char*> values) {
    int result = 0;
    for (const char* value : values) while (*value++) ++result;
    return result;
}
enum Color : int { Red = 3, Blue = 4 };
inline int sum_color(const void* raw) {
    const auto& values = *static_cast<const std::initializer_list<Color>*>(raw);
    int result = 0;
    for (Color value : values) result = result * 10 + value;
    return result;
}
struct Trivial { int value; };
struct NestedCtorWrap {
    int value;
    NestedCtorWrap(Trivial input) : value(input.value) {}
};
struct NestedCtorPair {
    int first;
    int second;
    NestedCtorPair(int a, int b) : first(a), second(b) {}
};
struct NestedCtorOverload {
    Trivial first;
    int second;
    int value;
    NestedCtorOverload(Trivial a, int b) : value(200 + a.value + b) {}
    NestedCtorOverload(int a, int b) : value(300 + a + b) {}
};
struct NestedName { const char* text; };
struct NestedNameLength {
    int value;
    NestedNameLength(NestedName name) : value(0) { while (name.text[value]) ++value; }
};
inline int sum_nested_name_length(std::initializer_list<NestedNameLength> values) {
    int result = 0;
    for (const NestedNameLength& value : values) result = result * 10 + value.value;
    return result;
}
inline Trivial make_trivial(int value) { return {value}; }
inline int sum_trivial(std::initializer_list<Trivial> values) {
    int result = 0;
    for (const Trivial& value : values) result = result * 10 + value.value;
    return result;
}
inline int sum_nested_ctor_wrap(std::initializer_list<NestedCtorWrap> values) {
    int result = 0;
    for (const NestedCtorWrap& value : values) result = result * 10 + value.value;
    return result;
}
inline int sum_nested_ctor_pair(std::initializer_list<NestedCtorPair> values) {
    int result = 0;
    for (const NestedCtorPair& value : values) result = result * 100 + value.first * 10 + value.second;
    return result;
}
inline int sum_nested_ctor_overload(std::initializer_list<NestedCtorOverload> values) {
    int result = 0;
    for (const NestedCtorOverload& value : values) result = result * 10 + value.value;
    return result;
}
inline int sum_trivial_pointers(std::initializer_list<Trivial*> values) {
    int result = 0;
    for (const Trivial* value : values) result = result * 10 + value->value;
    return result;
}
struct Conv { int value; Conv(int input) : value(input) {} };
inline Conv make_conv(int value) { return Conv(value); }
inline int seven() { return 7; }
inline int sum_conv(std::initializer_list<Conv> values) {
    int result = 0;
    for (const Conv& value : values) result = result * 10 + value.value;
    return result;
}
struct Other { int value; };
class Item {
public:
    int value;
    static int constructed;
    static int destroyed;
    explicit Item(int v) : value(v) { ++constructed; }
    Item(const Item& other) : value(other.value) { ++constructed; }
    ~Item() { ++destroyed; }
};
inline int Item::constructed = 0;
inline int Item::destroyed = 0;
inline void reset_items() { Item::constructed = 0; Item::destroyed = 0; }
inline int item_constructed() { return Item::constructed; }
inline int item_destroyed() { return Item::destroyed; }
inline int sum_items(std::initializer_list<Item> values) {
    int result = 0;
    for (const Item& value : values) result = result * 10 + value.value;
    return result;
}
inline int sum_item_pointers(std::initializer_list<Item*> values) {
    int result = 0;
    for (const Item* value : values) result = result * 10 + value->value;
    return result;
}
struct NestedItem {
    int value;
    static int constructed;
    static int destroyed;
    NestedItem(int input) : value(input) { ++constructed; }
    NestedItem(const NestedItem& other) : value(other.value) { ++constructed; }
    ~NestedItem() { ++destroyed; }
};
inline int NestedItem::constructed = 0;
inline int NestedItem::destroyed = 0;
inline void reset_nested_items() { NestedItem::constructed = 0; NestedItem::destroyed = 0; }
inline int nested_item_constructed() { return NestedItem::constructed; }
inline int nested_item_destroyed() { return NestedItem::destroyed; }
inline int sum_nested_items(std::initializer_list<NestedItem> values) {
    int result = 0;
    for (const NestedItem& value : values) result = result * 10 + value.value;
    return result;
}
inline int sum_strings(std::initializer_list<std::string> values) {
    int result = 0;
    for (const std::string& value : values) result = result * 10 + static_cast<int>(value.size());
    return result;
}
inline int sum_int_pointers(std::initializer_list<int*> values) {
    int result = 0;
    for (const int* value : values) result = result * 10 + (value == nullptr ? 0 : *value);
    return result;
}
inline int count_void_pointers(std::initializer_list<void*> values) {
    int result = 0;
    for (const void* value : values) result += value != nullptr;
    return result;
}
struct PointerPrefix { int prefixValue; };
struct PointerBase { int baseValue; };
struct PointerDerived : PointerPrefix, PointerBase { int derivedValue; };
inline int sum_base_pointers(std::initializer_list<PointerBase*> values) {
    int result = 0;
    for (const PointerBase* value : values) result = result * 10 + value->baseValue;
    return result;
}
}
