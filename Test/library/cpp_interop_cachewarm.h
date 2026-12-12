#pragma once
#include "cpp_interop_sink_cause.h"

class CacheWarmPlainBox
{
public:
    void put(const OverloadSink& value, int) { cpsink4::helper(value, 0); }
    void put(const OverloadSink& value, long) { cpsink4::helper(value, 0L); }
};
