#ifndef CFLAT_TEST_CPP_HDRGLOB_R9_NS_COMMON_HPP
#define CFLAT_TEST_CPP_HDRGLOB_R9_NS_COMMON_HPP

namespace hdrglobns {
inline int sequence;
inline int note(int digit)
{
    sequence = sequence * 10 + digit;
    return digit;
}
inline int sequence_now() { return sequence; }
static int S = note(3);
}

#endif
