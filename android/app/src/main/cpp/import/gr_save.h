#ifndef GR_SAVE_H
#define GR_SAVE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Decode staged retail Vita savedata into an empty existing directory.
 * keys contains the retail sealedkey HMAC key followed by PFS_EncKey.
 * plaintext_slots marks game slots already accepted by the plaintext importer.
 * They need not authenticate and are never written by this decoder.
 * Returns zero on success, or nonzero with a message in error. */
int gr_save_decode(const char *src, const char *dst, const uint8_t keys[32], uint32_t plaintext_slots,
                   char *error, size_t error_cap);

#ifdef __cplusplus
}
#endif
#endif
