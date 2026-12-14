#include <stdio.h>
#include <stdlib.h>
extern int checks;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define CHECK_IS(a, b) do { long long a_ = (long long)(a), b_ = (long long)(b); checks++; \
    if (a_ != b_) { fprintf(stderr, "%s:%d: %s = %lld, not %lld\n", __FILE__, __LINE__, #a, a_, b_); exit(1); } } while (0)
#define CHECK_IN(a, low, high) do { double a_ = (a); checks++; \
    if (!(a_ >= (low) && a_ <= (high))) { fprintf(stderr, "%s:%d: %s = %g, not in %g .. %g\n", __FILE__, __LINE__, #a, a_, (double)(low), (double)(high)); exit(1); } } while (0)
