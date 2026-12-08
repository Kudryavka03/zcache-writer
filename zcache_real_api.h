#ifndef ZCACHE_REAL_API_H
#define ZCACHE_REAL_API_H

#include "zlib.h"

#define ZCACHE_HIDDEN __attribute__((visibility("hidden")))

ZCACHE_HIDDEN int zng_real_inflate(z_streamp strm, int flush);
ZCACHE_HIDDEN int zng_real_inflateInit_(z_streamp strm, const char *version, int stream_size);
ZCACHE_HIDDEN int zng_real_inflateInit2_(z_streamp strm, int windowBits, const char *version, int stream_size);
ZCACHE_HIDDEN int zng_real_inflateEnd(z_streamp strm);
ZCACHE_HIDDEN int zng_real_inflateReset(z_streamp strm);
ZCACHE_HIDDEN int zng_real_inflateResetKeep(z_streamp strm);
ZCACHE_HIDDEN int zng_real_inflateReset2(z_streamp strm, int windowBits);
ZCACHE_HIDDEN int zng_real_inflateCopy(z_streamp dest, z_streamp source);
ZCACHE_HIDDEN int zng_real_inflateSetDictionary(z_streamp strm, const Bytef *dictionary, uInt dictLength);
ZCACHE_HIDDEN int zng_real_inflateGetDictionary(z_streamp strm, Bytef *dictionary, uInt *dictLength);
ZCACHE_HIDDEN int zng_real_inflateSync(z_streamp strm);
ZCACHE_HIDDEN int zng_real_inflateSyncPoint(z_streamp strm);
ZCACHE_HIDDEN int zng_real_inflatePrime(z_streamp strm, int bits, int value);
ZCACHE_HIDDEN long zng_real_inflateMark(z_streamp strm);
ZCACHE_HIDDEN int zng_real_inflateGetHeader(z_streamp strm, gz_headerp head);
ZCACHE_HIDDEN int zng_real_inflateUndermine(z_streamp strm, int subvert);
ZCACHE_HIDDEN int zng_real_inflateValidate(z_streamp strm, int check);
ZCACHE_HIDDEN unsigned long zng_real_inflateCodesUsed(z_streamp strm);

#undef ZCACHE_HIDDEN

#ifdef ZCACHE_RENAME_ZNG_INFLATE
#define inflate               zng_real_inflate
#define inflateInit_          zng_real_inflateInit_
#define inflateInit2_         zng_real_inflateInit2_
#define inflateEnd            zng_real_inflateEnd
#define inflateReset          zng_real_inflateReset
#define inflateResetKeep      zng_real_inflateResetKeep
#define inflateReset2         zng_real_inflateReset2
#define inflateCopy           zng_real_inflateCopy
#define inflateSetDictionary  zng_real_inflateSetDictionary
#define inflateGetDictionary  zng_real_inflateGetDictionary
#define inflateSync           zng_real_inflateSync
#define inflateSyncPoint      zng_real_inflateSyncPoint
#define inflatePrime          zng_real_inflatePrime
#define inflateMark           zng_real_inflateMark
#define inflateGetHeader      zng_real_inflateGetHeader
#define inflateUndermine      zng_real_inflateUndermine
#define inflateValidate       zng_real_inflateValidate
#define inflateCodesUsed      zng_real_inflateCodesUsed
#endif

#endif /* ZCACHE_REAL_API_H */
