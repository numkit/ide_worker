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


WireDType toWireDType(ValueType t) noexcept {
    switch (t) {
    case ValueType::EMPTY:
    case ValueType::NONE:           return WireDType::Empty;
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
    if (val.isNone()) {
        return VarKind::Scalar;
    }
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
    if (val.isNone()) {
        return keel::String::from("none");
    }
    if (const TablePayload* tp = tablePayloadConst(val)) {
        return keel::String::from(tp->isTimetable ? "timetable" : "table");
    }
    if (val.isObject()) {
        if (objects::count(val) > 0u) {
            const ObjectState* st = objects::stateAt(val, 0u);
            if (st != nullptr && !st->deleted && st->native != nullptr) {
                const keel::StringRef concrete = st->native->concreteClassName();
                if (!concrete.empty()) {
                    return keel::String::from(concrete);
                }
            }
        }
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
    if (val.isNone()) {
        return keel::String::from("none");
    }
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
        const keel::ArrayRef<char> cd = col.span<char>();
        if (cd.empty()) {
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


} // namespace numkit::ide
