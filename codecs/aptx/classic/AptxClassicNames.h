#pragma once

// Forced into every classic aptX source by each project that compiles them
// (codecs/OpenA2dpCodecs.vcxproj and service/OpenA2dpSvc.vcxproj); never included by hand.
//
// The classic aptX and aptX HD encoders are vendored unmodified, and both define these functions
// with external linkage: XBT_INLINE_ is plain `inline` under MSVC. Several have the same name but
// a different signature or table in the two drops - BsearchHL takes a threshold table in HD and
// none in classic, packCodeword packs a 24-bit codeword in HD. AOSP builds the two as separate
// shared libraries, so the names never meet. Linked into one library here, the linker keeps one
// definition of each name and the other encoder silently runs it; the encoder service crashed in
// HD's BsearchHL the moment a classic aptX stream started. The classic copies get their own names
// here, so each encoder runs its own code. scripts/check-vendored-encoders.ps1 does not cover this
// file: it is ours, not part of the drop.
#define BsearchHH aptxClassic_BsearchHH
#define BsearchHL aptxClassic_BsearchHL
#define BsearchLH aptxClassic_BsearchLH
#define BsearchLL aptxClassic_BsearchLL
#define invertQuantisation aptxClassic_invertQuantisation
#define invertQuantisationHL aptxClassic_invertQuantisationHL
#define packCodeword aptxClassic_packCodeword
#define performPredictionFiltering aptxClassic_performPredictionFiltering
#define performPredictionFilteringHL aptxClassic_performPredictionFilteringHL
#define performPredictionFilteringLL aptxClassic_performPredictionFilteringLL
#define QmfAnalysisFilter aptxClassic_QmfAnalysisFilter
#define ssat24 aptxClassic_ssat24
#define updatePredictorPoleCoefficients aptxClassic_updatePredictorPoleCoefficients
#define xbtEncgenerateDither aptxClassic_xbtEncgenerateDither
#define xbtEncinsertSync aptxClassic_xbtEncinsertSync
#define xbtEncupdateCodewordHistory aptxClassic_xbtEncupdateCodewordHistory
