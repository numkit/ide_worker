#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/string.h>
#include <numkit/ide/ide_protocol.hpp>
#include <numkit/value/value.hpp>

namespace numkit::ide {

inline constexpr keel::usize kInlineStatsMaxNumel = 4000000u;
inline constexpr keel::usize kSortOrderStatsMaxNumel = 262144u;
inline constexpr keel::usize kExplicitSortOrderMaxNumel = 4000000u;
inline constexpr keel::usize kInspectChildrenStatsBudget = 16000000u;
inline constexpr keel::usize kMaxInspectStructArrayCells = 10000u;
inline constexpr keel::usize kMaxInspectCellArrayCells = 10000u;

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

[[nodiscard]] WireDType toWireDType(ValueType t) noexcept;
[[nodiscard]] VarKind classifyVarKind(const Value& val) noexcept;
[[nodiscard]] keel::String formatValueClassName(const Value& val);

[[nodiscard]] keel::String formatCompactDouble(keel::f64 v);
[[nodiscard]] keel::String formatComplexScalar(keel::c64 z);
[[nodiscard]] keel::String formatIntegerAt(const Value& val, keel::usize idx);
[[nodiscard]] keel::String formatDimsString(const Dims& d);
[[nodiscard]] keel::StringRef truncateUtf8Bytes(keel::StringRef s, keel::usize max_bytes) noexcept;
[[nodiscard]] keel::String formatFuncHandlePreview(const Value& val);
[[nodiscard]] keel::String formatObjectElemDisplay(const Value& val, keel::usize idx);
[[nodiscard]] keel::String buildValuePreview(const Value& val);
[[nodiscard]] keel::String formatStructElemSummary(
    const Value& val,
    keel::usize elem_idx,
    keel::ArrayRef<keel::String> order
);

void formatTableTileCell(
    const Value& col,
    keel::usize row,
    bool is_time_col,
    keel::String& out_text,
    keel::u8& out_flags
);

[[nodiscard]] VarStatsData computeVarStatsStrided(
    const Value& val,
    keel::usize base_off,
    keel::usize rows,
    keel::usize row_stride,
    keel::usize cols,
    keel::usize col_stride,
    bool inline_mode,
    VarStatsScope scope = VarStatsScope::Full
);

[[nodiscard]] VarStatsData computeVarStatsRange(
    const Value& val,
    keel::usize start,
    keel::usize count,
    bool inline_mode,
    VarStatsScope scope = VarStatsScope::Full
);

[[nodiscard]] SliceLayout computeSliceLayout(
    const Dims& d,
    const SliceSpec& req_slice,
    keel::u64 fallback_page
);

[[nodiscard]] WorkspaceVarEntry buildVarEntry(
    keel::StringRef name,
    const Value& val,
    VarStatsScope stats_scope
);

} // namespace numkit::ide
