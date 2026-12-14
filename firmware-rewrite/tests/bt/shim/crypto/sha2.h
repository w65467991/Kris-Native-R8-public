/* NuttX's SHA-256 calls on macOS, for the host tests. */
#include <CommonCrypto/CommonDigest.h>
typedef CC_SHA256_CTX SHA2_CTX;
static inline void sha256init(SHA2_CTX *c) { CC_SHA256_Init(c); }
static inline void sha256update(SHA2_CTX *c, const void *d, size_t n) { CC_SHA256_Update(c, d, (CC_LONG)n); }
static inline void sha256final(unsigned char *out, SHA2_CTX *c) { CC_SHA256_Final(out, c); }
