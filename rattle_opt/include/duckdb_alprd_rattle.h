#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Proved Rattle C ABI exports for DuckDB ALPRD 8-entry dictionary lookup and
 * left-part encoding (x86-64 Linux only; scratchpad verification oracle).
 *
 * Preconditions for lookup functions:
 *   - dict != NULL, points to at least 8 initialized uint16_t entries
 *   - dict_size <= 8
 * Returns: smallest j < dict_size with dict[j] == key, or dict_size on miss.
 */
uint16_t duckdb_alprd_lookup_base(const uint16_t *dict, size_t dict_size, uint16_t key);
uint16_t duckdb_alprd_lookup_opt(const uint16_t *dict, size_t dict_size, uint16_t key);

/*
 * Preconditions for encode_left_parts:
 *   - left_parts_ptr, dict, exceptions_ptr, exception_positions_ptr non-NULL and non-aliasing
 *   - dict points to 8 initialized uint16_t entries, dict_size <= 8
 *   - n_values <= left_parts_len, n_values <= exceptions_len, n_values <= exception_positions_len
 *   - n_values <= 65535
 * Returns: number of exceptions appended to exceptions_ptr / exception_positions_ptr.
 */
size_t duckdb_alprd_encode_left_parts_base(uint16_t *left_parts_ptr, size_t left_parts_len, size_t n_values,
                                           const uint16_t *dict, size_t dict_size, uint16_t *exceptions_ptr,
                                           size_t exceptions_len, uint16_t *exception_positions_ptr,
                                           size_t exception_positions_len);
size_t duckdb_alprd_encode_left_parts_opt(uint16_t *left_parts_ptr, size_t left_parts_len, size_t n_values,
                                          const uint16_t *dict, size_t dict_size, uint16_t *exceptions_ptr,
                                          size_t exceptions_len, uint16_t *exception_positions_ptr,
                                          size_t exception_positions_len);

/*
 * Preconditions for split_encode_u64 / split_encode_u32:
 *   - All buffers non-NULL and non-aliasing; n_values <= all slice lengths; n_values <= 65535
 *   - dict points to 8 initialized uint16_t entries, dict_size <= 8
 *   - u64: 48 <= right_bit_width < 64
 *   - u32: 16 <= right_bit_width < 32
 */
size_t duckdb_alprd_split_encode_u64_base(const uint64_t *input_ptr, size_t input_len, size_t n_values,
                                          uint8_t right_bit_width, const uint16_t *dict, size_t dict_size,
                                          uint64_t *right_parts_ptr, size_t right_parts_len, uint16_t *left_parts_ptr,
                                          size_t left_parts_len, uint16_t *exceptions_ptr, size_t exceptions_len,
                                          uint16_t *exception_positions_ptr, size_t exception_positions_len);
size_t duckdb_alprd_split_encode_u64_opt(const uint64_t *input_ptr, size_t input_len, size_t n_values,
                                         uint8_t right_bit_width, const uint16_t *dict, size_t dict_size,
                                         uint64_t *right_parts_ptr, size_t right_parts_len, uint16_t *left_parts_ptr,
                                         size_t left_parts_len, uint16_t *exceptions_ptr, size_t exceptions_len,
                                         uint16_t *exception_positions_ptr, size_t exception_positions_len);

size_t duckdb_alprd_split_encode_u32_base(const uint32_t *input_ptr, size_t input_len, size_t n_values,
                                          uint8_t right_bit_width, const uint16_t *dict, size_t dict_size,
                                          uint64_t *right_parts_ptr, size_t right_parts_len, uint16_t *left_parts_ptr,
                                          size_t left_parts_len, uint16_t *exceptions_ptr, size_t exceptions_len,
                                          uint16_t *exception_positions_ptr, size_t exception_positions_len);
size_t duckdb_alprd_split_encode_u32_opt(const uint32_t *input_ptr, size_t input_len, size_t n_values,
                                         uint8_t right_bit_width, const uint16_t *dict, size_t dict_size,
                                         uint64_t *right_parts_ptr, size_t right_parts_len, uint16_t *left_parts_ptr,
                                         size_t left_parts_len, uint16_t *exceptions_ptr, size_t exceptions_len,
                                         uint16_t *exception_positions_ptr, size_t exception_positions_len);

#ifdef __cplusplus
}
#endif
