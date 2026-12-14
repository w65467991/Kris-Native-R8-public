#pragma once
#include <stddef.h>
void abort(void) __attribute__((noreturn));
#define abs __builtin_abs
void *malloc(size_t);
void *calloc(size_t, size_t);
void *realloc(void *, size_t);
void free(void *);
