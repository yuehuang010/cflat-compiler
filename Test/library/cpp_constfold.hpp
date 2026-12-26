#pragma once
// Unsigned C++ constants whose sign must survive a CFlat constant fold.
enum CfPlain : unsigned short { CFPA = 60000, CFPB };
enum CfBig : unsigned int { CFBG = 4000000000u };
constexpr unsigned CfU = 4000000000u;
constexpr unsigned char CfC = 200;
static const unsigned short CfS = 60000;
struct CfH { static constexpr unsigned char C = 200; enum : unsigned char { Z = 250 }; };

// Enums without a fixed underlying type: unsigned underneath, promoted to int in arithmetic.
enum { CFN = 7 };
enum CfOld { CFOA = 7 };
struct CfHO { enum { SZ = 4 }; };
typedef enum { CFTA = 7 } CfTypedefAnon;
constexpr CfOld CfCV = CFOA;
// A fixed unsigned int underlying type stays unsigned.
enum CfFixed : unsigned int { CFW32 = 7 };
