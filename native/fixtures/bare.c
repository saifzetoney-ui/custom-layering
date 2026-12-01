/* memset/memcpy for runtime-free fixtures: the compiler may emit calls to
 * them for aggregate initialization even without a CRT. */
#include <stddef.h>
#include <string.h>

#pragma function(memset)
#pragma function(memcpy)

void* memset(void* dest, int value, size_t count) {
    volatile unsigned char* p = (volatile unsigned char*)dest;
    while (count--) *p++ = (unsigned char)value;
    return dest;
}

void* memcpy(void* dest, const void* src, size_t count) {
    volatile unsigned char* d = (volatile unsigned char*)dest;
    const unsigned char* s = (const unsigned char*)src;
    while (count--) *d++ = *s++;
    return dest;
}
