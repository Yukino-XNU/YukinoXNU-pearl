#ifndef PEARL_VAR_SHA_H
#define PEARL_VAR_SHA_H
#include <stddef.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
typedef CC_SHA256_CTX pv_sha_context;
static inline void pv_sha_init(pv_sha_context *s) { CC_SHA256_Init(s); }
static inline void pv_sha_update(pv_sha_context *s, const void *p, size_t n) { CC_SHA256_Update(s, p, (CC_LONG)n); }
static inline void pv_sha_final(pv_sha_context *s, unsigned char out[32]) { CC_SHA256_Final(out, s); }
#else
#include <openssl/sha.h>
typedef SHA256_CTX pv_sha_context;
static inline void pv_sha_init(pv_sha_context *s) { SHA256_Init(s); }
static inline void pv_sha_update(pv_sha_context *s, const void *p, size_t n) { SHA256_Update(s, p, n); }
static inline void pv_sha_final(pv_sha_context *s, unsigned char out[32]) { SHA256_Final(out, s); }
#endif
#endif
