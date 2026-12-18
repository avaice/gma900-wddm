/*
 * gma9_stdint.h - <stdint.h> for compilers that lack it.
 *
 * The WDK 7.1 compiler (MSVC 2008, _MSC_VER 1500) has no <stdint.h>;
 * Visual C++ 2010 (_MSC_VER 1600) and later do.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#ifndef GMA9_STDINT_H
#define GMA9_STDINT_H

#if defined(_MSC_VER) && (_MSC_VER < 1600)
typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef short              int16_t;
typedef unsigned short     uint16_t;
typedef int                int32_t;
typedef unsigned int       uint32_t;
typedef __int64            int64_t;
typedef unsigned __int64   uint64_t;
#else
#include <stdint.h>
#endif

#endif /* GMA9_STDINT_H */
