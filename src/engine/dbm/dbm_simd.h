#ifndef PTPN_ENGINE_DBM_SIMD_H
#define PTPN_ENGINE_DBM_SIMD_H

#include <cstddef>
#include <cstdint>
#include <limits>

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "engine/dbm/clock_state.h"

namespace ptpn::engine::detail
{

// SIMD-accelerated (AVX2 / ARM NEON) row relaxation and zone inclusion kernels
// for Floyd-Warshall DBM closure, with exact overflow-safe scalar fallback.

/// Computes `lhs + rhs` with saturation at `INF_TIME` and `INT_MIN`.
inline int add_bound_exact(int lhs, int rhs) noexcept
{
    if (lhs == INF_TIME || rhs == INF_TIME)
    {
        return INF_TIME;
    }
    const int64_t sum = static_cast<int64_t>(lhs) + static_cast<int64_t>(rhs);
    if (sum >= static_cast<int64_t>(INF_TIME))
    {
        return INF_TIME;
    }
    constexpr int64_t kMinInt = static_cast<int64_t>(std::numeric_limits<int>::min());
    if (sum <= kMinInt)
    {
        return std::numeric_limits<int>::min();
    }
    return static_cast<int>(sum);
}

inline void relax_row_scalar(int *row_i, int ik, const int *row_k, std::size_t n) noexcept
{
    if (ik == 0)
    {
        for (std::size_t j = 0; j < n; ++j)
        {
            if (row_k[j] < row_i[j])
            {
                row_i[j] = row_k[j];
            }
        }
        return;
    }
    for (std::size_t j = 0; j < n; ++j)
    {
        const int kj = row_k[j];
        if (kj == INF_TIME)
        {
            continue;
        }
        const int cand = add_bound_exact(ik, kj);
        if (cand < row_i[j])
        {
            row_i[j] = cand;
        }
    }
}

/// Relaxes row `i` against pivot row `k`: `row_i[j] = min(row_i[j], ik + row_k[j])`.
inline void relax_row(int *row_i, int ik, const int *row_k, std::size_t n) noexcept
{
    if (ik == INF_TIME)
    {
        return;
    }
#if defined(__AVX2__)
    constexpr int kMinInt = std::numeric_limits<int>::min();
    if (ik == kMinInt)
    {
        relax_row_scalar(row_i, ik, row_k, n);
        return;
    }

    std::size_t j = 0;
    if (ik == 0)
    {
        for (; j + 8 <= n; j += 8)
        {
            const __m256i vi = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(row_i + j));
            const __m256i vk = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(row_k + j));
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(row_i + j), _mm256_min_epi32(vi, vk));
        }
    }
    else if (ik > 0)
    {
        const __m256i v_ik = _mm256_set1_epi32(ik);
        const __m256i v_inf = _mm256_set1_epi32(INF_TIME);
        const __m256i v_limit = _mm256_set1_epi32(INF_TIME - ik);
        for (; j + 8 <= n; j += 8)
        {
            const __m256i vi = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(row_i + j));
            const __m256i vk = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(row_k + j));
            const __m256i ovf = _mm256_cmpgt_epi32(vk, v_limit);
            const __m256i sum = _mm256_add_epi32(v_ik, vk);
            const __m256i cand = _mm256_blendv_epi8(sum, v_inf, ovf);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(row_i + j), _mm256_min_epi32(vi, cand));
        }
    }
    else
    {
        const __m256i v_ik = _mm256_set1_epi32(ik);
        const __m256i v_inf = _mm256_set1_epi32(INF_TIME);
        const __m256i v_min = _mm256_set1_epi32(kMinInt);
        const __m256i v_udf_limit = _mm256_set1_epi32(kMinInt - ik);
        for (; j + 8 <= n; j += 8)
        {
            const __m256i vi = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(row_i + j));
            const __m256i vk = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(row_k + j));
            const __m256i inf_mask = _mm256_cmpeq_epi32(vk, v_inf);
            const __m256i udf_mask = _mm256_cmpgt_epi32(v_udf_limit, vk);
            const __m256i sum = _mm256_add_epi32(v_ik, vk);
            const __m256i with_udf = _mm256_blendv_epi8(sum, v_min, udf_mask);
            const __m256i cand = _mm256_blendv_epi8(with_udf, v_inf, inf_mask);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(row_i + j), _mm256_min_epi32(vi, cand));
        }
    }

    if (j < n)
    {
        relax_row_scalar(row_i + j, ik, row_k + j, n - j);
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    std::size_t j = 0;
    if (ik == 0)
    {
        for (; j + 4 <= n; j += 4)
        {
            const int32x4_t vi = vld1q_s32(row_i + j);
            const int32x4_t vk = vld1q_s32(row_k + j);
            vst1q_s32(row_i + j, vminq_s32(vi, vk));
        }
    }
    if (j < n)
    {
        relax_row_scalar(row_i + j, ik, row_k + j, n - j);
    }
#else
    relax_row_scalar(row_i, ik, row_k, n);
#endif
}

/// Returns true iff `a[t] <= b[t]` for every entry `t < count` (DBM inclusion check).
inline bool zone_included_in(const int *a, const int *b, std::size_t count) noexcept
{
    std::size_t i = 0;
#if defined(__AVX2__)
    for (; i + 8 <= count; i += 8)
    {
        const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i));
        const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(b + i));
        const __m256i gt = _mm256_cmpgt_epi32(va, vb);
        if (!_mm256_testz_si256(gt, gt))
        {
            return false;
        }
    }
#endif
    for (; i < count; ++i)
    {
        if (a[i] > b[i])
        {
            return false;
        }
    }
    return true;
}

} // namespace ptpn::engine::detail

#endif // PTPN_ENGINE_DBM_SIMD_H
