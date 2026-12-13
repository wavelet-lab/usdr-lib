// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef BASE64_H
#define BASE64_H

/** Size of the buffer base64_encode() needs for @p n bytes, with the terminating zero. */
#define BASE64_ENCODED_SIZE(n) ((((n) + 2) / 3) * 4 + 1)

/**
 * @brief Encode @p bsz bytes as base64 (RFC 4648, with '=' padding) and terminate the text with a zero.
 * @param src   Data to encode
 * @param bsz   Number of bytes in @p src; 0 gives an empty string
 * @param out   Buffer for the text
 * @param outsz Size of @p out in bytes; BASE64_ENCODED_SIZE(bsz) is enough
 * @return number of characters written, not counting the zero; -E2BIG if @p out is too small
 *         (nothing is written then)
 */
int base64_encode(const char* src, unsigned bsz, char* out, unsigned outsz);

/**
 * @brief Decode @p bsz characters of base64 (RFC 4648, with '=' padding).
 *
 * The text has to be whole groups of 4 characters. Padding is accepted in the last group only.
 * White space and line breaks are not accepted.
 *
 * @param src   Text to decode; need not be zero-terminated
 * @param bsz   Number of characters in @p src
 * @param out   Buffer for the data; no terminating zero is added
 * @param outsz Size of @p out in bytes; `bsz / 4 * 3` is always enough
 * @return number of bytes written; -EINVAL if @p src is not valid base64; -E2BIG if the data
 *         does not fit into @p out. On an error the contents of @p out are not defined.
 */
int base64_decode(const char* src, unsigned bsz, char* out, unsigned outsz);

#endif
