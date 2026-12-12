#pragma once

typedef struct CBF_MixedStorageSpec
{
    unsigned int a : 20;
    unsigned int b : 20;
    unsigned long long c : 40;
} CBF_MixedStorageSpec;

typedef struct CBF_MixedStoragePair
{
    unsigned int a : 20;
    unsigned int b : 20;
} CBF_MixedStoragePair;

typedef struct CBF_MixedStorageStraddle
{
    unsigned int a : 20;
    unsigned long long c : 40;
} CBF_MixedStorageStraddle;

typedef struct CBF_MixedStorageSigned
{
    signed int a : 20;
    signed int b : 20;
    signed long long c : 40;
} CBF_MixedStorageSigned;

typedef struct CBF_MixedStorageZero
{
    unsigned int a : 20;
    unsigned int : 0;
    unsigned int b : 20;
    unsigned long long c : 40;
} CBF_MixedStorageZero;

typedef struct CBF_MixedStorageCharMix
{
    unsigned char a : 3;
    unsigned int b : 30;
} CBF_MixedStorageCharMix;

typedef struct CBF_MixedStorageBeforeInt
{
    int x;
    unsigned long long a : 20;
    unsigned int b : 20;
} CBF_MixedStorageBeforeInt;

typedef struct CBF_MixedStorageAfterChar
{
    char c;
    unsigned long long a : 40;
    short s;
} CBF_MixedStorageAfterChar;

typedef struct CBF_MixedStorageAroundChar
{
    char x;
    int a : 12;
    int b : 20;
    char y;
} CBF_MixedStorageAroundChar;

CBF_MixedStorageSpec cbf_mixed_storage_spec_from_c(void);
int cbf_mixed_storage_spec_check(CBF_MixedStorageSpec v);
int cbf_mixed_storage_spec_size(void);
CBF_MixedStoragePair cbf_mixed_storage_pair_from_c(void);
int cbf_mixed_storage_pair_check(CBF_MixedStoragePair v);
int cbf_mixed_storage_pair_size(void);
CBF_MixedStorageStraddle cbf_mixed_storage_straddle_from_c(void);
int cbf_mixed_storage_straddle_check(CBF_MixedStorageStraddle v);
int cbf_mixed_storage_straddle_size(void);
CBF_MixedStorageSigned cbf_mixed_storage_signed_from_c(void);
int cbf_mixed_storage_signed_check(CBF_MixedStorageSigned v);
int cbf_mixed_storage_signed_size(void);
CBF_MixedStorageZero cbf_mixed_storage_zero_from_c(void);
int cbf_mixed_storage_zero_check(CBF_MixedStorageZero v);
int cbf_mixed_storage_zero_size(void);
CBF_MixedStorageCharMix cbf_mixed_storage_charmix_from_c(void);
int cbf_mixed_storage_charmix_check(CBF_MixedStorageCharMix v);
int cbf_mixed_storage_charmix_size(void);
CBF_MixedStorageBeforeInt cbf_mixed_storage_before_int_from_c(void);
int cbf_mixed_storage_before_int_check(CBF_MixedStorageBeforeInt v);
int cbf_mixed_storage_before_int_size(void);
CBF_MixedStorageAfterChar cbf_mixed_storage_after_char_from_c(void);
int cbf_mixed_storage_after_char_check(CBF_MixedStorageAfterChar v);
int cbf_mixed_storage_after_char_size(void);
CBF_MixedStorageAroundChar cbf_mixed_storage_around_char_from_c(void);
int cbf_mixed_storage_around_char_check(CBF_MixedStorageAroundChar v);
int cbf_mixed_storage_around_char_size(void);
