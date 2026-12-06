#ifndef HMBTN_LAUNCHER_TINFL_H
#define HMBTN_LAUNCHER_TINFL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t hmbtn_crc32_update(uint32_t crc, const uint8_t *data, size_t size);
uint32_t hmbtn_crc32(const uint8_t *data, size_t size);
uint32_t hmbtn_adler32(const uint8_t *data, size_t size);

/*
 * Decompress a complete RFC 1950 zlib stream into a caller-allocated buffer.
 * Succeeds only if the stream finishes cleanly at exact input end, produces
 * exactly expected_out_size bytes, and passes the trailing Adler-32 check.
 */
bool hmbtn_zlib_decompress(const uint8_t *src, size_t src_size,
                           uint8_t *dst, size_t expected_out_size);

#ifdef __cplusplus
}
#endif

#endif
