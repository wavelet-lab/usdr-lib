static
void TEMPLATE_FUNC_NAME(const int16_t *__restrict data,
                        const int16_t *__restrict conv,
                        int16_t *__restrict out,
                        unsigned count,
                        unsigned decim_bits,
                        unsigned flen)
{
    unsigned i, n;
    // I values of 4 samples to the low half of each 128-bit lane, Q values to the high half
    const __m256i msk = _mm256_set_epi8(15, 14, 11, 10, 7, 6, 3, 2, 13, 12, 9, 8, 5, 4, 1, 0,
                                        15, 14, 11, 10, 7, 6, 3, 2, 13, 12, 9, 8, 5, 4, 1, 0);
    for (n = 0; n < count; n += (2 << decim_bits)) {
        __m256i acc[2] = { _mm256_setzero_si256(), _mm256_setzero_si256() };

        for (i = 0; i < flen; i += 16) {
            // The taps are kept in their natural order, as for every other
            // kernel. The unpack below works inside a 128-bit lane and leaves
            // the samples as 0-3, 8-11 . 4-7, 12-15: put the taps the same way
            __m256i c = _mm256_permute4x64_epi64(_mm256_load_si256((__m256i*)&conv[i]), _MM_SHUFFLE(3, 1, 2, 0));
            __m256i d0 = _mm256_loadu_si256((__m256i*)&data[n + 2 * i + 0]);  // q7 i7 q6 i6 q5 i5 q4 i4 . q3 i3 q2 i2 q1 i1 q0 i0
            __m256i d1 = _mm256_loadu_si256((__m256i*)&data[n + 2 * i + 16]); // qF iF qE iE qD iD qC iC . qB iB qA iA q9 i9 q8 i8

            __m256i phm0 = _mm256_shuffle_epi8(d0, msk);                      // q7 q6 q5 q4 i7 i6 i5 i4 . q3 q2 q1 q0 i3 i2 i1 i0
            __m256i phm1 = _mm256_shuffle_epi8(d1, msk);                      // qF qE qD qC iF iE iD iC . qB qA q9 q8 iB iA i9 i8

            __m256i vi = _mm256_unpacklo_epi64(phm0, phm1);                   // iF iE iD iC i7 i6 i5 i4 . iB iA i9 i8 i3 i2 i1 i0
            __m256i vq = _mm256_unpackhi_epi64(phm0, phm1);                   // qF qE qD qC q7 q6 q5 q4 . qB qA q9 q8 q3 q2 q1 q0

            __m256i dsi = _mm256_madd_epi16(vi, c);
            __m256i dsq = _mm256_madd_epi16(vq, c);

            acc[0] = _mm256_add_epi32(acc[0], dsi);
            acc[1] = _mm256_add_epi32(acc[1], dsq);
        }

        __m256i ps0 = _mm256_unpacklo_epi32(acc[0], acc[1]); // qs5 is5 qs4 is4  qs1 is1 qs0 is0
        __m256i ps1 = _mm256_unpackhi_epi32(acc[0], acc[1]); // qs7 is7 qs5 is5  qs3 is3 qs2 is2
        __m256i psh = _mm256_add_epi32(ps0, ps1);            // qss3 iss3 . qss2 iss2 . qss1 iss1 . qss0 iss0
        __m256i pshi = _mm256_permute4x64_epi64 (psh, _MM_SHUFFLE(3, 2, 3, 2));  //     qss3 iss3 . qss2 iss2
        __m256i pshm = _mm256_add_epi32(psh, pshi);                              //     qsN1 isN1 . qsN0 isN0
        __m256i pshl = _mm256_unpackhi_epi64(pshm, pshm);
        __m256i pshk = _mm256_add_epi32(pshl, pshm);
        __m256i pshnorm = _mm256_srli_epi32(pshk, 15);                           //     x x . x x . x q . x i

        out[(n >> decim_bits) + 0] = _mm256_extract_epi16(pshnorm, 0);
        out[(n >> decim_bits) + 1] = _mm256_extract_epi16(pshnorm, 2);
    }
}

#undef TEMPLATE_FUNC_NAME
