#pragma once
#include <stdlib.h>
#ifdef __cplusplus
extern "C"
#endif
void* test_realloc(void* p, size_t n);
#define realloc test_realloc
