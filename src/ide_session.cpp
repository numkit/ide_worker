#include <numkit/ide/ide_session.hpp>

#include "ide_figure_service.hpp"

#include <keel/algo.h>
#include <keel/arena.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/number.h>
#include <keel/ring.h>
#include <keel/smart_ptr.h>
#include <keel/sync.h>
#include <keel/thread.h>
#include <numkit/core/lexer.hpp>
#include <numkit/core/parser.hpp>
#include <numkit/graphics/library.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/sparse_ops.hpp>

#include <exception>

namespace numkit::ide {

namespace {

constexpr keel::usize kInlineStatsMaxNumel = 4000000u;
constexpr keel::usize kSortOrderStatsMaxNumel = 262144u;
constexpr keel::usize kExplicitSortOrderMaxNumel = 4000000u;
constexpr keel::usize kInspectChildrenStatsBudget = 16000000u;
constexpr keel::usize kMaxInspectStructArrayCells = 10000u;
constexpr keel::usize kMaxInspectCellArrayCells = 10000u;

[[nodiscard]] WireDType toWireDType(ValueType t) noexcept {
    switch (t) {
    case ValueType::EMPTY:       return WireDType::Empty;
    case ValueType::DOUBLE:      return WireDType::Float64;
    case ValueType::SINGLE:      return WireDType::Float32;
    case ValueType::COMPLEX:
    case ValueType::COMPLEX_SINGLE: return WireDType::Complex64;
    case ValueType::LOGICAL:     return WireDType::Logical;
    case ValueType::CHAR:        return WireDType::Char;
    case ValueType::INT8:        return WireDType::Int8;
    case ValueType::INT16:       return WireDType::Int16;
    case ValueType::INT32:       return WireDType::Int32;
    case ValueType::INT64:       return WireDType::Int64;
    case ValueType::UINT8:       return WireDType::UInt8;
    case ValueType::UINT16:      return WireDType::UInt16;
    case ValueType::UINT32:      return WireDType::UInt32;
    case ValueType::UINT64:      return WireDType::UInt64;
    case ValueType::STRING:      return WireDType::String;
    case ValueType::CELL:        return WireDType::Cell;
    case ValueType::STRUCT:      return WireDType::Struct;
    case ValueType::FUNC_HANDLE: return WireDType::FuncHandle;
    case ValueType::OBJECT:
    case ValueType::CSL:         return WireDType::Object;
    }
    return WireDType::Empty;
}

[[nodiscard]] VarKind classifyVarKind(const Value& val) noexcept {
    switch (val.type()) {
    case ValueType::STRING:
    case ValueType::CHAR:
        return VarKind::String;
    case ValueType::STRUCT:
        return VarKind::Struct;
    case ValueType::CELL:
        return VarKind::Cell;
    case ValueType::FUNC_HANDLE:
        return VarKind::FuncHandle;
    case ValueType::OBJECT:
    case ValueType::CSL:
        return VarKind::Object;
    default:
        break;
    }
    const Dims& d = val.dims();
    if (d.ndim() > 2 || (d.ndim() == 3 && d.pages() > 1u)) {
        return VarKind::NDArray;
    }
    if (val.numel() == 1u && d.rows() == 1u && d.cols() == 1u) {
        return VarKind::Scalar;
    }
    if (d.rows() == 1u || d.cols() == 1u) {
        return VarKind::Vector;
    }
    return VarKind::Matrix;
}

[[nodiscard]] keel::String formatCompactDouble(keel::f64 v) {
    if (keel::is_nan(v)) return keel::String::from("NaN");
    if (keel::is_inf(v)) return keel::String::from(v > 0.0 ? "Inf" : "-Inf");
    if (v == 0.0) return keel::String::from("0");
    if (keel::abs(v) < 1e15) {
        const keel::i64 iv = keel::as<keel::i64>(v);
        if (keel::as<keel::f64>(iv) == v) {
            return keel::format("{}", iv);
        }
    }
    return keel::format("{:.6g}", v);
}

[[nodiscard]] keel::String formatComplexScalar(keel::c64 z) {
    keel::String out = formatCompactDouble(z.re);
    if (keel::is_nan(z.im) || z.im >= 0.0) {
        out.push_back('+');
    }
    out.append(formatCompactDouble(z.im));
    out.push_back('i');
    return out;
}

[[nodiscard]] keel::String formatIntegerAt(const Value& val, keel::usize idx) {
    const void* raw = val.rawData();
    if (!raw) return keel::String::from("0");
    switch (val.type()) {
    case ValueType::INT8:   return keel::format("{}", static_cast<const keel::i8*>(raw)[idx]);
    case ValueType::INT16:  return keel::format("{}", static_cast<const keel::i16*>(raw)[idx]);
    case ValueType::INT32:  return keel::format("{}", static_cast<const keel::i32*>(raw)[idx]);
    case ValueType::INT64:  return keel::format("{}", static_cast<const keel::i64*>(raw)[idx]);
    case ValueType::UINT8:  return keel::format("{}", static_cast<const keel::u8*>(raw)[idx]);
    case ValueType::UINT16: return keel::format("{}", static_cast<const keel::u16*>(raw)[idx]);
    case ValueType::UINT32: return keel::format("{}", static_cast<const keel::u32*>(raw)[idx]);
    case ValueType::UINT64: return keel::format("{}", static_cast<const keel::u64*>(raw)[idx]);
    default:                return keel::String::from("0");
    }
}

[[nodiscard]] keel::String formatDimsString(const Dims& d) {
    keel::String out = keel::format("{}x{}", d.rows(), d.cols());
    for (keel::i32 i = 2; i < d.ndim(); ++i) {
        keel::format_into(out, "x{}", d.dim(i));
    }
    return out;
}

[[nodiscard]] keel::StringRef truncateUtf8Bytes(keel::StringRef s, keel::usize max_bytes) noexcept {
    if (s.size() <= max_bytes) return s;
    keel::usize n = max_bytes;
    while (n > 0u && ((keel::as<keel::u8>(s[n]) & 0xC0u) == 0x80u)) {
        --n;
    }
    return s.substr(0u, n);
}

[[nodiscard]] keel::String formatFuncHandlePreview(const Value& val) {
    const keel::StringRef src = val.funcHandleSourceRef();
    if (!src.empty()) {
        if (src.size() <= 64u) {
            return keel::String::from(src);
        }
        return keel::format("{}...", truncateUtf8Bytes(src, 61u));
    }
    const keel::StringRef fn = val.funcHandleNameRef();
    if (!fn.empty()) {
        return keel::format("@{}", fn);
    }
    return keel::String::from("@<anonymous>");
}

[[nodiscard]] keel::String buildValuePreview(const Value& val) {
    const ValueType vt = val.type();
    if (vt == ValueType::EMPTY || (val.isEmpty() && !val.isStruct() && !val.isCell() && !val.isText())) {
        return keel::String::from("[]");
    }
    if (val.isSparse()) {
        const Dims& d = val.dims();
        const bool is_cplx = (vt == ValueType::COMPLEX || vt == ValueType::COMPLEX_SINGLE);
        return is_cplx
            ? keel::format("[{} sparse complex {}] ({} nnz)", formatDimsString(d), mtypeName(vt), val.sparseNnz())
            : keel::format("[{} sparse {}] ({} nnz)", formatDimsString(d), mtypeName(vt), val.sparseNnz());
    }
    if (val.isObject()) {
        const Dims& d = val.dims();
        const keel::String cls = val.objectClassName();
        return keel::format("[{} {}]", formatDimsString(d), cls.empty() ? keel::StringRef("object") : cls.as_ref());
    }
    if (val.isScalar()) {
        if (vt == ValueType::DOUBLE) return formatCompactDouble(val.toScalar());
        if (vt == ValueType::SINGLE) return formatCompactDouble(val.toScalar());
        if (vt == ValueType::LOGICAL) return keel::String::from(val.toBool() ? "true" : "false");
        if (vt == ValueType::COMPLEX || vt == ValueType::COMPLEX_SINGLE) return formatComplexScalar(val.toComplex());
        if (isIntegerType(vt)) return formatIntegerAt(val, 0u);
        if (vt == ValueType::CHAR) return keel::format("'{}'", val.toString());
        if (vt == ValueType::STRING) {
            if (val.stringIsMissing(0u)) return keel::String::from("<missing>");
            const keel::StringRef sr = val.stringElemRef(0u);
            if (sr.size() <= 64u) return keel::format("\"{}\"", sr);
            return keel::format("\"{}...\"", truncateUtf8Bytes(sr, 61u));
        }
        if (vt == ValueType::FUNC_HANDLE) {
            return formatFuncHandlePreview(val);
        }
    }

    if (vt == ValueType::CHAR) {
        const Dims& d = val.dims();
        if (d.rows() <= 1u && val.numel() <= 64u) {
            return keel::format("'{}'", val.toString());
        }
        return keel::format("[{} char]", formatDimsString(d));
    }

    if (vt == ValueType::FUNC_HANDLE) {
        return formatFuncHandlePreview(val);
    }

    const Dims& d = val.dims();
    const bool is_cplx = (vt == ValueType::COMPLEX || vt == ValueType::COMPLEX_SINGLE);
    keel::String out = is_cplx
        ? keel::format("[{} complex {}]", formatDimsString(d), mtypeName(vt))
        : keel::format("[{} {}]", formatDimsString(d), mtypeName(vt));
    const keel::usize n = val.numel();
    if (n > 0u && n <= 10u && (isFloatType(vt) || isIntegerType(vt) || vt == ValueType::LOGICAL)) {
        keel::ArenaTemp scratch = keel::get_scratch();
        const keel::ArrayRef<keel::c64> cv = is_cplx ? val.viewComplex(scratch) : keel::ArrayRef<keel::c64>{};
        const keel::ArrayRef<keel::f64> dv = (!is_cplx && isFloatType(vt)) ? val.viewDouble(scratch) : keel::ArrayRef<keel::f64>{};
        out.append(" [");
        for (keel::usize i = 0; i < n; ++i) {
            if (i > 0u) out.push_back(' ');
            if (vt == ValueType::LOGICAL) {
                out.append(val.logicalData()[i] ? "1" : "0");
            } else if (isIntegerType(vt)) {
                out.append(formatIntegerAt(val, i));
            } else if (is_cplx) {
                out.append(formatComplexScalar(cv[i]));
            } else {
                out.append(formatCompactDouble(dv[i]));
            }
        }
        out.push_back(']');
    }
    return out;
}

[[nodiscard]] keel::String formatStructElemSummary(
    const Value& val,
    keel::usize elem_idx,
    keel::ArrayRef<keel::String> order
) {
    if (!val.isStruct()) {
        return buildValuePreview(val);
    }
    if (order.empty() || elem_idx >= val.numel()) {
        return keel::String::from("[1x1 struct]");
    }
    const auto& fmap = val.isStructArray() ? val.structArrayElem(elem_idx) : val.structFields();
    constexpr keel::usize kMaxSummaryFields = 3u;
    constexpr keel::usize kMaxSummaryBytes = 64u;
    keel::String out;
    const keel::usize limit = keel::min(order.size(), kMaxSummaryFields);
    for (keel::usize f = 0u; f < limit; ++f) {
        const Value* fv = fmap.get(order[f].as_ref());
        const keel::String pv = fv ? buildValuePreview(*fv) : keel::String::from("[]");
        const keel::String part = keel::format("{}={}", order[f], pv);
        if (f > 0u) {
            if (out.size() + 2u + part.size() > kMaxSummaryBytes) {
                out.append(", ...");
                return out;
            }
            out.append(", ");
        }
        out.append(part);
    }
    if (order.size() > kMaxSummaryFields) {
        out.append(", ...");
    }
    if (out.size() > kMaxSummaryBytes) {
        return keel::format("{}...", truncateUtf8Bytes(out.as_ref(), kMaxSummaryBytes - 3u));
    }
    return out;
}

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

    const keel::usize nnz_stored = sp->isLogical
        ? sp->l.nnz()
        : (sp->isComplex ? sp->c.nnz() : sp->d.nnz());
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

    if (sp->isLogical) {
        for (keel::usize i = 0u; i < sp->l.values.size(); ++i) {
            push_nz(sp->l.values[i] ? 1.0 : 0.0);
        }
    } else if (sp->isComplex) {
        for (keel::usize i = 0u; i < sp->c.values.size(); ++i) {
            push_nz(keel::abs(sp->c.values[i]));
        }
    } else {
        for (keel::usize i = 0u; i < sp->d.values.size(); ++i) {
            push_nz(sp->d.values[i]);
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

[[nodiscard]] VarStatsData computeVarStatsStrided(
    const Value& val,
    keel::usize base_off,
    keel::usize rows,
    keel::usize row_stride,
    keel::usize cols,
    keel::usize col_stride,
    bool inline_mode,
    VarStatsScope scope = VarStatsScope::Full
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
        const keel::f64* p = val.doubleData();
        if (p) {
            visit_indices([&](keel::usize idx) { push_val(p[idx]); });
        }
    } else if (vt == ValueType::LOGICAL) {
        const keel::u8* p = val.logicalData();
        if (p) {
            visit_indices([&](keel::usize idx) { push_val(p[idx] ? 1.0 : 0.0); });
        }
    } else if (vt == ValueType::COMPLEX) {
        const keel::c64* p = val.complexData();
        if (p) {
            visit_indices([&](keel::usize idx) { push_val(keel::abs(p[idx])); });
        }
    } else if (vt == ValueType::COMPLEX_SINGLE) {
        const keel::c32* p = val.complexSingleData();
        if (p) {
            visit_indices([&](keel::usize idx) { push_val(keel::as<keel::f64>(keel::abs(p[idx]))); });
        }
    } else {
        keel::ArenaTemp scratch = keel::get_scratch();
        const keel::ArrayRef<keel::f64> dv = val.viewDouble(scratch);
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

[[nodiscard]] VarStatsData computeVarStatsRange(
    const Value& val,
    keel::usize start,
    keel::usize count,
    bool inline_mode,
    VarStatsScope scope = VarStatsScope::Full
) {
    if (scope == VarStatsScope::None) return VarStatsData{};
    const keel::usize total = val.numel();
    if (total == 0u || start >= total) return VarStatsData{};
    const keel::usize clamped = (count > total - start) ? (total - start) : count;
    return computeVarStatsStrided(val, start, clamped, 1u, 1u, clamped, inline_mode, scope);
}

struct SliceLayout {
    SliceSpec norm{};
    keel::usize total_rows = 0u;
    keel::usize total_cols = 0u;
    keel::u64 total_slices = 1u;
    keel::usize base_off = 0u;
    keel::usize row_stride = 1u;
    keel::usize col_stride = 1u;
    keel::u64 linear_page = 0u;
};

[[nodiscard]] SliceLayout computeSliceLayout(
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

[[nodiscard]] WorkspaceVarEntry buildVarEntry(
    keel::StringRef name,
    const Value& val,
    VarStatsScope stats_scope
) {
    WorkspaceVarEntry e;
    e.name = keel::String::from(name);
    if (val.isObject()) {
        e.class_name = val.objectClassName();
    } else {
        e.class_name = keel::String::from(mtypeName(val.type()));
    }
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

[[nodiscard]] keel::Array<keel::String> collectWorkspaceNames(Engine& engine) {
    keel::Array<keel::String> names = engine.workspaceVarNames(true);
    keel::sort(names.begin(), names.end());
    return names;
}

[[nodiscard]] const Value* findRootVariable(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    keel::StringRef root_name
) {
    if (debug_snap) {
        for (keel::usize i = 0u; i < debug_snap->variables.size(); ++i) {
            if (debug_snap->variables[i].name == root_name) {
                const Value* v = debug_snap->variables[i].value;
                if (v && !v->isDeleted() && !v->isUnset()) {
                    return v;
                }
            }
        }
    }
    const Value* cur = engine.getVariable(root_name);
    if (!cur || cur->isDeleted() || cur->isUnset()) {
        return nullptr;
    }
    return cur;
}

[[nodiscard]] const Value* resolveValuePath(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    keel::StringRef root_name,
    keel::ArrayRef<InspectStep> path,
    keel::Array<Value>& temp_owners,
    keel::String& err_out
) {
    const Value* cur = findRootVariable(engine, debug_snap, root_name);
    if (!cur) {
        err_out = keel::format("Variable '{}' not found", root_name);
        return nullptr;
    }

    temp_owners.reserve(path.size());
    for (keel::usize i = 0; i < path.size(); ++i) {
        const InspectStep& st = path[i];
        if (st.kind == StepKind::Field) {
            if (!cur->isStruct()) {
                err_out = keel::String::from("Path step '.field' requires a struct");
                return nullptr;
            }
            if (!cur->isStructArray()) {
                if (!cur->hasField(st.field_name.as_ref())) {
                    err_out = keel::format("Field '{}' not found", st.field_name);
                    return nullptr;
                }
                cur = &cur->field(st.field_name.as_ref());
            } else if (cur->numel() == 1u) {
                const auto& fmap = cur->structArrayElem(0u);
                const Value* fv = fmap.get(st.field_name.as_ref());
                if (!fv) {
                    err_out = keel::format("Field '{}' not found", st.field_name);
                    return nullptr;
                }
                cur = fv;
            } else {
                err_out = keel::String::from("Cannot access '.field' on non-scalar struct array without index");
                return nullptr;
            }
        } else if (st.kind == StepKind::StructElem) {
            if (!cur->isStruct() || st.index >= cur->numel()) {
                err_out = keel::String::from("Struct element index out of range");
                return nullptr;
            }
            temp_owners.push_back(cur->elemAt(keel::as<keel::usize>(st.index)));
            cur = &temp_owners.back();
        } else if (st.kind == StepKind::CellElem) {
            if (!cur->isCell() || st.index >= cur->numel()) {
                err_out = keel::String::from("Cell element index out of range");
                return nullptr;
            }
            cur = &cur->cellAt(keel::as<keel::usize>(st.index));
        } else {
            err_out = keel::String::from("Invalid path step kind");
            return nullptr;
        }
    }
    return cur;
}

[[nodiscard]] bool isValidIdentifier(keel::StringRef s) noexcept {
    if (s.empty()) return false;
    const char c0 = s[0u];
    const bool ok0 = (c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z');
    if (!ok0) return false;
    for (keel::usize i = 1u; i < s.size(); ++i) {
        const char c = s[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

[[nodiscard]] Value cloneStructWithRenamedField(
    const Value& src,
    keel::StringRef old_name,
    keel::StringRef new_name
) {
    const Dims& d = src.dims();
    const bool is_arr = src.isStructArray();
    Value dst = is_arr
        ? Value::structArray(d.rows(), d.cols())
        : Value::structure();

    const keel::Array<keel::String> order = src.fieldNamesInOrder();
    const keel::usize n = src.numel();
    for (keel::usize e = 0u; e < n; ++e) {
        const auto& fmap = is_arr ? src.structArrayElem(e) : src.structFields();
        for (keel::usize f = 0u; f < order.size(); ++f) {
            const keel::StringRef src_field = order[f].as_ref();
            const keel::StringRef dst_field = (src_field == old_name) ? new_name : src_field;
            if (const Value* fv = fmap.get(src_field)) {
                dst.setField(e, dst_field, *fv);
            }
        }
    }
    return dst;
}

bool mutateStructNode(Value& target, const MutateVarRequest& req, keel::String& err_out) {
    if (!target.isStruct()) {
        err_out = keel::String::from("Target is not a struct");
        return false;
    }

    switch (req.kind) {
    case MutateKind::StructAddField: {
        if (!isValidIdentifier(req.new_name.as_ref())) {
            err_out = keel::String::from("Invalid field identifier");
            return false;
        }
        if (target.hasField(req.new_name.as_ref())) {
            err_out = keel::format("Field '{}' already exists", req.new_name);
            return false;
        }
        target.setFieldAll(req.new_name.as_ref(), Value::Empty);
        return true;
    }
    case MutateKind::StructDeleteField: {
        if (!target.hasField(req.target_name.as_ref())) {
            err_out = keel::format("Field '{}' not found", req.target_name);
            return false;
        }
        target.removeField(req.target_name.as_ref());
        return true;
    }
    case MutateKind::StructDuplicateField: {
        if (!target.hasField(req.target_name.as_ref())) {
            err_out = keel::format("Field '{}' not found", req.target_name);
            return false;
        }
        if (!isValidIdentifier(req.new_name.as_ref())) {
            err_out = keel::String::from("Invalid target field identifier");
            return false;
        }
        if (target.hasField(req.new_name.as_ref())) {
            err_out = keel::format("Field '{}' already exists", req.new_name);
            return false;
        }
        const bool is_arr = target.isStructArray();
        const keel::usize n = target.numel();
        for (keel::usize e = 0u; e < n; ++e) {
            const Value* src_val = is_arr
                ? target.structArrayElem(e).get(req.target_name.as_ref())
                : target.structFields().get(req.target_name.as_ref());
            target.setField(e, req.new_name.as_ref(), src_val ? *src_val : Value::Empty);
        }
        return true;
    }
    case MutateKind::StructRenameField: {
        if (!target.hasField(req.target_name.as_ref())) {
            err_out = keel::format("Field '{}' not found", req.target_name);
            return false;
        }
        if (!isValidIdentifier(req.new_name.as_ref())) {
            err_out = keel::String::from("Invalid field identifier");
            return false;
        }
        if (req.target_name == req.new_name) {
            return true;
        }
        if (target.hasField(req.new_name.as_ref())) {
            err_out = keel::format("Field '{}' already exists", req.new_name);
            return false;
        }
        target = cloneStructWithRenamedField(target, req.target_name.as_ref(), req.new_name.as_ref());
        return true;
    }
    default:
        err_out = keel::String::from("Unsupported struct mutation");
        return false;
    }
}

bool mutateStructAtPath(
    Value& cur,
    keel::ArrayRef<InspectStep> path,
    keel::usize depth,
    const MutateVarRequest& req,
    keel::String& err_out
) {
    if (depth == path.size()) {
        return mutateStructNode(cur, req, err_out);
    }
    const InspectStep& st = path[depth];
    if (st.kind == StepKind::Field) {
        if (!cur.isStruct()) {
            err_out = keel::String::from("Path step '.field' requires a struct");
            return false;
        }
        if (!cur.isStructArray()) {
            if (!cur.hasField(st.field_name.as_ref())) {
                err_out = keel::format("Field '{}' not found", st.field_name);
                return false;
            }
            return mutateStructAtPath(cur.field(st.field_name.as_ref()), path, depth + 1u, req, err_out);
        }
        if (cur.numel() == 1u) {
            auto& fmap = cur.structArrayElem(0u);
            Value* fv = fmap.get(st.field_name.as_ref());
            if (!fv) {
                err_out = keel::format("Field '{}' not found", st.field_name);
                return false;
            }
            return mutateStructAtPath(*fv, path, depth + 1u, req, err_out);
        }
        err_out = keel::String::from("Cannot mutate '.field' on non-scalar struct array without index");
        return false;
    }
    if (st.kind == StepKind::StructElem) {
        if (!cur.isStruct() || st.index >= cur.numel()) {
            err_out = keel::String::from("Struct element index out of range");
            return false;
        }
        Value elem = cur.elemAt(keel::as<keel::usize>(st.index));
        if (!mutateStructAtPath(elem, path, depth + 1u, req, err_out)) {
            return false;
        }
        const keel::Array<keel::String> order = elem.fieldNamesInOrder();
        for (keel::usize f = 0u; f < order.size(); ++f) {
            cur.setField(keel::as<keel::usize>(st.index), order[f].as_ref(), elem.field(order[f].as_ref()));
        }
        return true;
    }
    if (st.kind == StepKind::CellElem) {
        if (!cur.isCell() || st.index >= cur.numel()) {
            err_out = keel::String::from("Cell element index out of range");
            return false;
        }
        return mutateStructAtPath(cur.cellAt(keel::as<keel::usize>(st.index)), path, depth + 1u, req, err_out);
    }
    err_out = keel::String::from("Invalid path step kind");
    return false;
}

[[nodiscard]] keel::String buildAssignStatement(
    const MutateVarRequest& req,
    const Value& leaf,
    keel::String& err_out
) {
    if (!isValidIdentifier(req.root_name.as_ref())) {
        err_out = keel::String::from("Invalid root variable name");
        return {};
    }
    keel::String lhs = req.root_name.clone();
    for (keel::usize i = 0u; i < req.path.size(); ++i) {
        const InspectStep& st = req.path[i];
        if (st.kind == StepKind::Field) {
            if (!isValidIdentifier(st.field_name.as_ref())) {
                err_out = keel::String::from("Invalid field name in path");
                return {};
            }
            keel::format_into(lhs, ".{}", st.field_name);
        } else if (st.kind == StepKind::StructElem) {
            keel::format_into(lhs, "({})", st.index + 1u);
        } else if (st.kind == StepKind::CellElem) {
            keel::format_into(lhs, "{{{}}}", st.index + 1u);
        }
    }

    const Dims& d = leaf.dims();
    const bool is_scalar_root = leaf.isScalar() && req.page == 0u && req.row == 0u && req.col == 0u && req.slice.isDefault();
    if (leaf.isCell() || !is_scalar_root) {
        const char open_ch = leaf.isCell() ? '{' : '(';
        const char close_ch = leaf.isCell() ? '}' : ')';
        if (d.ndim() >= 2 && (d.ndim() > 2 || req.page > 0u || !req.slice.isDefault())) {
            keel::SmallArray<keel::u64, 4> dims_u64;
            for (keel::i32 i = 0; i < d.ndim(); ++i) {
                dims_u64.push_back(keel::as<keel::u64>(d.dim(i)));
            }
            SliceSpec norm = normalize_slice_spec(req.slice, dims_u64.as_ref(), req.page);
            if (norm.indices.size() >= 2u) {
                norm.indices[norm.row_dim] = req.row;
                norm.indices[norm.col_dim] = req.col;
                lhs.push_back(open_ch);
                for (keel::usize i = 0u; i < norm.indices.size(); ++i) {
                    if (i > 0u) lhs.push_back(',');
                    keel::format_into(lhs, "{}", norm.indices[i] + 1u);
                }
                lhs.push_back(close_ch);
            } else {
                keel::format_into(lhs, "{}{},{}{}", open_ch, req.row + 1u, req.col + 1u, close_ch);
            }
        } else {
            keel::format_into(lhs, "{}{},{}{}", open_ch, req.row + 1u, req.col + 1u, close_ch);
        }
    }

    return keel::format("{} = ({});", lhs, req.new_name);
}

void sendError(keel::u32 req_id, keel::i32 code, keel::StringRef msg, keel::ipc::IpcChannel& channel) {
    auto f = encode_error_resp(req_id, code, msg);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleGetVarShape(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_shape_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarShapeReq", channel);
        return;
    }
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, dec.value().root_name.as_ref(), dec.value().path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    VarShapeResponse resp;
    const keel::StringRef leaf_name = dec.value().path.empty()
        ? dec.value().root_name.as_ref()
        : dec.value().path.back().field_name.as_ref();
    resp.meta = buildVarEntry(leaf_name, *val, VarStatsScope::None);
    auto f = encode_var_shape_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleGetVarStats(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_stats_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarStatsReq", channel);
        return;
    }
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, dec.value().root_name.as_ref(), dec.value().path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    const Dims& d = val->dims();
    VarStatsResponse resp;
    const bool want_slice = !dec.value().slice.isDefault() || dec.value().page >= 0;
    if (dec.value().scope == VarStatsScope::None) {
        resp.stats = VarStatsData{};
    } else if (want_slice) {
        const keel::u64 fallback_page = (dec.value().page >= 0) ? keel::as<keel::u64>(dec.value().page) : 0u;
        const SliceLayout lay = computeSliceLayout(d, dec.value().slice, fallback_page);
        resp.stats = computeVarStatsStrided(
            *val,
            lay.base_off,
            lay.total_rows,
            lay.row_stride,
            lay.total_cols,
            lay.col_stride,
            false,
            dec.value().scope
        );
    } else {
        resp.stats = computeVarStatsRange(*val, 0u, val->numel(), false, dec.value().scope);
    }
    auto f = encode_var_stats_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleGetVarTile(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_var_tile_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed GetVarTileReq", channel);
        return;
    }
    const VarTileRequest& treq = dec.value();
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, treq.root_name.as_ref(), treq.path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    const Dims& d = val->dims();
    const SliceLayout lay = computeSliceLayout(d, treq.slice, treq.page);
    const keel::usize total_rows = lay.total_rows;
    const keel::usize total_cols = lay.total_cols;

    VarTileResponse resp;
    resp.class_name = val->isObject() ? val->objectClassName() : keel::String::from(mtypeName(val->type()));
    resp.dtype = toWireDType(val->type());
    for (keel::i32 i = 0; i < d.ndim(); ++i) {
        resp.dims.push_back(keel::as<keel::u64>(d.dim(i)));
    }
    resp.total_rows = keel::as<keel::u64>(total_rows);
    resp.total_cols = keel::as<keel::u64>(total_cols);
    resp.total_pages = keel::max<keel::u64>(1u, lay.total_slices);
    resp.page = lay.linear_page;
    resp.row0 = treq.row0;
    resp.col0 = treq.col0;

    if (total_rows == 0u || total_cols == 0u ||
        treq.row0 >= resp.total_rows || treq.col0 >= resp.total_cols ||
        treq.rows == 0u || treq.cols == 0u) {
        auto f = encode_var_tile_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    const keel::usize r0 = keel::as<keel::usize>(treq.row0);
    const keel::usize c0 = keel::as<keel::usize>(treq.col0);
    const keel::usize r1 = keel::min(total_rows, r0 + keel::as<keel::usize>(treq.rows));
    const keel::usize c1 = keel::min(total_cols, c0 + keel::as<keel::usize>(treq.cols));
    const keel::usize tr = r1 - r0;
    const keel::usize tc = c1 - c0;
    resp.tile_rows = keel::as<keel::u32>(tr);
    resp.tile_cols = keel::as<keel::u32>(tc);

    const keel::usize base_off = lay.base_off;
    const keel::usize row_stride = lay.row_stride;
    const keel::usize col_stride = lay.col_stride;
    const keel::usize elem_bytes = wire_dtype_elem_bytes(resp.dtype);

    if (elem_bytes > 0u) {
        const keel::usize total_bytes = tr * tc * elem_bytes;
        resp.raw_bytes.resize(total_bytes);
        if (val->isSparse()) {
            keel::mem_zero(resp.raw_bytes.data(), total_bytes);
            if (const SparseData* sp = SparseValueAccess::constData(*val)) {
                const bool transposed = (lay.norm.row_dim == 1u && lay.norm.col_dim == 0u);
                auto scatterCsc = [&](const auto& mat, auto&& writeElem) {
                    const keel::usize col_begin = transposed ? r0 : c0;
                    const keel::usize col_count = transposed ? tr : tc;
                    const keel::usize row_begin = transposed ? c0 : r0;
                    const keel::usize row_end = row_begin + (transposed ? tc : tr);
                    const keel::usize col_limit = keel::min(mat.cols, col_begin + col_count);
                    if (mat.col_ptr.size() < mat.cols + 1u) return;
                    for (keel::usize mc = col_begin; mc < col_limit; ++mc) {
                        const keel::usize p0 = keel::as<keel::usize>(mat.col_ptr[mc]);
                        const keel::usize p1 = keel::min(keel::as<keel::usize>(mat.col_ptr[mc + 1u]), mat.row_idx.size());
                        // Binary search first stored row >= row_begin inside strictly ascending CSC column
                        keel::usize lo = p0;
                        keel::usize hi = p1;
                        while (lo < hi) {
                            const keel::usize mid = lo + (hi - lo) / 2u;
                            if (keel::as<keel::usize>(mat.row_idx[mid]) < row_begin) {
                                lo = mid + 1u;
                            } else {
                                hi = mid;
                            }
                        }
                        for (keel::usize p = lo; p < p1 && p < mat.values.size(); ++p) {
                            const keel::usize mr = keel::as<keel::usize>(mat.row_idx[p]);
                            if (mr >= row_end) break;
                            const keel::usize local_r = transposed ? (mc - r0) : (mr - r0);
                            const keel::usize local_c = transposed ? (mr - c0) : (mc - c0);
                            writeElem(local_c * tr + local_r, mat.values[p]);
                        }
                    }
                };
                if (sp->isLogical && resp.dtype == WireDType::Logical) {
                    keel::u8* dst = resp.raw_bytes.data();
                    scatterCsc(sp->l, [&](keel::usize out_idx, keel::u8 v) { dst[out_idx] = v ? 1u : 0u; });
                } else if (sp->isComplex && resp.dtype == WireDType::Complex64) {
                    keel::c64* dst = reinterpret_cast<keel::c64*>(resp.raw_bytes.data());
                    scatterCsc(sp->c, [&](keel::usize out_idx, keel::c64 v) { dst[out_idx] = v; });
                } else if (sp->isSingle && resp.dtype == WireDType::Float32) {
                    keel::f32* dst = reinterpret_cast<keel::f32*>(resp.raw_bytes.data());
                    scatterCsc(sp->d, [&](keel::usize out_idx, keel::f64 v) { dst[out_idx] = keel::as<keel::f32>(v); });
                } else if (resp.dtype == WireDType::Float64) {
                    keel::f64* dst = reinterpret_cast<keel::f64*>(resp.raw_bytes.data());
                    scatterCsc(sp->d, [&](keel::usize out_idx, keel::f64 v) { dst[out_idx] = v; });
                }
            }
        } else if (val->type() == ValueType::COMPLEX_SINGLE) {
            const keel::c32* src = val->complexSingleData();
            keel::c64* dst = reinterpret_cast<keel::c64*>(resp.raw_bytes.data());
            if (src) {
                for (keel::usize c = 0u; c < tc; ++c) {
                    const keel::usize col_off = base_off + (c0 + c) * col_stride + r0 * row_stride;
                    for (keel::usize r = 0u; r < tr; ++r) {
                        const keel::c32 z = src[col_off + r * row_stride];
                        dst[c * tr + r] = keel::c64(keel::as<keel::f64>(z.real()),
                                                    keel::as<keel::f64>(z.imag()));
                    }
                }
            } else {
                keel::mem_zero(resp.raw_bytes.data(), total_bytes);
            }
        } else if (const void* raw = val->rawData()) {
            const keel::u8* src_bytes = static_cast<const keel::u8*>(raw);
            keel::u8* dst_bytes = resp.raw_bytes.data();
            if (row_stride == 1u) {
                for (keel::usize c = 0u; c < tc; ++c) {
                    const keel::usize src_elem_off = base_off + (c0 + c) * col_stride + r0;
                    keel::mem_copy(
                        dst_bytes + (c * tr) * elem_bytes,
                        src_bytes + src_elem_off * elem_bytes,
                        tr * elem_bytes
                    );
                }
            } else {
                for (keel::usize c = 0u; c < tc; ++c) {
                    const keel::usize col_off = base_off + (c0 + c) * col_stride + r0 * row_stride;
                    for (keel::usize r = 0u; r < tr; ++r) {
                        const keel::usize src_elem_off = col_off + r * row_stride;
                        keel::mem_copy(
                            dst_bytes + (c * tr + r) * elem_bytes,
                            src_bytes + src_elem_off * elem_bytes,
                            elem_bytes
                        );
                    }
                }
            }
        } else {
            keel::mem_zero(resp.raw_bytes.data(), total_bytes);
        }
    } else {
        const keel::Array<keel::String> struct_fields = val->isStruct()
            ? val->fieldNamesInOrder()
            : keel::Array<keel::String>{};
        resp.string_cells.reserve(tr * tc);
        for (keel::usize c = 0u; c < tc; ++c) {
            const keel::usize col_off = base_off + (c0 + c) * col_stride + r0 * row_stride;
            for (keel::usize r = 0u; r < tr; ++r) {
                const keel::usize idx = col_off + r * row_stride;
                if (val->isString()) {
                    resp.string_cells.push_back(
                        val->stringIsMissing(idx) ? keel::String::from("<missing>") : val->stringElem(idx)
                    );
                } else if (val->isCell()) {
                    resp.string_cells.push_back(buildValuePreview(val->cellAt(idx)));
                } else if (val->isStruct()) {
                    resp.string_cells.push_back(formatStructElemSummary(*val, idx, struct_fields.as_ref()));
                } else {
                    resp.string_cells.push_back(buildValuePreview(*val));
                }
            }
        }
    }

    auto f = encode_var_tile_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleInspectPath(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_inspect_path_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed InspectPathReq", channel);
        return;
    }
    const InspectPathRequest& ireq = dec.value();
    keel::Array<Value> owners;
    keel::String err;
    const Value* val = resolveValuePath(engine, debug_snap, ireq.root_name.as_ref(), ireq.path.as_ref(), owners, err);
    if (!val) {
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    InspectPathResponse resp;
    const keel::StringRef self_name = ireq.path.empty()
        ? ireq.root_name.as_ref()
        : ireq.path.back().field_name.as_ref();
    resp.self_meta = buildVarEntry(self_name, *val, VarStatsScope::None);

    const Dims& d = val->dims();
    if (val->isStruct()) {
        const keel::Array<keel::String> order = val->fieldNamesInOrder();
        resp.fields.reserve(order.size());
        for (keel::usize f = 0u; f < order.size(); ++f) {
            resp.fields.push_back(order[f].clone());
        }
        const bool is_arr = val->isStructArray();
        const keel::usize n_elems = val->numel();
        if (!is_arr && n_elems == 1u) {
            resp.node_kind = InspectNodeKind::StructScalar;
            const auto& fmap = val->structFields();
            resp.children.reserve(order.size());
            const bool allow_struct_stats =
                (ireq.stats_target != InspectStatsTarget::None) &&
                (ireq.stats_scope != VarStatsScope::None);
            keel::usize stats_budget = kInspectChildrenStatsBudget;
            for (keel::usize f = 0u; f < order.size(); ++f) {
                if (const Value* fv = fmap.get(order[f].as_ref())) {
                    const keel::usize n = fv->numel();
                    const bool want_stats =
                        allow_struct_stats && (n > 0u && n <= kInlineStatsMaxNumel && n <= stats_budget);
                    if (want_stats) {
                        stats_budget -= n;
                    }
                    resp.children.push_back(buildVarEntry(
                        order[f].as_ref(),
                        *fv,
                        want_stats ? ireq.stats_scope : VarStatsScope::None
                    ));
                } else {
                    WorkspaceVarEntry empty_entry;
                    empty_entry.name = order[f].clone();
                    empty_entry.can_drill = false;
                    resp.children.push_back(keel::move(empty_entry));
                }
            }
        } else {
            resp.node_kind = InspectNodeKind::StructArray;
            const keel::usize n_fields = order.size();
            const keel::usize max_elems = (n_fields > 0u) ? (kMaxInspectStructArrayCells / n_fields) : n_elems;
            const keel::usize emit_elems = keel::min(n_elems, max_elems);
            resp.truncated = emit_elems < n_elems;
            resp.children.reserve(emit_elems * n_fields);
            for (keel::usize e = 0u; e < emit_elems; ++e) {
                const auto& fmap = is_arr ? val->structArrayElem(e) : val->structFields();
                for (keel::usize f = 0u; f < n_fields; ++f) {
                    if (const Value* fv = fmap.get(order[f].as_ref())) {
                        resp.children.push_back(buildVarEntry(order[f].as_ref(), *fv, VarStatsScope::None));
                    } else {
                        WorkspaceVarEntry empty_entry;
                        empty_entry.name = order[f].clone();
                        empty_entry.can_drill = false;
                        resp.children.push_back(keel::move(empty_entry));
                    }
                }
            }
        }
    } else if (val->isCell()) {
        resp.node_kind = InspectNodeKind::CellArray;
        const keel::usize rows = d.rows();
        const keel::usize cols = d.cols();
        const keel::usize rc = rows * cols;
        const keel::usize total_pages = (rc > 0u) ? keel::max<keel::usize>(1u, val->numel() / rc) : 1u;
        const keel::u64 page = (ireq.page < keel::as<keel::u64>(total_pages))
            ? ireq.page
            : keel::as<keel::u64>(total_pages - 1u);
        resp.page = page;
        resp.total_pages = keel::as<keel::u64>(total_pages);

        const keel::usize page_off = keel::as<keel::usize>(page) * rc;
        const keel::usize avail = (page_off < val->numel()) ? keel::min(rc, val->numel() - page_off) : 0u;
        const keel::usize emit = keel::min(avail, kMaxInspectCellArrayCells);
        resp.truncated = emit < avail;
        resp.children.reserve(emit);
        const bool allow_cell_stats =
            (ireq.stats_target == InspectStatsTarget::StructAndCell) &&
            (ireq.stats_scope != VarStatsScope::None);
        keel::usize stats_budget = kInspectChildrenStatsBudget;
        for (keel::usize i = 0u; i < emit; ++i) {
            const keel::usize r = (rows > 0u) ? (i % rows) : 0u;
            const keel::usize c = (rows > 0u) ? (i / rows) : 0u;
            const keel::String lbl = keel::format("{{{},{}}}", r + 1u, c + 1u);
            const Value& elem = val->cellAt(page_off + i);
            const keel::usize n = elem.numel();
            const bool want_stats =
                allow_cell_stats && (n > 0u && n <= kInlineStatsMaxNumel && n <= stats_budget);
            if (want_stats) {
                stats_budget -= n;
            }
            resp.children.push_back(buildVarEntry(
                lbl.as_ref(),
                elem,
                want_stats ? ireq.stats_scope : VarStatsScope::None
            ));
        }
    } else {
        resp.node_kind = InspectNodeKind::MatrixOrScalar;
    }

    auto f = encode_inspect_path_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleComplete(
    Engine& engine,
    const DebugSession::Snapshot* debug_snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_complete_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed CompleteReq", channel);
        return;
    }
    const keel::StringRef prefix = dec.value().prefix.as_ref();
    keel::Array<keel::String> candidates;

    auto pushUnique = [&](keel::StringRef s) {
        if (!prefix.empty() && !s.starts_with(prefix)) return;
        for (keel::usize i = 0u; i < candidates.size(); ++i) {
            if (candidates[i] == s) return;
        }
        candidates.push_back(keel::String::from(s));
    };

    if (debug_snap) {
        for (keel::usize i = 0u; i < debug_snap->variables.size(); ++i) {
            pushUnique(debug_snap->variables[i].name.as_ref());
        }
    }

    const keel::Array<keel::String> vars = collectWorkspaceNames(engine);
    for (keel::usize i = 0u; i < vars.size(); ++i) {
        pushUnique(vars[i].as_ref());
    }
    for (const auto& entry : engine.shortNameIndex()) {
        pushUnique(entry.key.as_ref());
    }

    keel::sort(candidates.begin(), candidates.end());
    if (candidates.size() > 64u) {
        candidates.resize(64u);
    }

    CompleteResponse resp;
    resp.matches = keel::move(candidates);
    auto f = encode_complete_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleCheckSyntax(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    auto dec = decode_check_syntax_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed CheckSyntaxReq", channel);
        return;
    }

    CheckSyntaxResponse resp;
    try {
        Lexer lx(dec.value().code.as_ref());
        auto tokens = lx.tokenize();
        Parser ps(keel::move(tokens));
        keel::discard(ps.parse());
    } catch (const Error& e) {
        WireDiagnostic d;
        d.line = (e.line() > 0) ? keel::as<keel::u32>(e.line()) : 1u;
        d.col = (e.col() > 0) ? keel::as<keel::u32>(e.col() - 1) : 0u;
        d.end_col = d.col + 1u;
        d.severity = WireDiagSeverity::Error;
        d.code = keel::String::from(e.identifier().as_ref());
        d.message = keel::String::from(e.message());
        resp.diagnostics.push_back(keel::move(d));
    } catch (const std::exception& e) {
        WireDiagnostic d;
        d.line = 1u;
        d.severity = WireDiagSeverity::Error;
        d.message = keel::String::from(e.what());
        resp.diagnostics.push_back(keel::move(d));
    } catch (...) {
        WireDiagnostic d;
        d.line = 1u;
        d.severity = WireDiagSeverity::Error;
        d.message = keel::String::from("Syntax error");
        resp.diagnostics.push_back(keel::move(d));
    }

    auto f = encode_check_syntax_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

[[nodiscard]] DebugAction toEngineDebugAction(WireDebugAction a) noexcept {
    switch (a) {
    case WireDebugAction::Continue: return DebugAction::Continue;
    case WireDebugAction::StepOver: return DebugAction::StepOver;
    case WireDebugAction::StepInto: return DebugAction::StepInto;
    case WireDebugAction::StepOut:  return DebugAction::StepOut;
    case WireDebugAction::Stop:     return DebugAction::Stop;
    }
    return DebugAction::Continue;
}

} // namespace

struct IdeSession::ClientPeer {
    keel::u64 id = 0u;
    keel::ipc::IpcChannel channel{};
    keel::Thread rx_thread{};
    bool thread_started = false;
    keel::Atomic<bool> done{false};
};

struct IdeSession::MultiClientHub {
    struct QueuedRequest {
        keel::ipc::Frame frame{};
        keel::Arc<ClientPeer> peer{}; // nullptr = primary channel
        bool cancelled = false;
    };

    keel::ipc::IpcChannel* primary = nullptr;
    keel::Mutex queue_mutex{};
    keel::CondVar queue_cv{};
    keel::Ring<QueuedRequest> queue{};
    bool stopping = false;

    keel::Mutex clients_mutex{};
    keel::Array<keel::Arc<ClientPeer>> peers{};
    keel::u64 next_peer_id = 1u;

    keel::ipc::IpcListener listener{};
    keel::String endpoint{};
    keel::Thread accept_thread{};
    bool accept_started = false;

    void reapDonePeers() {
        keel::Array<keel::Arc<ClientPeer>> dead;
        {
            keel::LockGuard<keel::Mutex> lock(clients_mutex);
            keel::usize i = 0u;
            while (i < peers.size()) {
                if (peers[i]->done.load(keel::MemoryOrder::Acquire)) {
                    dead.push_back(keel::move(peers[i]));
                    peers.swap_remove(i);
                } else {
                    ++i;
                }
            }
        }
        for (keel::usize i = 0u; i < dead.size(); ++i) {
            dead[i]->channel.close();
            if (dead[i]->thread_started) {
                dead[i]->rx_thread.join();
                dead[i]->thread_started = false;
            }
        }
    }
};

IdeSession::IdeSession()
    : debugSession_(engine_)
    , lastSceneGen_(0u)
{
    GraphicsLibrary::install(engine_);
    lastSceneGen_ = currentSceneGeneration(engine_);
}

IdeSession::~IdeSession() {
    stopDebugIfActive();
}

void IdeSession::stopDebugIfActive() {
    if (debugSession_.isActive()) {
        debugSession_.stop();
    }
    pausedSnap_ = {};
    if (debugOriginPushed_) {
        engine_.popScriptOrigin();
        debugOriginPushed_ = false;
    }
    debugScriptDir_.clear();
    debugScriptFile_.clear();
}

void IdeSession::broadcastFrame(const keel::ipc::Frame& frame, keel::ipc::IpcChannel* exclude) {
    if (!activeHub_) {
        return;
    }
    if (activeHub_->primary && activeHub_->primary != exclude && activeHub_->primary->is_open()) {
        keel::discard(activeHub_->primary->send(frame));
    }
    keel::Array<keel::Arc<ClientPeer>> targets;
    {
        keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
        targets.reserve(activeHub_->peers.size());
        for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
            if (!activeHub_->peers[i]->done.load(keel::MemoryOrder::Acquire)) {
                targets.push_back(activeHub_->peers[i]);
            }
        }
    }
    for (keel::usize i = 0u; i < targets.size(); ++i) {
        keel::ipc::IpcChannel* ch = &targets[i]->channel;
        if (ch != exclude && ch->is_open()) {
            keel::discard(ch->send(frame));
        }
    }
}

void IdeSession::pushWorkspaceSnap(
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel,
    bool broadcast_others,
    keel::Optional<VarStatsScope> scope_override
) {
    const VarStatsScope stats_scope = scope_override.value_or(workspaceStatsScope_);
    WorkspaceSnapResponse snap;
    auto safeBuildVarEntry = [](keel::StringRef name, const Value& val, VarStatsScope scope) -> WorkspaceVarEntry {
        try {
            return buildVarEntry(name, val, scope);
        } catch (...) {
            WorkspaceVarEntry fallback;
            fallback.name = keel::String::from(name);
            fallback.class_name = keel::String::from("unknown");
            fallback.preview = keel::String::from("<unavailable>");
            fallback.can_drill = false;
            return fallback;
        }
    };

    if (debugSession_.isActive()) {
        pausedSnap_ = debugSession_.snapshot();
        snap.variables.reserve(pausedSnap_.variables.size());
        for (keel::usize i = 0u; i < pausedSnap_.variables.size(); ++i) {
            const DebugSession::Variable& dv = pausedSnap_.variables[i];
            if (dv.value && !dv.value->isDeleted() && !dv.value->isUnset()) {
                snap.variables.push_back(safeBuildVarEntry(dv.name.as_ref(), *dv.value, stats_scope));
            }
        }
    } else {
        pausedSnap_ = {};
        const keel::Array<keel::String> names = collectWorkspaceNames(engine_);
        snap.variables.reserve(names.size());
        for (keel::usize i = 0u; i < names.size(); ++i) {
            if (const Value* v = engine_.getVariable(names[i].as_ref())) {
                if (!v->isDeleted() && !v->isUnset()) {
                    snap.variables.push_back(safeBuildVarEntry(names[i].as_ref(), *v, stats_scope));
                }
            }
        }
    }

    if (req_id == 0u) {
        auto f = encode_workspace_snap(0u, snap);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_workspace_snap(req_id, snap);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
    if (broadcast_others && activeHub_) {
        auto bf = encode_workspace_snap(0u, snap);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
        }
    }
}

void IdeSession::pushFigureList(
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel,
    bool broadcast_others
) {
    const FigureListResponse list = buildFigureListResponse(engine_);
    lastSceneGen_ = list.scene_generation;

    if (req_id == 0u) {
        auto f = encode_figure_list_resp(0u, list);
        if (f.is_ok()) {
            if (activeHub_) {
                broadcastFrame(f.value(), nullptr);
            } else {
                keel::discard(channel.send(f.value()));
            }
        }
        return;
    }

    auto f = encode_figure_list_resp(req_id, list);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
    if (broadcast_others && activeHub_) {
        auto bf = encode_figure_list_resp(0u, list);
        if (bf.is_ok()) {
            broadcastFrame(bf.value(), &channel);
        }
    }
}

void IdeSession::pushFigureListIfChanged(keel::ipc::IpcChannel& channel) {
    const keel::u64 cur_gen = currentSceneGeneration(engine_);
    if (cur_gen != lastSceneGen_) {
        pushFigureList(0u, channel);
    }
}

void IdeSession::handleOpenClientEndpoint(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    ClientEndpointResponse resp;
    if (!activeHub_) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Multi-client IPC hub is only available during runBlocking");
        auto f = encode_client_endpoint_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    MultiClientHub* hub = activeHub_;
    if (hub->endpoint.empty()) {
        const keel::String ep = keel::ipc::make_unique_endpoint("nk-ide-ext");
        keel::ipc::ChannelOptions opts{};
        opts.magic = kIdeMagic;
        auto ln_res = keel::ipc::IpcListener::bind(ep.as_ref(), opts);
        if (ln_res.is_err()) {
            resp.ok = false;
            resp.error_msg = keel::String::from(keel::error_message(ln_res.error()));
            auto f = encode_client_endpoint_resp(req.request_id, resp);
            if (f.is_ok()) keel::discard(channel.send(f.value()));
            return;
        }
        hub->listener = keel::move(ln_res.value());
        hub->endpoint = ep.clone();

        auto accept_res = keel::Thread::spawn([hub]() {
            for (;;) {
                auto conn = hub->listener.accept();
                if (conn.is_err()) {
                    break;
                }
                keel::Arc<ClientPeer> peer = keel::make_arc<ClientPeer>();
                {
                    keel::LockGuard<keel::Mutex> lock(hub->clients_mutex);
                    peer->id = hub->next_peer_id++;
                }
                peer->channel = keel::move(conn.value());

                keel::Arc<ClientPeer> peer_ref = peer;
                auto rx_res = keel::Thread::spawn([hub, peer_ref]() {
                    for (;;) {
                        auto rx = peer_ref->channel.recv();
                        if (rx.is_err()) {
                            break;
                        }
                        keel::ipc::Frame frame = keel::move(rx.value());
                        const IdeMsgType mt = static_cast<IdeMsgType>(frame.msg_type);
                        if (mt == IdeMsgType::PingReq) {
                            keel::discard(peer_ref->channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                            continue;
                        }
                        if (mt == IdeMsgType::ShutdownReq) {
                            // Secondary client disconnect never terminates the engine session.
                            keel::discard(peer_ref->channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                            break;
                        }
                        if (mt == IdeMsgType::CancelReq) {
                            keel::discard(peer_ref->channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                            continue;
                        }
                        keel::LockGuard<keel::Mutex> lock(hub->queue_mutex);
                        if (hub->stopping) {
                            break;
                        }
                        hub->queue.push_back(MultiClientHub::QueuedRequest{keel::move(frame), peer_ref, false});
                        hub->queue_cv.notify_one();
                    }
                    peer_ref->done.store(true, keel::MemoryOrder::Release);
                }, "numkit-ide-peer-rx");

                if (rx_res.is_ok()) {
                    peer->rx_thread = keel::move(rx_res.value());
                    peer->thread_started = true;
                    keel::LockGuard<keel::Mutex> lock(hub->clients_mutex);
                    hub->peers.push_back(keel::move(peer));
                } else {
                    peer->channel.close();
                }
            }
        }, "numkit-ide-accept");

        if (accept_res.is_ok()) {
            hub->accept_thread = keel::move(accept_res.value());
            hub->accept_started = true;
        } else {
            hub->listener.close();
            hub->endpoint.clear();
            resp.ok = false;
            resp.error_msg = keel::String::from("Failed to spawn multi-client accept thread");
            auto f = encode_client_endpoint_resp(req.request_id, resp);
            if (f.is_ok()) keel::discard(channel.send(f.value()));
            return;
        }
    }

    resp.ok = true;
    resp.endpoint = hub->endpoint.clone();
    auto f = encode_client_endpoint_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void IdeSession::finishDebugTransition(
    keel::u32 req_id,
    ExecStatus status,
    bool emit_resp,
    keel::ipc::IpcChannel& channel
) {
    const keel::String dbg_out = debugSession_.takeOutput();
    if (!dbg_out.empty()) {
        StdoutChunkEvent evt;
        evt.eval_request_id = 0u;
        evt.text = dbg_out.clone();
        auto sf = encode_stdout_chunk(evt);
        if (sf.is_ok()) {
            keel::discard(channel.send(sf.value()));
        }
    }

    DebugStateResponse resp;
    if (status == ExecStatus::Paused && debugSession_.isActive()) {
        pausedSnap_ = debugSession_.snapshot();
        resp.paused = true;
        resp.at_error_pause = debugSession_.atErrorPause();
        resp.line = pausedSnap_.line;
        resp.col = pausedSnap_.col;
        resp.selected_depth = keel::as<keel::u32>(debugSession_.selectedFrame());
        resp.function_name = pausedSnap_.functionName.empty()
            ? keel::String::from("<script>")
            : pausedSnap_.functionName.clone();
        resp.script_file = debugScriptFile_.clone();

        const keel::usize n_frames = pausedSnap_.callStack.size();
        resp.frames.reserve(n_frames);
        for (keel::usize i = 0u; i < n_frames; ++i) {
            const StackFrame& sf = pausedSnap_.callStack[n_frames - 1u - i];
            WireStackFrame wf;
            wf.file = sf.file.clone();
            wf.function_name = sf.functionName.empty()
                ? keel::String::from("<script>")
                : sf.functionName.clone();
            wf.line = sf.line;
            wf.col = sf.col;
            resp.frames.push_back(keel::move(wf));
        }

        const keel::Array<DebugSession::WatchResult> watch_vals = debugSession_.evalWatches();
        resp.watches.reserve(watch_vals.size());
        for (keel::usize i = 0u; i < watch_vals.size(); ++i) {
            WireWatchEntry we;
            we.expr = watch_vals[i].expr.clone();
            we.value = watch_vals[i].result.clone();
            resp.watches.push_back(keel::move(we));
        }

        if (resp.at_error_pause) {
            resp.error_msg = debugSession_.errorPauseMessage();
            resp.error_line = keel::as<keel::i32>(resp.line);
        }
    } else {
        pausedSnap_ = {};
        resp.paused = false;
        resp.script_file = debugScriptFile_.clone();
        resp.error_line = debugSession_.errorLine();
        resp.error_msg = debugSession_.errorMessage().clone();
        if (debugOriginPushed_) {
            engine_.popScriptOrigin();
            debugOriginPushed_ = false;
        }
    }

    pushWorkspaceSnap(0u, channel);
    pushFigureListIfChanged(channel);

    if (emit_resp) {
        auto rf = encode_debug_state_resp(req_id, resp);
        if (rf.is_ok()) {
            keel::discard(channel.send(rf.value()));
        }
    }
}

void IdeSession::handleDebugStart(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    auto dec = decode_debug_start_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed DebugStartReq", channel);
        return;
    }
    const DebugStartRequest& dreq = dec.value();

    stopDebugIfActive();
    debugScriptDir_ = dreq.script_dir.clone();
    debugScriptFile_ = dreq.script_file.clone();
    if (!debugScriptDir_.empty() || !debugScriptFile_.empty()) {
        engine_.pushScriptOrigin("native", debugScriptDir_.as_ref(), debugScriptFile_.as_ref());
        debugOriginPushed_ = true;
    }

    debugSession_.clearWatches();
    for (keel::usize i = 0u; i < dreq.watches.size(); ++i) {
        debugSession_.addWatch(dreq.watches[i].as_ref());
    }

    if (dreq.step_first_line) {
        debugSession_.setStopOnError(false);
        debugSession_.setBreakpoints(keel::ArrayRef<keel::u16>{});
    } else {
        debugSession_.setStopOnError(dreq.stop_on_error);
        debugSession_.setBreakpoints(dreq.breakpoints.as_ref());
    }

    engine_.clearCancel();
    evalRunning_.store(true, keel::MemoryOrder::Release);
    const ExecStatus st = debugSession_.start(dreq.code.as_ref());
    evalRunning_.store(false, keel::MemoryOrder::Release);
    engine_.clearCancel();

    if (dreq.step_first_line && debugSession_.isActive()) {
        debugSession_.setStopOnError(dreq.stop_on_error);
        debugSession_.setBreakpoints(dreq.breakpoints.as_ref());
    }

    finishDebugTransition(req.request_id, st, true, channel);
}

void IdeSession::handleDebugStep(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    auto dec = decode_debug_step_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed DebugStepReq", channel);
        return;
    }
    const DebugStepRequest& sreq = dec.value();

    if (!debugSession_.isActive()) {
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel);
        return;
    }

    debugSession_.setStopOnError(sreq.stop_on_error);
    debugSession_.setBreakpoints(sreq.breakpoints.as_ref());
    debugSession_.clearWatches();
    for (keel::usize i = 0u; i < sreq.watches.size(); ++i) {
        debugSession_.addWatch(sreq.watches[i].as_ref());
    }

    if (sreq.action == WireDebugAction::Stop) {
        debugSession_.stop();
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel);
        return;
    }

    engine_.clearCancel();
    evalRunning_.store(true, keel::MemoryOrder::Release);
    const ExecStatus st = debugSession_.resume(toEngineDebugAction(sreq.action));
    evalRunning_.store(false, keel::MemoryOrder::Release);
    engine_.clearCancel();

    finishDebugTransition(req.request_id, st, true, channel);
}

void IdeSession::handleDebugSelectFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    auto dec = decode_debug_select_frame_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed DebugSelectFrameReq", channel);
        return;
    }
    if (!debugSession_.isActive()) {
        finishDebugTransition(req.request_id, ExecStatus::Completed, true, channel);
        return;
    }

    const keel::usize target = keel::as<keel::usize>(dec.value().depth);
    while (debugSession_.selectedFrame() < target) {
        if (!debugSession_.frameUp()) break;
    }
    while (debugSession_.selectedFrame() > target) {
        if (!debugSession_.frameDown()) break;
    }

    finishDebugTransition(req.request_id, ExecStatus::Paused, true, channel);
}

void IdeSession::handleEval(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel, bool preCancelled) {
    auto dec = decode_eval_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed EvalReq", channel);
        return;
    }
    const EvalRequest& ereq = dec.value();

    EvalResponse resp;
    if (preCancelled) {
        resp.ok = false;
        resp.cancelled = true;
        resp.error_msg = keel::String::from("Execution cancelled");
        auto f = encode_eval_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    if (debugSession_.isActive() && !ereq.silent) {
        const keel::String dbg_out = debugSession_.eval(ereq.code.as_ref());
        if (!dbg_out.empty()) {
            StdoutChunkEvent evt;
            evt.eval_request_id = req.request_id;
            evt.text = dbg_out.clone();
            if (evt.text.back() != '\n') {
                evt.text.append("\n");
            }
            auto sf = encode_stdout_chunk(evt);
            if (sf.is_ok()) keel::discard(channel.send(sf.value()));
        }
        resp.ok = !dbg_out.as_ref().starts_with("Error:");
        if (!resp.ok) {
            resp.error_msg = dbg_out.clone();
        }
        if (ereq.emit_workspace_snap) {
            finishDebugTransition(0u, ExecStatus::Paused, true, channel);
        }
        auto rf = encode_eval_resp(req.request_id, resp);
        if (rf.is_ok()) keel::discard(channel.send(rf.value()));
        return;
    }

    const keel::String prev_cwd = engine_.cwd().clone();

    Engine::OutputFunc prev_out = engine_.swapOutputFunc(
        [&](keel::StringRef text) {
            if (ereq.silent) return;
            StdoutChunkEvent evt;
            evt.eval_request_id = req.request_id;
            if (text == "__CLEAR__\n" || text == "__CLEAR__") {
                evt.clear_screen = true;
            } else {
                evt.text = keel::String::from(text);
            }
            auto f = encode_stdout_chunk(evt);
            if (f.is_ok()) {
                keel::discard(channel.send(f.value()));
            }
        }
    );

    const bool has_origin = !ereq.script_dir.empty() || !ereq.script_file.empty();
    if (has_origin) {
        engine_.pushScriptOrigin("native", ereq.script_dir.as_ref(), ereq.script_file.as_ref());
    }

    engine_.clearCancel();
    evalRunning_.store(true, keel::MemoryOrder::Release);
    const Engine::EvalResult r = engine_.evalSafe(ereq.code.as_ref());
    evalRunning_.store(false, keel::MemoryOrder::Release);

    if (has_origin) {
        engine_.popScriptOrigin();
    }
    engine_.setOutputFunc(keel::move(prev_out));

    const bool was_cancelled = engine_.isCancelRequested();
    engine_.clearCancel();

    resp.ok = r.ok;
    resp.cancelled = (!r.ok && was_cancelled);
    resp.error_line = r.errorLine;
    resp.error_col = r.errorCol;
    resp.error_id = r.errorId.clone();
    resp.error_msg = r.errorMessage.clone();
    resp.error_file = r.errorFile.clone();
    resp.error_context = r.errorContext.clone();
    resp.error_stack.reserve(r.errorStack.size());
    for (keel::usize i = 0u; i < r.errorStack.size(); ++i) {
        WireStackFrame wf;
        wf.file = r.errorStack[i].file.clone();
        wf.function_name = r.errorStack[i].name.clone();
        wf.line = (r.errorStack[i].line > 0) ? keel::as<keel::u32>(r.errorStack[i].line) : 0u;
        const keel::i32 raw_col = (r.errorStack[i].col > 0)
            ? r.errorStack[i].col
            : ((i == 0u) ? r.errorCol : 0);
        wf.col = (raw_col > 0) ? keel::as<keel::u32>(raw_col) : 0u;
        resp.error_stack.push_back(keel::move(wf));
    }

    try {
        if (ereq.emit_workspace_snap) {
            pushWorkspaceSnap(0u, channel);
        }
        pushFigureListIfChanged(channel);
        if (engine_.cwd() != prev_cwd) {
            CwdResponse cwdr;
            cwdr.ok = true;
            cwdr.path = engine_.cwd().clone();
            auto cf = encode_cwd_resp(0u, cwdr);
            if (cf.is_ok()) keel::discard(channel.send(cf.value()));
        }
    } catch (...) {
        // Never allow post-eval notification failure to skip EvalResp and wedge the IDE client.
    }

    auto rf = encode_eval_resp(req.request_id, resp);
    if (rf.is_ok()) {
        keel::discard(channel.send(rf.value()));
    }
}

bool IdeSession::processFrame(const keel::ipc::Frame& req, keel::ipc::IpcChannel& channel) {
    const IdeMsgType mt = static_cast<IdeMsgType>(req.msg_type);
    switch (mt) {
    case IdeMsgType::PingReq: {
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return true;
    }
    case IdeMsgType::CancelReq: {
        engine_.requestCancel();
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return true;
    }
    case IdeMsgType::ShutdownReq: {
        engine_.requestCancel();
        keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), req.request_id));
        return false;
    }
    case IdeMsgType::EvalReq: {
        handleEval(req, channel, false);
        return true;
    }
    case IdeMsgType::ResetWorkspaceReq: {
        stopDebugIfActive();
        keel::discard(engine_.evalSafe("clear all"));
        pushWorkspaceSnap(req.request_id, channel, true);
        pushFigureListIfChanged(channel);
        return true;
    }
    case IdeMsgType::GetWorkspaceReq: {
        VarStatsScope req_scope = workspaceStatsScope_;
        if (decode_get_workspace_req(req.bytes(), req_scope)) {
            bool is_secondary_peer = false;
            if (activeHub_) {
                keel::LockGuard<keel::Mutex> lock(activeHub_->clients_mutex);
                for (keel::usize i = 0u; i < activeHub_->peers.size(); ++i) {
                    if (&activeHub_->peers[i]->channel == &channel) {
                        is_secondary_peer = true;
                        break;
                    }
                }
            }
            if (!is_secondary_peer) {
                workspaceStatsScope_ = req_scope;
            }
            pushWorkspaceSnap(req.request_id, channel, false, req_scope);
        } else {
            pushWorkspaceSnap(req.request_id, channel);
        }
        return true;
    }
    case IdeMsgType::GetVarShapeReq: {
        handleGetVarShape(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::GetVarStatsReq: {
        handleGetVarStats(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::GetVarTileReq: {
        handleGetVarTile(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::InspectPathReq: {
        handleInspectPath(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::MutateVarReq: {
        auto dec = decode_mutate_var_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed MutateVarReq", channel);
            return true;
        }
        const MutateVarRequest& mreq = dec.value();
        MutateVarResponse resp;

        if (mreq.kind == MutateKind::DeleteVar) {
            if (!engine_.removeVariable(mreq.root_name.as_ref())) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", mreq.root_name);
            }
        } else if (mreq.kind == MutateKind::RenameVar || mreq.kind == MutateKind::DuplicateVar) {
            const Value* src = engine_.getVariable(mreq.root_name.as_ref());
            if (!src || src->isDeleted() || src->isUnset()) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", mreq.root_name);
            } else if (!isValidIdentifier(mreq.new_name.as_ref())) {
                resp.ok = false;
                resp.error_msg = keel::String::from("Invalid variable identifier");
            } else if (mreq.root_name != mreq.new_name) {
                Value copy = *src;
                engine_.setVariable(mreq.new_name.as_ref(), keel::move(copy));
                if (mreq.kind == MutateKind::RenameVar) {
                    keel::discard(engine_.removeVariable(mreq.root_name.as_ref()));
                }
            }
        } else if (mreq.kind == MutateKind::SetCellExpr) {
            keel::Array<Value> owners;
            keel::String err;
            const DebugSession::Snapshot* snap_ptr = debugSession_.isActive() ? &pausedSnap_ : nullptr;
            const Value* leaf = resolveValuePath(engine_, snap_ptr, mreq.root_name.as_ref(), mreq.path.as_ref(), owners, err);
            if (!leaf) {
                resp.ok = false;
                resp.error_msg = keel::move(err);
            } else {
                const keel::String stmt = buildAssignStatement(mreq, *leaf, err);
                if (stmt.empty()) {
                    resp.ok = false;
                    resp.error_msg = keel::move(err);
                } else if (debugSession_.isActive()) {
                    const keel::String dbg_out = debugSession_.eval(stmt.as_ref());
                    if (dbg_out.as_ref().starts_with("Error:")) {
                        resp.ok = false;
                        resp.error_msg = dbg_out.clone();
                    }
                } else {
                    Engine::OutputFunc prev_out = engine_.swapOutputFunc([](keel::StringRef) {});
                    const Engine::EvalResult er = engine_.evalSafe(stmt.as_ref());
                    engine_.setOutputFunc(keel::move(prev_out));
                    if (!er.ok) {
                        resp.ok = false;
                        resp.error_msg = er.errorMessage.clone();
                    }
                }
            }
        } else {
            const Value* root = engine_.getVariable(mreq.root_name.as_ref());
            if (!root || root->isDeleted() || root->isUnset()) {
                resp.ok = false;
                resp.error_msg = keel::format("Variable '{}' not found", mreq.root_name);
            } else {
                Value root_copy = *root;
                keel::String err;
                if (!mutateStructAtPath(root_copy, mreq.path.as_ref(), 0u, mreq, err)) {
                    resp.ok = false;
                    resp.error_msg = keel::move(err);
                } else {
                    engine_.setVariable(mreq.root_name.as_ref(), keel::move(root_copy));
                }
            }
        }

        if (resp.ok) {
            pushWorkspaceSnap(0u, channel);
        }
        auto f = encode_mutate_var_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::GetCwdReq: {
        CwdResponse resp;
        resp.ok = true;
        resp.path = engine_.cwd().clone();
        auto f = encode_cwd_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return true;
    }
    case IdeMsgType::SetCwdReq: {
        auto dec = decode_set_cwd_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed SetCwdReq", channel);
            return true;
        }
        CwdResponse resp;
        try {
            engine_.setCwd(dec.value().path.as_ref());
            resp.ok = true;
            resp.path = engine_.cwd().clone();
        } catch (const std::exception& e) {
            resp.ok = false;
            resp.error_msg = keel::String::from(e.what());
        } catch (...) {
            resp.ok = false;
            resp.error_msg = keel::String::from("Failed to set working directory");
        }
        auto f = encode_cwd_resp(req.request_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return true;
    }
    case IdeMsgType::CompleteReq: {
        handleComplete(engine_, debugSession_.isActive() ? &pausedSnap_ : nullptr, req, channel);
        return true;
    }
    case IdeMsgType::CheckSyntaxReq: {
        handleCheckSyntax(req, channel);
        return true;
    }
    case IdeMsgType::DebugStartReq: {
        handleDebugStart(req, channel);
        return true;
    }
    case IdeMsgType::DebugStepReq: {
        handleDebugStep(req, channel);
        return true;
    }
    case IdeMsgType::DebugSelectFrameReq: {
        handleDebugSelectFrame(req, channel);
        return true;
    }
    case IdeMsgType::OpenClientEndpointReq: {
        handleOpenClientEndpoint(req, channel);
        return true;
    }
    case IdeMsgType::GetFigureListReq: {
        pushFigureList(req.request_id, channel);
        return true;
    }
    case IdeMsgType::QueryFigureViewReq: {
        auto dec = decode_figure_view_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed QueryFigureViewReq", channel);
            return true;
        }
        const FigureViewResponse resp = buildFigureViewResponse(engine_, dec.value());
        auto f = encode_figure_view_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureHitTestReq: {
        auto dec = decode_figure_hit_test_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureHitTestReq", channel);
            return true;
        }
        const FigureHitTestResponse resp = handleFigureHitTest(engine_, dec.value());
        auto f = encode_figure_hit_test_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureInteractReq: {
        auto dec = decode_figure_interact_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureInteractReq", channel);
            return true;
        }
        const FigureInteractResponse resp = handleFigureInteract(engine_, dec.value());
        pushFigureListIfChanged(channel);
        auto f = encode_figure_interact_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    case IdeMsgType::FigureExportReq: {
        auto dec = decode_figure_export_req(req.bytes());
        if (dec.is_err()) {
            sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed FigureExportReq", channel);
            return true;
        }
        const FigureExportResponse resp = handleFigureExport(engine_, dec.value());
        auto f = encode_figure_export_resp(req.request_id, resp);
        if (f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return true;
    }
    default:
        sendError(req.request_id, keel::as<keel::i32>(keel::ErrorCode::InvalidData), "Unknown IDE message type", channel);
        return true;
    }
}

keel::i32 IdeSession::runBlocking(keel::ipc::IpcChannel& channel) {
    MultiClientHub hub;
    hub.primary = &channel;
    activeHub_ = &hub;

    auto reader_res = keel::Thread::spawn([&]() {
        for (;;) {
            auto rx = channel.recv();
            if (rx.is_err()) {
                engine_.requestCancel();
                keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
                hub.stopping = true;
                hub.queue_cv.notify_all();
                break;
            }
            keel::ipc::Frame frame = keel::move(rx.value());
            const IdeMsgType mt = static_cast<IdeMsgType>(frame.msg_type);
            if (mt == IdeMsgType::PingReq) {
                keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                continue;
            }
            if (mt == IdeMsgType::CancelReq) {
                keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
                if (evalRunning_.load(keel::MemoryOrder::Acquire)) {
                    engine_.requestCancel();
                }
                for (keel::usize i = 0u; i < hub.queue.size(); ++i) {
                    if (hub.queue[i].peer == nullptr &&
                        static_cast<IdeMsgType>(hub.queue[i].frame.msg_type) == IdeMsgType::EvalReq) {
                        hub.queue[i].cancelled = true;
                    }
                }
                keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                continue;
            }
            if (mt == IdeMsgType::ShutdownReq) {
                engine_.requestCancel();
                keel::discard(channel.send(keel::to_underlying(IdeMsgType::PongResp), frame.request_id));
                keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
                hub.stopping = true;
                hub.queue_cv.notify_all();
                break;
            }

            keel::LockGuard<keel::Mutex> lock(hub.queue_mutex);
            hub.queue.push_back(MultiClientHub::QueuedRequest{keel::move(frame), {}, false});
            hub.queue_cv.notify_one();
        }
    }, "numkit-ide-rx");

    // RAII guard declared AFTER `reader_res` so destruction ALWAYS closes IPC channels before
    // `reader_res` (`keel::Thread::~Thread()`) attempts `join()`, making unwind deadlocks impossible.
    struct SessionShutdownGuard {
        IdeSession* self;
        MultiClientHub* hub;
        keel::ipc::IpcChannel* channel;
        keel::Result<keel::Thread>* reader_res;

        ~SessionShutdownGuard() noexcept {
            {
                keel::LockGuard<keel::Mutex> lock(hub->queue_mutex);
                hub->stopping = true;
                hub->queue_cv.notify_all();
            }
            if (hub->listener.is_open()) {
                hub->listener.close();
            }
            if (hub->accept_started) {
                hub->accept_thread.join();
                hub->accept_started = false;
            }
            keel::Array<keel::Arc<ClientPeer>> remaining_peers;
            {
                keel::LockGuard<keel::Mutex> lock(hub->clients_mutex);
                remaining_peers = keel::move(hub->peers);
            }
            for (keel::usize i = 0u; i < remaining_peers.size(); ++i) {
                remaining_peers[i]->channel.close();
                if (remaining_peers[i]->thread_started) {
                    remaining_peers[i]->rx_thread.join();
                    remaining_peers[i]->thread_started = false;
                }
            }
            remaining_peers.clear();
            if (reader_res->is_ok()) {
                channel->close();
                reader_res->value().join();
            }
            self->activeHub_ = nullptr;
        }
    } shutdown_guard{this, &hub, &channel, &reader_res};

    for (;;) {
        hub.reapDonePeers();
        MultiClientHub::QueuedRequest item;
        {
            keel::UniqueLock<keel::Mutex> lock(hub.queue_mutex);
            hub.queue_cv.wait(lock, [&]() { return hub.stopping || !hub.queue.empty(); });
            if (hub.queue.empty() && hub.stopping) {
                break;
            }
            item = keel::move(hub.queue.front());
            hub.queue.pop_front();
        }

        keel::ipc::IpcChannel& target_ch = (item.peer != nullptr) ? item.peer->channel : channel;
        if (!target_ch.is_open()) {
            continue;
        }

        const IdeMsgType msg_type = static_cast<IdeMsgType>(item.frame.msg_type);
        try {
            if (msg_type == IdeMsgType::EvalReq) {
                handleEval(item.frame, target_ch, item.cancelled);
            } else {
                const bool keep_running = processFrame(item.frame, target_ch);
                if (!keep_running && item.peer == nullptr) {
                    break;
                }
            }
        } catch (const std::exception& e) {
            if (msg_type == IdeMsgType::EvalReq) {
                EvalResponse err_resp;
                err_resp.ok = false;
                err_resp.error_msg = keel::format("Internal worker error: {}", e.what());
                auto ef = encode_eval_resp(item.frame.request_id, err_resp);
                if (ef.is_ok()) keel::discard(target_ch.send(ef.value()));
            } else {
                sendError(
                    item.frame.request_id,
                    keel::as<keel::i32>(keel::ErrorCode::Unknown),
                    keel::format("Internal worker error: {}", e.what()).as_ref(),
                    target_ch
                );
            }
        } catch (...) {
            if (msg_type == IdeMsgType::EvalReq) {
                EvalResponse err_resp;
                err_resp.ok = false;
                err_resp.error_msg = keel::String::from("Unknown internal worker error");
                auto ef = encode_eval_resp(item.frame.request_id, err_resp);
                if (ef.is_ok()) keel::discard(target_ch.send(ef.value()));
            } else {
                sendError(
                    item.frame.request_id,
                    keel::as<keel::i32>(keel::ErrorCode::Unknown),
                    "Unknown internal worker error",
                    target_ch
                );
            }
        }
    }

    return 0;
}

} // namespace numkit::ide
