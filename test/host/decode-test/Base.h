/* MdePkg Base.h 的最小替身，够在宿主机上编译 ItsShimDecode.c。 */
#ifndef DECODE_TEST_BASE_H_
#define DECODE_TEST_BASE_H_
#include <stdint.h>
typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef int64_t  INT64;
typedef unsigned long UINTN;
typedef unsigned char BOOLEAN;
#define TRUE  ((BOOLEAN)1)
#define FALSE ((BOOLEAN)0)
#define STATIC static
#define IN
#define OUT
#define BIT26 0x04000000u
#endif
