// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "base64.h"
#include <errno.h>
#include <limits.h>
#include <stdint.h>

enum {
    B64_PAD = 64,       // '='
    B64_INVALID = 0xff, // not a base64 character
};

static
unsigned int b64_int(unsigned int ch) {

    // ASCII to base64
    // 65-90  Upper Case  >>  0-25
    // 97-122 Lower Case  >>  26-51
    // 48-57  Numbers     >>  52-61
    // 43     Plus (+)    >>  62
    // 47     Slash (/)   >>  63
    // 61     Equal (=)   >>  64 (B64_PAD)
    // anything else       >>  B64_INVALID

    if (ch == 43)
        return 62;

    if (ch == 47)
        return 63;

    if (ch == 61)
        return B64_PAD;

    if ((ch > 47) && (ch < 58))
        return ch + 4;

    if ((ch > 64) && (ch < 91))
        return ch - 'A';

    if ((ch > 96) && (ch < 123))
        return (ch - 'a') + 26;

    return B64_INVALID;
}

static const
char b64_chr[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";


int base64_encode(const char* src, unsigned bsz, char* out, unsigned outsz)
{
    unsigned int i = 0, k = 0, s[3];

    // 4 characters for every 3 bytes started, and the terminating zero
    uint64_t need = ((uint64_t)bsz + 2) / 3 * 4 + 1;
    if (need > outsz || need > INT_MAX)
        return -E2BIG;

    // Whole groups of 3 bytes; "bsz - 2" would wrap for bsz below 2
    while (i + 2 < bsz) {
        s[0] = ((unsigned char*)src)[i++];
        s[1] = ((unsigned char*)src)[i++];
        s[2] = ((unsigned char*)src)[i++];

        out[k + 0] = b64_chr[ (s[0] & 0xFF) >> 2 ];
        out[k + 1] = b64_chr[ ((s[0] & 0x03) << 4) + ((s[1] & 0xF0) >> 4) ];
        out[k + 2] = b64_chr[ ((s[1] & 0x0F) << 2) + ((s[2] & 0xC0) >> 6) ];
        out[k + 3] = b64_chr[ s[2] & 0x3F ];

        k += 4;
    }

    unsigned j = 0;
    for (; i < bsz; ) {
        s[j++] = ((unsigned char*)src)[i++];
    }

    if (j) {
        if (j == 1) {
            s[1] = 0;
        }

        out[k + 0] = b64_chr[ (s[0] & 0xFF) >> 2 ];
        out[k + 1] = b64_chr[ ((s[0] & 0x03) << 4) + ((s[1] & 0xF0) >> 4) ];

        if (j == 2) {
            out[k + 2] = b64_chr[ ((s[1] & 0x0F) << 2) ];
        } else {
            out[k + 2] = '=';
        }

        out[k + 3] = '=';
        k += 4;
    }

    out[k] = 0;
    return k;
}

int base64_decode(const char* src, unsigned bsz, char* out, unsigned outsz)
{
    unsigned int i, j, k = 0, s[4];

    if (bsz % 4 != 0)
        return -EINVAL;
    if ((uint64_t)bsz / 4 * 3 > INT_MAX)
        return -E2BIG;

    for (i = 0; i < bsz; i += 4) {
        for (j = 0; j < 4; j++) {
            s[j] = b64_int((unsigned char)src[i + j]);
            if (s[j] == B64_INVALID)
                return -EINVAL;
        }

        // Padding is "xx==" or "xxx=" and only the last group has it
        unsigned n = (s[3] != B64_PAD) ? 3 : (s[2] != B64_PAD) ? 2 : 1;
        if (s[0] == B64_PAD || s[1] == B64_PAD || (s[2] == B64_PAD && s[3] != B64_PAD))
            return -EINVAL;
        if (n != 3 && i + 4 != bsz)
            return -EINVAL;

        if (n > outsz - k)
            return -E2BIG;

        out[k++] = (s[0] << 2) | (s[1] >> 4);
        if (n > 1)
            out[k++] = ((s[1] & 0x0F) << 4) | (s[2] >> 2);
        if (n > 2)
            out[k++] = ((s[2] & 0x03) << 6) | s[3];
    }

    return k;
}
