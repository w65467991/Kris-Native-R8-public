/* NuttX's AES calls on macOS, for the host tests. */
#include <CommonCrypto/CommonCrypto.h>
#include <stdint.h>
typedef struct { uint8_t key[16]; } AES_CTX;
static inline int aes_setkey(AES_CTX *c, const uint8_t *key, int size)
{ for (int i = 0; i < 16; i++) c->key[i] = key[i]; return size == 16 ? 0 : -1; }
static inline void aes_encrypt(AES_CTX *c, const uint8_t *in, uint8_t *out)
{ size_t n; CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode, c->key, 16, NULL, in, 16, out, 16, &n); }
