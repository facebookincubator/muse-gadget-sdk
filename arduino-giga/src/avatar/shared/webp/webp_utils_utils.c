/* GIGA build wrapper: compiles libwebp 1.6.0 src/utils/utils.c, unmodified,
 * with avatar_webp.cmake's flags. As that cmake does for this one source
 * only, libwebp's malloc/calloc/free go to the SDK's bounded allocator in
 * esp32/main/avatar_webp.c. The aliases are local to this translation unit:
 * the system headers are included first, so their declarations stay intact,
 * and no other source (core, Arduino, application) sees them. */
#ifndef HAVE_CONFIG_H
#define HAVE_CONFIG_H 1
#endif
#ifndef WEBP_SWAP_16BIT_CSP
#define WEBP_SWAP_16BIT_CSP 1
#endif
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

void *muse_webp_malloc(size_t size);
void *muse_webp_calloc(size_t n, size_t size);
void muse_webp_free(void *ptr);

#define malloc muse_webp_malloc
#define calloc muse_webp_calloc
#define free muse_webp_free
#include "../../../../third_party/libwebp/src/utils/utils.c"
#undef malloc
#undef calloc
#undef free
