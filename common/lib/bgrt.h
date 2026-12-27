#ifndef LIB__BGRT_H
#define LIB__BGRT_H

#if defined(UEFI)

#include <stdint.h>

void bgrt_restore(uint64_t fb_width, uint64_t fb_height);

#endif

#endif
