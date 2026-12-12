#include "cbf_mixed_storage.h"

CBF_MixedStorageSpec cbf_mixed_storage_spec_from_c(void)
{
    CBF_MixedStorageSpec v = { 0 };
    v.a = 0xabcdeu;
    v.b = 0x54321u;
    v.c = 0x123456789aULL;
    return v;
}
int cbf_mixed_storage_spec_check(CBF_MixedStorageSpec v)
{
    return v.a == 0xabcdeu && v.b == 0x54321u && v.c == 0x123456789aULL;
}
int cbf_mixed_storage_spec_size(void) { return (int)sizeof(CBF_MixedStorageSpec); }

CBF_MixedStoragePair cbf_mixed_storage_pair_from_c(void)
{
    CBF_MixedStoragePair v = { 0 };
    v.a = 0xabcdeu;
    v.b = 0x54321u;
    return v;
}
int cbf_mixed_storage_pair_check(CBF_MixedStoragePair v)
{
    return v.a == 0xabcdeu && v.b == 0x54321u;
}
int cbf_mixed_storage_pair_size(void) { return (int)sizeof(CBF_MixedStoragePair); }

CBF_MixedStorageStraddle cbf_mixed_storage_straddle_from_c(void)
{
    CBF_MixedStorageStraddle v = { 0 };
    v.a = 0xabcdeu;
    v.c = 0x123456789aULL;
    return v;
}
int cbf_mixed_storage_straddle_check(CBF_MixedStorageStraddle v)
{
    return v.a == 0xabcdeu && v.c == 0x123456789aULL;
}
int cbf_mixed_storage_straddle_size(void) { return (int)sizeof(CBF_MixedStorageStraddle); }

CBF_MixedStorageSigned cbf_mixed_storage_signed_from_c(void)
{
    CBF_MixedStorageSigned v = { 0 };
    v.a = -12345;
    v.b = -23456;
    v.c = -0x123456789aLL;
    return v;
}
int cbf_mixed_storage_signed_check(CBF_MixedStorageSigned v)
{
    return v.a == -12345 && v.b == -23456 && v.c == -0x123456789aLL;
}
int cbf_mixed_storage_signed_size(void) { return (int)sizeof(CBF_MixedStorageSigned); }

CBF_MixedStorageZero cbf_mixed_storage_zero_from_c(void)
{
    CBF_MixedStorageZero v = { 0 };
    v.a = 0xabcdeu;
    v.b = 0x54321u;
    v.c = 0x123456789aULL;
    return v;
}
int cbf_mixed_storage_zero_check(CBF_MixedStorageZero v)
{
    return v.a == 0xabcdeu && v.b == 0x54321u && v.c == 0x123456789aULL;
}
int cbf_mixed_storage_zero_size(void) { return (int)sizeof(CBF_MixedStorageZero); }

CBF_MixedStorageCharMix cbf_mixed_storage_charmix_from_c(void)
{
    CBF_MixedStorageCharMix v = { 0 };
    v.a = 5u;
    v.b = 0x1234567u;
    return v;
}
int cbf_mixed_storage_charmix_check(CBF_MixedStorageCharMix v)
{
    return v.a == 5u && v.b == 0x1234567u;
}
int cbf_mixed_storage_charmix_size(void) { return (int)sizeof(CBF_MixedStorageCharMix); }

CBF_MixedStorageBeforeInt cbf_mixed_storage_before_int_from_c(void)
{
    CBF_MixedStorageBeforeInt v = { 0 };
    v.x = -99;
    v.a = 0xabcdeu;
    v.b = 0xfedcbu;
    return v;
}
int cbf_mixed_storage_before_int_check(CBF_MixedStorageBeforeInt v)
{
    return v.x == -99 && v.a == 0xabcdeu && v.b == 0xfedcbu;
}
int cbf_mixed_storage_before_int_size(void) { return (int)sizeof(CBF_MixedStorageBeforeInt); }

CBF_MixedStorageAfterChar cbf_mixed_storage_after_char_from_c(void)
{
    CBF_MixedStorageAfterChar v = { 0 };
    v.c = 'w';
    v.a = 0xabcdef0123ULL;
    v.s = -321;
    return v;
}
int cbf_mixed_storage_after_char_check(CBF_MixedStorageAfterChar v)
{
    return v.c == 'w' && v.a == 0xabcdef0123ULL && v.s == -321;
}
int cbf_mixed_storage_after_char_size(void) { return (int)sizeof(CBF_MixedStorageAfterChar); }

CBF_MixedStorageAroundChar cbf_mixed_storage_around_char_from_c(void)
{
    CBF_MixedStorageAroundChar v = { 0 };
    v.x = 'q';
    v.a = -1000;
    v.b = 300000;
    v.y = 'z';
    return v;
}
int cbf_mixed_storage_around_char_check(CBF_MixedStorageAroundChar v)
{
    return v.x == 'q' && v.a == -1000 && v.b == 300000 && v.y == 'z';
}
int cbf_mixed_storage_around_char_size(void) { return (int)sizeof(CBF_MixedStorageAroundChar); }
