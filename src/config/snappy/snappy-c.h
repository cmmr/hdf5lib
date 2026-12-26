#ifndef SNAPPY_COMPAT_H
#define SNAPPY_COMPAT_H

#include "csnappy.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Map the basic types and macros */
typedef int snappy_status;
#define SNAPPY_OK CSNAPPY_E_OK

/* This maps cleanly with a simple define */
#define snappy_max_compressed_length csnappy_max_compressed_length

/* FIX: csnappy.h explicitly states: 9 <= workmem_bytes_power_of_two <= 15.
 * The macro in csnappy.h is dangerously set to 16, causing a massive heap
 * buffer overflow because the internal hash table expects 16-bit entries.
 * We clamp the power to 15 and oversize the allocation to 256KB to be safe.
 */
#define SAFE_WORKMEM_POWER 15
#define SAFE_WORKMEM_BYTES (1 << 18) /* 256 KB */

/* Wrapper for compression.  *compressed_length holds the size of `compressed`
   on entry.  csnappy_compress() has no bounds checks of its own and expands
   incompressible data, so when its worst case does not fit there, compress to
   scratch space, and copy the result only if it turns out to fit. */
static inline snappy_status snappy_compress(const char* input,
                                            size_t input_length,
                                            char* compressed,
                                            size_t* compressed_length) {
    size_t worst   = csnappy_max_compressed_length((uint32_t)input_length);
    size_t scratch = (*compressed_length < worst) ? worst : 0;

    /* Plain malloc(), not H5allocate_memory(): Blosc calls this from its worker
       threads, and H5allocate_memory() takes HDF5's global lock -- which the
       thread running the filter holds while it waits for those workers. */
    char* working_memory = (char*)malloc(SAFE_WORKMEM_BYTES + scratch);
    if (!working_memory) return -1; /* Allocation failed */

    char* output = scratch ? working_memory + SAFE_WORKMEM_BYTES : compressed;
    uint32_t out_len = 0;
    csnappy_compress(input, (uint32_t)input_length, output, &out_len,
                     working_memory, SAFE_WORKMEM_POWER);

    snappy_status status = SNAPPY_OK;
    if (scratch) {
        if (out_len <= *compressed_length) memcpy(compressed, output, out_len);
        else                               status = CSNAPPY_E_OUTPUT_OVERRUN;
    }
    *compressed_length = (size_t)out_len;

    free(working_memory);
    return status;
}

/* Wrapper for decompression.  *uncompressed_length holds the size of
   `uncompressed` on entry. */
static inline snappy_status snappy_uncompress(const char* compressed,
                                              size_t compressed_length,
                                              char* uncompressed,
                                              size_t* uncompressed_length) {
    uint32_t uncomp_len = 0;
    
    /* First, parse the snappy header to get the exact uncompressed length */
    int status = csnappy_get_uncompressed_length(compressed, (uint32_t)compressed_length, &uncomp_len);
    if (status < 0) return status;
    if (uncomp_len > *uncompressed_length) return CSNAPPY_E_OUTPUT_INSUF;

    /* Now decompress safely */
    status = csnappy_decompress(compressed, (uint32_t)compressed_length, uncompressed, uncomp_len);
    if (status == CSNAPPY_E_OK) {
        *uncompressed_length = (size_t)uncomp_len;
    }
    return status;
}

#endif /* SNAPPY_COMPAT_H */
