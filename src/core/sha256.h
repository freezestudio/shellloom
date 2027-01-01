/* shellloom — SHA-256（用于检测 transcript.json 是否被模型或人改动）。 */
#ifndef SHELLLOOM_SHA256_H
#define SHELLLOOM_SHA256_H

#include <stddef.h>

void sha256_hex(const void *data, size_t len, char out[65]);
void sha256_raw(const void *data, size_t len, unsigned char out[32]);

#endif
