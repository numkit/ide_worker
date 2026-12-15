#include "ide_value_format.hpp"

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

WireDType toWireDType(ValueType t) noexcept {
    switch (t) {
    case ValueType::EMPTY:          return WireDType::Empty;
    case ValueType::DOUBLE:         return WireDType::Float64;
    case ValueType::SINGLE:         return WireDType::Float32;
    case ValueType::COMPLEX:
    case ValueType::COMPLEX_SINGLE: return WireDType::Complex64;
    case ValueType::LOGICAL:        return WireDType::Logical;
    case ValueType::CHAR:           return WireDType::Char;
    case ValueType::INT8:           return WireDType::Int8;
    case ValueType::INT16:          return WireDType::Int16;
    case ValueType::INT32:          return WireDType::Int32;
    case ValueType::INT64:          return WireDType::Int64;
    case ValueType::UINT8:          return WireDType::UInt8;
    case ValueType::UINT16:         return WireDType::UInt16;
    case ValueType::UINT32:         return WireDType::UInt32;
    case ValueType::UINT64:         return WireDType::UInt64;
    case ValueType::STRING:         return WireDType::String;
    case ValueType::CELL:           return WireDType::Cell;
    case ValueType::STRUCT:         return WireDType::Struct;
    case ValueType::FUNC_HANDLE:    return WireDType::FuncHandle;
    case ValueType::OBJECT:
    case ValueType::CSL:            return WireDType::Object;
    }
    return WireDType::Empty;
}

VarKind classifyVarKind(const Value& val) noexcept {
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

keel::String formatCompactDouble(keel::f64 v) {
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

keel::String formatComplexScalar(keel::c64 z) {
    keel::String out = formatCompactDouble(z.re);
    if (keel::is_nan(z.im) || z.im >= 0.0) {
        out.push_back('+');
    }
    out.append(formatCompactDouble(z.im));
    out.push_back('i');
    return out;
}

keel::String formatIntegerAt(const Value& val, keel::usize idx) {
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

keel::String formatDimsString(const Dims& d) {
    keel::String out = keel::format("{}x{}", d.rows(), d.cols());
    for (keel::i32 i = 2; i < d.ndim(); ++i) {
        keel::format_into(out, "x{}", d.dim(i));
    }
    return out;
}

keel::StringRef truncateUtf8Bytes(keel::StringRef s, keel::usize max_bytes) noexcept {
    if (s.size() <= max_bytes) return s;
    keel::usize n = max_bytes;
    while (n > 0u && ((keel::as<keel::u8>(s[n]) & 0xC0u) == 0x80u)) {
        --n;
    }
    return s.substr(0u, n);
}

keel::String formatFuncHandlePreview(const Value& val) {
    const keel::StringRef src = fn_handle::sourceRef(val);
    if (!src.empty()) {
        if (src.size() <= 64u) {
            return keel::String::from(src);
        }
        return keel::format("{}...", truncateUtf8Bytes(src, 61u));
    }
    const keel::StringRef fn = fn_handle::nameRef(val);
    if (!fn.empty()) {
        return keel::format("@{}", fn);
    }
    return keel::String::from("@<anonymous>");
}

keel::String formatObjectElemDisplay(const Value& val, keel::usize idx) {
    if (!val.isObject() || idx >= objects::count(val)) {
        return {};
    }
    const ObjectState* st = objects::stateAt(val, idx);
    if (!st || st->deleted || !st->native) {
        return {};
    }
    return st->native->formatDisplay();
}

keel::String formatValueClassName(const Value& val) {
    if (const TablePayload* tp = tablePayloadConst(val)) {
        return keel::String::from(tp->isTimetable ? "timetable" : "table");
    }
    if (val.isObject()) {
        keel::String cls = objects::className(val);
        if (cls.empty()) {
            return keel::String::from("object");
        }
        return cls;
    }
    const ValueType vt = val.type();
    const bool is_cplx = (vt == ValueType::COMPLEX || vt == ValueType::COMPLEX_SINGLE);
    if (val.isSparse()) {
        return is_cplx
            ? keel::format("sparse complex {}", mtypeName(vt))
            : keel::format("sparse {}", mtypeName(vt));
    }
    if (is_cplx) {
        return keel::format("complex {}", mtypeName(vt));
    }
    return keel::String::from(mtypeName(vt));
}

keel::String buildValuePreview(const Value& val) {
    const ValueType vt = val.type();
    if (vt == ValueType::EMPTY || (val.isEmpty() && !val.isStruct() && !val.isCell() && !val.isText())) {
        return keel::String::from("[]");
    }
    if (val.isSparse()) {
        const Dims& d = val.dims();
        return keel::format("[{} {}] ({} nnz)", formatDimsString(d), formatValueClassName(val), sparseNnz(val));
    }
    if (val.isObject()) {
        if (const TablePayload* tp = tablePayloadConst(val)) {
            return keel::format("[{}x{} {}]", tp->nrows, tp->width(), tp->isTimetable ? "timetable" : "table");
        }
        if (val.numel() == 1u) {
            const keel::String disp = formatObjectElemDisplay(val, 0u);
            if (!disp.empty()) {
                return (disp.size() <= 64u)
                    ? disp.clone()
                    : keel::format("{}...", truncateUtf8Bytes(disp.as_ref(), 61u));
            }
        }
        const Dims& d = val.dims();
        return keel::format("[{} {}]", formatDimsString(d), formatValueClassName(val));
    }
    if (val.isScalar()) {
        if (vt == ValueType::DOUBLE) return formatCompactDouble(val.toScalar());
        if (vt == ValueType::SINGLE) return formatCompactDouble(val.toScalar());
        if (vt == ValueType::LOGICAL) return keel::String::from(val.toBool() ? "true" : "false");
        if (vt == ValueType::COMPLEX || vt == ValueType::COMPLEX_SINGLE) return formatComplexScalar(coerce::toComplex(val));
        if (isIntegerType(vt)) return formatIntegerAt(val, 0u);
        if (vt == ValueType::CHAR) return keel::format("'{}'", val.toString());
        if (vt == ValueType::STRING) {
            if (strings::isMissing(val, 0u)) return keel::String::from("<missing>");
            const keel::StringRef sr = strings::elemRef(val, 0u);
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
    keel::String out = keel::format("[{} {}]", formatDimsString(d), formatValueClassName(val));
    const keel::usize n = val.numel();
    if (n > 0u && n <= 10u && (isFloatType(vt) || isIntegerType(vt) || vt == ValueType::LOGICAL)) {
        keel::ArenaTemp scratch = keel::get_scratch();
        const keel::ArrayRef<keel::c64> cv = is_cplx ? coerce::viewComplex(val, scratch) : keel::ArrayRef<keel::c64>{};
        const keel::ArrayRef<keel::f64> dv = (!is_cplx && isFloatType(vt)) ? coerce::viewDouble(val, scratch) : keel::ArrayRef<keel::f64>{};
        out.append(" [");
        for (keel::usize i = 0u; i < n; ++i) {
            if (i > 0u) out.push_back(' ');
            if (vt == ValueType::LOGICAL) {
                out.append(val.logicalSpan().data()[i] ? "1" : "0");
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

keel::String formatStructElemSummary(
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
    const auto& fmap = structs::isArray(val) ? structs::arrayElem(val, elem_idx) : structs::fields(val);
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

void formatTableTileCell(
    const Value& col,
    keel::usize row,
    bool is_time_col,
    keel::String& out_text,
    keel::u8& out_flags
) {
    out_flags = 0u;
    const keel::usize nr = col.dims().rows();
    const keel::usize nc = col.dims().cols();
    if (nr == 0u || nc == 0u || row >= nr) {
        out_text = keel::String::from("[]");
        return;
    }

    const ValueType vt = col.type();
    if (col.isCell()) {
        if (nc > 1u) {
            out_text = keel::format("[1x{} cell]", nc);
            out_flags = kTileCellDrillable;
            return;
        }
        const Value& el = cells::at(col, row);
        out_text = buildValuePreview(el);
        const bool simple_text =
            (el.isChar() && el.dims().rows() <= 1u && el.numel() <= 256u) ||
            (el.isString() && el.numel() == 1u);
        const bool simple_scalar = el.isScalar() && (el.isNumeric() || el.isLogical());
        const bool is_missing_val =
            (el.isString() && el.numel() == 1u && strings::isMissing(el, 0u)) ||
            (el.isScalar() && (el.type() == ValueType::DOUBLE || el.type() == ValueType::SINGLE) &&
             keel::is_nan(el.toScalar()));
        if (is_missing_val) {
            out_flags |= kTileCellMissing;
        }
        if (!is_time_col && (simple_scalar || simple_text || el.isEmpty())) {
            out_flags |= kTileCellEditable;
        } else {
            out_flags |= kTileCellDrillable;
        }
        return;
    }

    if (col.isString()) {
        if (nc == 1u) {
            if (strings::isMissing(col, row)) {
                out_text = keel::String::from("<missing>");
                out_flags = kTileCellMissing | (is_time_col ? 0u : kTileCellEditable);
            } else {
                const keel::StringRef sr = strings::elemRef(col, row);
                out_text = (sr.size() <= 256u)
                    ? keel::String::from(sr)
                    : keel::format("{}...", truncateUtf8Bytes(sr, 253u));
                out_flags = is_time_col ? 0u : kTileCellEditable;
            }
            return;
        }
        out_text = keel::format("[1x{} string]", nc);
        out_flags = kTileCellDrillable;
        return;
    }

    if (col.isChar()) {
        const char* cd = col.data<char>();
        if (!cd) {
            out_text.clear();
            return;
        }
        keel::String s;
        const keel::usize cap = keel::min<keel::usize>(nc, 256u);
        s.reserve(cap);
        for (keel::usize j = 0u; j < cap; ++j) {
            s.push_back(cd[row + j * nr]);
        }
        if (nc > 256u) {
            s.append("...");
        }
        out_text = keel::move(s);
        out_flags = (!is_time_col && nc == 1u) ? kTileCellEditable : kTileCellDrillable;
        return;
    }

    if (col.isSparse()) {
        if (nc == 1u) {
            const SparseData* sp = SparseValueAccess::constData(col);
            auto lookupSparse = [&](const auto& mat, auto& out_val) -> bool {
                if (mat.col_ptr.size() < 2u) return false;
                const keel::usize p0 = keel::as<keel::usize>(mat.col_ptr[0u]);
                const keel::usize p1 = keel::min(keel::as<keel::usize>(mat.col_ptr[1u]), mat.row_idx.size());
                keel::usize lo = p0;
                keel::usize hi = p1;
                while (lo < hi) {
                    const keel::usize mid = lo + (hi - lo) / 2u;
                    if (keel::as<keel::usize>(mat.row_idx[mid]) < row) lo = mid + 1u;
                    else hi = mid;
                }
                if (lo < p1 && lo < mat.values.size() && keel::as<keel::usize>(mat.row_idx[lo]) == row) {
                    out_val = mat.values[lo];
                    return true;
                }
                return false;
            };
            if (sp && sp->isLogical()) {
                keel::u8 lv = 0u;
                keel::discard(lookupSparse(sp->logicalMat(), lv));
                out_text = keel::String::from(lv ? "true" : "false");
            } else if (sp && sp->isComplex()) {
                keel::c64 cv{0.0, 0.0};
                keel::discard(lookupSparse(sp->complexMat(), cv));
                if (keel::is_nan(cv.re) || keel::is_nan(cv.im)) out_flags |= kTileCellMissing;
                out_text = formatComplexScalar(cv);
            } else if (sp) {
                keel::f64 dv = 0.0;
                keel::discard(lookupSparse(sp->doubleMat(), dv));
                if (keel::is_nan(dv)) out_flags |= kTileCellMissing;
                out_text = formatCompactDouble(dv);
            } else {
                out_text = keel::String::from("0");
            }
            out_flags |= kTileCellDrillable;
            return;
        }
        out_text = keel::format("[1x{} {}]", nc, formatValueClassName(col));
        out_flags = kTileCellDrillable;
        return;
    }

    if (col.isLogical()) {
        const keel::u8* lp = col.logicalSpan().data();
        if (nc == 1u) {
            out_text = keel::String::from((lp && lp[row] != 0u) ? "true" : "false");
            out_flags = is_time_col ? 0u : kTileCellEditable;
            return;
        }
        if (nc <= 4u && lp) {
            keel::String s = keel::String::from("[");
            for (keel::usize j = 0u; j < nc; ++j) {
                if (j > 0u) s.push_back(' ');
                s.append(lp[row + j * nr] ? "1" : "0");
            }
            s.push_back(']');
            out_text = keel::move(s);
        } else {
            out_text = keel::format("[1x{} logical]", nc);
        }
        out_flags = kTileCellDrillable;
        return;
    }

    if (col.isNumeric()) {
        auto formatElem = [&](keel::usize idx, bool& is_nan_out) -> keel::String {
            if (vt == ValueType::DOUBLE) {
                const keel::f64* p = col.data<keel::f64>();
                if (!p) return keel::String::from("0");
                const keel::f64 v = p[idx];
                is_nan_out = keel::is_nan(v);
                return formatCompactDouble(v);
            }
            if (vt == ValueType::SINGLE) {
                const keel::f32* p = col.data<keel::f32>();
                if (!p) return keel::String::from("0");
                const keel::f64 v = keel::as<keel::f64>(p[idx]);
                is_nan_out = keel::is_nan(v);
                return formatCompactDouble(v);
            }
            if (vt == ValueType::COMPLEX) {
                const keel::c64* p = col.data<keel::c64>();
                if (!p) return keel::String::from("0+0i");
                const keel::c64 z = p[idx];
                is_nan_out = keel::is_nan(z.re) || keel::is_nan(z.im);
                return formatComplexScalar(z);
            }
            if (vt == ValueType::COMPLEX_SINGLE) {
                const keel::c32* p = col.data<keel::c32>();
                if (!p) return keel::String::from("0+0i");
                const keel::c32 z = p[idx];
                const keel::c64 z64(keel::as<keel::f64>(z.real()), keel::as<keel::f64>(z.imag()));
                is_nan_out = keel::is_nan(z64.re) || keel::is_nan(z64.im);
                return formatComplexScalar(z64);
            }
            if (isIntegerType(vt)) {
                return formatIntegerAt(col, idx);
            }
            return keel::String::from("0");
        };
        if (nc == 1u) {
            bool is_nan_val = false;
            out_text = formatElem(row, is_nan_val);
            if (is_nan_val) out_flags |= kTileCellMissing;
            if (!is_time_col) out_flags |= kTileCellEditable;
            return;
        }
        if (nc <= 4u) {
            keel::String s = keel::String::from("[");
            for (keel::usize j = 0u; j < nc; ++j) {
                if (j > 0u) s.push_back(' ');
                bool is_nan_val = false;
                s.append(formatElem(row + j * nr, is_nan_val));
            }
            s.push_back(']');
            out_text = keel::move(s);
        } else {
            out_text = keel::format("[1x{} {}]", nc, formatValueClassName(col));
        }
        out_flags = kTileCellDrillable;
        return;
    }

    if (col.isObject()) {
        if (nc == 1u) {
            keel::String disp = formatObjectElemDisplay(col, row);
            if (!disp.empty()) {
                if (disp == "NaT" || disp == "<undefined>") {
                    out_flags |= kTileCellMissing;
                }
                out_text = (disp.size() <= 256u)
                    ? keel::move(disp)
                    : keel::format("{}...", truncateUtf8Bytes(disp.as_ref(), 253u));
            } else {
                out_text = keel::format("<{}>", objects::classNameRef(col));
            }
            out_flags |= kTileCellDrillable;
            return;
        }
        out_text = keel::format("[1x{} {}]", nc, objects::classNameRef(col));
        out_flags = kTileCellDrillable;
        return;
    }

    if (col.isStruct()) {
        if (nc == 1u) {
            const keel::Array<keel::String> fields = structs::fieldNamesInOrder(col);
            out_text = formatStructElemSummary(col, row, fields.as_ref());
        } else {
            out_text = keel::format("[1x{} struct]", nc);
        }
        out_flags = kTileCellDrillable;
        return;
    }

    out_text = buildValuePreview(col);
    out_flags = kTileCellDrillable;
}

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
