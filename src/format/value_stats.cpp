#include "format/value_format.hpp"

#include <keel/algo.h>
#include <keel/arena.h>
#include <keel/format.h>
#include <keel/math.h>
#include <numkit/value/object.hpp>
#include <numkit/value/sparse_ops.hpp>
#include <numkit/value/table_payload.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/coercions.hpp>

namespace numkit::ide {


namespace {

[[nodiscard]] VarStatsData computeSparseVarStats(
    const Value& val,
    keel::usize slice_len,
    bool inline_mode,
    VarStatsScope scope
) {
    VarStatsData out{};
    if (scope == VarStatsScope::None || slice_len == 0u) return out;
    const SparseData* sp = SparseValueAccess::constData(val);
    if (!sp) return out;

    const keel::usize nnz_stored = sp->isLogical()
        ? sp->logicalMat().nnz()
        : (sp->isComplex() ? sp->complexMat().nnz() : sp->doubleMat().nnz());
    if (inline_mode && nnz_stored > kInlineStatsMaxNumel) return out;

    const bool collect_order =
        (scope == VarStatsScope::Full) &&
        (nnz_stored <= (inline_mode ? kSortOrderStatsMaxNumel : kExplicitSortOrderMaxNumel));
    keel::Array<keel::f64> samples;
    if (collect_order) {
        samples.reserve(nnz_stored);
    }

    keel::f64 mn = 0.0;
    keel::f64 mx = 0.0;
    keel::f64 mean = 0.0;
    keel::f64 m2 = 0.0;
    keel::u64 nz_finite = 0u;
    bool has_nan = false;

    auto push_nz = [&](keel::f64 x) {
        if (keel::is_nan(x)) {
            has_nan = true;
            return;
        }
        if (!keel::is_finite(x)) return;
        if (nz_finite == 0u) {
            mn = x;
            mx = x;
            mean = x;
        } else {
            if (x < mn) mn = x;
            if (x > mx) mx = x;
            const keel::f64 delta = x - mean;
            mean += delta / keel::as<keel::f64>(nz_finite + 1u);
            m2 += delta * (x - mean);
        }
        ++nz_finite;
        if (collect_order) {
            samples.push_back(x);
        }
    };

    if (sp->isLogical()) {
        for (keel::usize i = 0u; i < sp->logicalMat().values.size(); ++i) {
            push_nz(sp->logicalMat().values[i] ? 1.0 : 0.0);
        }
    } else if (sp->isComplex()) {
        for (keel::usize i = 0u; i < sp->complexMat().values.size(); ++i) {
            push_nz(keel::abs(sp->complexMat().values[i]));
        }
    } else {
        for (keel::usize i = 0u; i < sp->doubleMat().values.size(); ++i) {
            push_nz(sp->doubleMat().values[i]);
        }
    }

    const keel::u64 implicit_zeros = (slice_len > nnz_stored)
        ? keel::as<keel::u64>(slice_len - nnz_stored)
        : 0u;

    keel::u64 finite_n = nz_finite;
    if (implicit_zeros > 0u) {
        if (nz_finite == 0u) {
            mn = 0.0;
            mx = 0.0;
            mean = 0.0;
            m2 = 0.0;
            finite_n = implicit_zeros;
        } else {
            if (0.0 < mn) mn = 0.0;
            if (0.0 > mx) mx = 0.0;
            // Exact Chan's parallel variance combination with `implicit_zeros` copies of 0.0.
            const keel::u64 total_n = nz_finite + implicit_zeros;
            const keel::f64 n_a = keel::as<keel::f64>(nz_finite);
            const keel::f64 n_b = keel::as<keel::f64>(implicit_zeros);
            const keel::f64 n_ab = keel::as<keel::f64>(total_n);
            const keel::f64 delta = -mean;
            m2 += delta * delta * (n_a * n_b / n_ab);
            mean *= (n_a / n_ab);
            finite_n = total_n;
        }
    }

    out.has_nan = has_nan;
    out.finite_count = finite_n;
    if (finite_n == 0u) return out;

    out.has_basic = true;
    out.min_val = mn;
    out.max_val = mx;
    out.mean_val = mean;
    out.var_val = (finite_n >= 2u) ? (m2 / keel::as<keel::f64>(finite_n - 1u)) : 0.0;
    out.std_val = keel::sqrt(out.var_val);

    if (collect_order) {
        keel::sort(samples.begin(), samples.end());
        keel::usize first_nonneg = 0u;
        while (first_nonneg < samples.size() && samples[first_nonneg] < 0.0) {
            ++first_nonneg;
        }
        const keel::u64 neg_u64 = keel::as<keel::u64>(first_nonneg);
        auto atVirtual = [&](keel::u64 k) noexcept -> keel::f64 {
            if (k < neg_u64) return samples[keel::as<keel::usize>(k)];
            if (k < neg_u64 + implicit_zeros) return 0.0;
            return samples[keel::as<keel::usize>(k - implicit_zeros)];
        };

        out.median_val = (finite_n % 2u != 0u)
            ? atVirtual(finite_n / 2u)
            : 0.5 * (atVirtual(finite_n / 2u - 1u) + atVirtual(finite_n / 2u));

        keel::f64 best_val = atVirtual(0u);
        keel::u64 best_cnt = 0u;
        keel::usize idx = 0u;
        while (idx < first_nonneg) {
            const keel::f64 v = samples[idx];
            keel::u64 cnt = 1u;
            ++idx;
            while (idx < first_nonneg && samples[idx] == v) {
                ++cnt;
                ++idx;
            }
            if (cnt > best_cnt) {
                best_cnt = cnt;
                best_val = v;
            }
        }
        keel::u64 zero_cnt = implicit_zeros;
        while (idx < samples.size() && samples[idx] == 0.0) {
            ++zero_cnt;
            ++idx;
        }
        if (zero_cnt > best_cnt) {
            best_cnt = zero_cnt;
            best_val = 0.0;
        }
        while (idx < samples.size()) {
            const keel::f64 v = samples[idx];
            keel::u64 cnt = 1u;
            ++idx;
            while (idx < samples.size() && samples[idx] == v) {
                ++cnt;
                ++idx;
            }
            if (cnt > best_cnt) {
                best_cnt = cnt;
                best_val = v;
            }
        }
        out.mode_val = best_val;
        out.has_order = true;
    }

    return out;
}

} // namespace


VarStatsData computeVarStatsStrided(
    const Value& val,
    keel::usize base_off,
    keel::usize rows,
    keel::usize row_stride,
    keel::usize cols,
    keel::usize col_stride,
    bool inline_mode,
    VarStatsScope scope
) {
    VarStatsData out{};
    if (scope == VarStatsScope::None) return out;
    const keel::usize total = val.numel();
    if (total == 0u || base_off >= total || rows == 0u || cols == 0u) return out;
    const keel::usize slice_len = rows * cols;
    if (slice_len == 0u) return out;
    if (val.isSparse()) {
        return computeSparseVarStats(val, slice_len, inline_mode, scope);
    }
    if (inline_mode && slice_len > kInlineStatsMaxNumel) return out;

    const ValueType vt = val.type();
    if (!(isFloatType(vt) || isIntegerType(vt) || vt == ValueType::LOGICAL ||
          vt == ValueType::COMPLEX || vt == ValueType::COMPLEX_SINGLE)) {
        return out;
    }

    const bool collect_order =
        (scope == VarStatsScope::Full) &&
        (slice_len <= (inline_mode ? kSortOrderStatsMaxNumel : kExplicitSortOrderMaxNumel));
    keel::Array<keel::f64> samples;
    if (collect_order) {
        samples.reserve(slice_len);
    }

    keel::f64 mn = 0.0;
    keel::f64 mx = 0.0;
    keel::f64 mean = 0.0;
    keel::f64 m2 = 0.0;
    keel::u64 finite_n = 0u;
    bool has_nan = false;

    auto push_val = [&](keel::f64 x) {
        if (keel::is_nan(x)) {
            has_nan = true;
            return;
        }
        if (!keel::is_finite(x)) return;
        if (finite_n == 0u) {
            mn = x;
            mx = x;
            mean = x;
        } else {
            if (x < mn) mn = x;
            if (x > mx) mx = x;
            const keel::f64 delta = x - mean;
            mean += delta / keel::as<keel::f64>(finite_n + 1u);
            m2 += delta * (x - mean);
        }
        ++finite_n;
        if (collect_order) {
            samples.push_back(x);
        }
    };

    const keel::usize avail_after_base = total - 1u - base_off;
    const bool rows_fit = (row_stride == 0u) || ((rows - 1u) <= avail_after_base / row_stride);
    const keel::usize max_row_off = rows_fit ? ((rows - 1u) * row_stride) : avail_after_base;
    const bool all_in_bounds = rows_fit &&
        (col_stride == 0u || ((cols - 1u) <= (avail_after_base - max_row_off) / col_stride));

    auto visit_indices = [&](auto&& fn) {
        if (all_in_bounds) {
            if (row_stride == 1u) {
                for (keel::usize c = 0u; c < cols; ++c) {
                    const keel::usize col_off = base_off + c * col_stride;
                    for (keel::usize r = 0u; r < rows; ++r) {
                        fn(col_off + r);
                    }
                }
            } else {
                for (keel::usize c = 0u; c < cols; ++c) {
                    const keel::usize col_off = base_off + c * col_stride;
                    for (keel::usize r = 0u; r < rows; ++r) {
                        fn(col_off + r * row_stride);
                    }
                }
            }
            return;
        }
        for (keel::usize c = 0u; c < cols; ++c) {
            const keel::usize col_off = base_off + c * col_stride;
            for (keel::usize r = 0u; r < rows; ++r) {
                const keel::usize idx = col_off + r * row_stride;
                if (idx < total) {
                    fn(idx);
                }
            }
        }
    };

    if (vt == ValueType::DOUBLE) {
        const keel::f64* p = val.data<keel::f64>();
        if (p) {
            visit_indices([&](keel::usize idx) { push_val(p[idx]); });
        }
    } else if (vt == ValueType::LOGICAL) {
        const keel::u8* p = val.logicalSpan().data();
        if (p) {
            visit_indices([&](keel::usize idx) { push_val(p[idx] ? 1.0 : 0.0); });
        }
    } else if (vt == ValueType::COMPLEX) {
        const keel::c64* p = val.data<keel::c64>();
        if (p) {
            visit_indices([&](keel::usize idx) { push_val(keel::abs(p[idx])); });
        }
    } else if (vt == ValueType::COMPLEX_SINGLE) {
        const keel::c32* p = val.data<keel::c32>();
        if (p) {
            visit_indices([&](keel::usize idx) { push_val(keel::as<keel::f64>(keel::abs(p[idx]))); });
        }
    } else {
        keel::ArenaTemp scratch = keel::get_scratch();
        const keel::ArrayRef<keel::f64> dv = coerce::viewDouble(val, scratch);
        visit_indices([&](keel::usize idx) { push_val(dv[idx]); });
    }

    out.has_nan = has_nan;
    out.finite_count = finite_n;
    if (finite_n == 0u) return out;

    out.has_basic = true;
    out.min_val = mn;
    out.max_val = mx;
    out.mean_val = mean;
    out.var_val = (finite_n >= 2u) ? (m2 / keel::as<keel::f64>(finite_n - 1u)) : 0.0;
    out.std_val = keel::sqrt(out.var_val);

    if (collect_order && !samples.empty()) {
        keel::sort(samples.begin(), samples.end());
        const keel::usize n = samples.size();
        out.median_val = (n % 2u != 0u)
            ? samples[n / 2u]
            : 0.5 * (samples[n / 2u - 1u] + samples[n / 2u]);

        keel::f64 best_val = samples[0u];
        keel::usize best_cnt = 1u;
        keel::usize cur_cnt = 1u;
        for (keel::usize i = 1u; i < n; ++i) {
            cur_cnt = (samples[i] == samples[i - 1u]) ? (cur_cnt + 1u) : 1u;
            if (cur_cnt > best_cnt) {
                best_cnt = cur_cnt;
                best_val = samples[i];
            }
        }
        out.mode_val = best_val;
        out.has_order = true;
    }

    return out;
}

VarStatsData computeVarStatsRange(
    const Value& val,
    keel::usize start,
    keel::usize count,
    bool inline_mode,
    VarStatsScope scope
) {
    if (scope == VarStatsScope::None) return VarStatsData{};
    const keel::usize total = val.numel();
    if (total == 0u || start >= total) return VarStatsData{};
    const keel::usize clamped = (count > total - start) ? (total - start) : count;
    return computeVarStatsStrided(val, start, clamped, 1u, 1u, clamped, inline_mode, scope);
}

SliceLayout computeSliceLayout(
    const Dims& d,
    const SliceSpec& req_slice,
    keel::u64 fallback_page
) {
    SliceLayout lay;
    keel::SmallArray<keel::u64, 4> dims_u64;
    for (keel::i32 i = 0; i < d.ndim(); ++i) {
        dims_u64.push_back(keel::as<keel::u64>(d.dim(i)));
    }
    lay.norm = normalize_slice_spec(req_slice, dims_u64.as_ref(), fallback_page);
    keel::u64 rows_u64 = 0u;
    keel::u64 cols_u64 = 0u;
    resolve_slice_shape(lay.norm, dims_u64.as_ref(), rows_u64, cols_u64, lay.total_slices);
    lay.total_rows = keel::as<keel::usize>(rows_u64);
    lay.total_cols = keel::as<keel::usize>(cols_u64);

    if (dims_u64.size() >= 2u) {
        keel::SmallArray<keel::usize, 4> strides;
        strides.resize(dims_u64.size(), 1u);
        keel::usize acc = 1u;
        for (keel::usize i = 0u; i < dims_u64.size(); ++i) {
            strides[i] = acc;
            acc *= keel::as<keel::usize>(dims_u64[i]);
        }
        lay.row_stride = strides[lay.norm.row_dim];
        lay.col_stride = strides[lay.norm.col_dim];
        keel::usize base = 0u;
        for (keel::usize i = 0u; i < dims_u64.size(); ++i) {
            if (i == lay.norm.row_dim || i == lay.norm.col_dim) {
                continue;
            }
            base += keel::as<keel::usize>(lay.norm.indices[i]) * strides[i];
        }
        lay.base_off = base;

        if (lay.norm.row_dim == 0u && lay.norm.col_dim == 1u) {
            keel::u64 page_acc = 0u;
            keel::u64 mul = 1u;
            for (keel::usize i = 2u; i < dims_u64.size(); ++i) {
                page_acc += lay.norm.indices[i] * mul;
                mul *= keel::max<keel::u64>(1u, dims_u64[i]);
            }
            lay.linear_page = page_acc;
        }
    } else {
        lay.row_stride = 1u;
        lay.col_stride = lay.total_rows;
        lay.base_off = 0u;
    }
    return lay;
}

WorkspaceVarEntry buildVarEntry(
    keel::StringRef name,
    const Value& val,
    VarStatsScope stats_scope
) {
    WorkspaceVarEntry e;
    e.name = keel::String::from(name);
    if (const TablePayload* tp = tablePayloadConst(val)) {
        e.class_name = formatValueClassName(val);
        e.preview = buildValuePreview(val);
        e.dtype = WireDType::Object;
        e.kind = VarKind::Object;
        e.can_drill = true;
        e.numel = keel::as<keel::u64>(tp->nrows) * keel::as<keel::u64>(tp->width());
        e.bytes = keel::as<keel::u64>(val.deepBytes());
        e.dims.push_back(keel::as<keel::u64>(tp->nrows));
        e.dims.push_back(keel::as<keel::u64>(tp->width()));
        return e;
    }
    e.class_name = formatValueClassName(val);
    e.preview = buildValuePreview(val);
    e.dtype = toWireDType(val.type());
    e.kind = classifyVarKind(val);
    e.can_drill = (val.type() != ValueType::EMPTY && !val.isUnset() && !val.isDeleted());
    e.numel = keel::as<keel::u64>(val.numel());
    e.bytes = keel::as<keel::u64>(val.deepBytes());

    const Dims& d = val.dims();
    for (keel::i32 i = 0; i < d.ndim(); ++i) {
        e.dims.push_back(keel::as<keel::u64>(d.dim(i)));
    }
    if (stats_scope != VarStatsScope::None) {
        e.stats = computeVarStatsRange(val, 0u, val.numel(), true, stats_scope);
    }
    return e;
}

} // namespace numkit::ide
