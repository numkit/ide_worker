#include "workspace/hdf5_inspect_service.hpp"

#include "format/value_format.hpp"
#include "workspace/var_service.hpp"

#include <keel/format.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <numkit/hdf5.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit::ide {

namespace {

inline constexpr keel::u64 kFullReadNumelLimit = 4096u;
inline constexpr keel::u64 kBytePackedFullReadMaxBytes = 16u * 1024u * 1024u;
inline constexpr keel::u64 kMaxStatsSliceNumel = 2000000u;

[[nodiscard]] Dims displayDimsToDims(keel::ArrayRef<keel::u64> disp) {
    if (disp.empty()) {
        return Dims(0, 0);
    }
    if (disp.size() == 1u) {
        return Dims(keel::as<keel::usize>(disp[0u]), 1u);
    }
    keel::Array<keel::usize> sz;
    sz.reserve(disp.size());
    for (keel::usize i = 0u; i < disp.size(); ++i) {
        sz.push_back(keel::as<keel::usize>(disp[i]));
    }
    return Dims(sz.data(), keel::as<keel::i32>(sz.size()));
}

void buildHyperslabWindow(
    const Hdf5DatasetShape& shape,
    const SliceLayout& lay,
    keel::u64 r0,
    keel::u64 c0,
    keel::u64 tr,
    keel::u64 tc,
    keel::SmallArray<keel::u64, 8>& out_start,
    keel::SmallArray<keel::u64, 8>& out_count,
    keel::usize& out_sub_row_dim,
    keel::usize& out_sub_col_dim
) {
    const keel::usize rank = shape.raw_dims.size();
    const keel::usize dim_shift = shape.is_byte_packed ? 1u : 0u;

    out_start.resize(rank, 1u);
    out_count.resize(rank, 1u);

    for (keel::usize rd = 0u; rd < rank; ++rd) {
        const keel::usize dd = rd + dim_shift;
        if (dd < lay.norm.indices.size()) {
            const keel::u64 lim = keel::max<keel::u64>(1u, shape.raw_dims[rd]);
            const keel::u64 idx = keel::min<keel::u64>(lay.norm.indices[dd], lim - 1u);
            out_start[rd] = idx + 1u;
        }
    }

    if (lay.norm.row_dim >= dim_shift && (lay.norm.row_dim - dim_shift) < rank) {
        const keel::usize rd = lay.norm.row_dim - dim_shift;
        out_start[rd] = r0 + 1u;
        out_count[rd] = tr;
    }
    if (lay.norm.col_dim >= dim_shift && (lay.norm.col_dim - dim_shift) < rank) {
        const keel::usize rd = lay.norm.col_dim - dim_shift;
        out_start[rd] = c0 + 1u;
        out_count[rd] = tc;
    }

    out_sub_row_dim = lay.norm.row_dim;
    out_sub_col_dim = lay.norm.col_dim;
}

void copyHyperslabTileIntoResp(
    const Value& sub_v,
    const Hdf5DatasetShape& shape,
    keel::ArrayRef<keel::u64> sub_count,
    keel::usize sub_row_dim,
    keel::usize sub_col_dim,
    keel::usize tr,
    keel::usize tc,
    VarTileResponse& resp
) {
    // Compute strides inside `sub_v` in column-major order matching `display_dims`.
    keel::SmallArray<keel::usize, 8> sub_dims;
    if (shape.is_byte_packed && shape.dt_byte_size > 0u) {
        sub_dims.push_back(keel::as<keel::usize>(shape.dt_byte_size));
    }
    for (keel::usize i = 0u; i < sub_count.size(); ++i) {
        sub_dims.push_back(keel::as<keel::usize>(sub_count[i]));
    }
    while (sub_dims.size() <= keel::max(sub_row_dim, sub_col_dim)) {
        sub_dims.push_back(1u);
    }

    keel::SmallArray<keel::usize, 8> strides;
    strides.resize(sub_dims.size(), 1u);
    for (keel::usize i = 1u; i < sub_dims.size(); ++i) {
        strides[i] = strides[i - 1u] * keel::max<keel::usize>(1u, sub_dims[i - 1u]);
    }
    const keel::usize row_stride = (sub_row_dim < strides.size() && sub_dims[sub_row_dim] > 1u)
        ? strides[sub_row_dim]
        : 0u;
    const keel::usize col_stride = (sub_col_dim < strides.size() && sub_dims[sub_col_dim] > 1u)
        ? strides[sub_col_dim]
        : 0u;

    const keel::usize n_sub = sub_v.numel();
    resp.dtype = toWireDType(sub_v.type());
    resp.class_name = formatValueClassName(sub_v);
    resp.tile_rows = keel::as<keel::u32>(tr);
    resp.tile_cols = keel::as<keel::u32>(tc);

    const keel::usize elem_bytes = wire_dtype_elem_bytes(resp.dtype);
    if (elem_bytes > 0u) {
        const keel::usize total_bytes = tr * tc * elem_bytes;
        resp.raw_bytes.resize(total_bytes);
        if (sub_v.type() == ValueType::COMPLEX_SINGLE) {
            const keel::c32* src = sub_v.data<keel::c32>();
            keel::c64* dst = reinterpret_cast<keel::c64*>(resp.raw_bytes.data());
            for (keel::usize c = 0u; c < tc; ++c) {
                for (keel::usize r = 0u; r < tr; ++r) {
                    const keel::usize si = c * col_stride + r * row_stride;
                    if (src && si < n_sub) {
                        const keel::c32 z = src[si];
                        dst[c * tr + r] = keel::c64(keel::as<keel::f64>(z.real()), keel::as<keel::f64>(z.imag()));
                    } else {
                        dst[c * tr + r] = keel::c64(0.0, 0.0);
                    }
                }
            }
        } else if (const void* raw = sub_v.rawData()) {
            const keel::u8* src_b = static_cast<const keel::u8*>(raw);
            keel::u8* dst_b = resp.raw_bytes.data();
            for (keel::usize c = 0u; c < tc; ++c) {
                for (keel::usize r = 0u; r < tr; ++r) {
                    const keel::usize si = c * col_stride + r * row_stride;
                    if (si < n_sub) {
                        keel::mem_copy(dst_b + (c * tr + r) * elem_bytes, src_b + si * elem_bytes, elem_bytes);
                    } else {
                        keel::mem_zero(dst_b + (c * tr + r) * elem_bytes, elem_bytes);
                    }
                }
            }
        } else {
            keel::mem_zero(resp.raw_bytes.data(), total_bytes);
        }
    } else {
        resp.string_cells.reserve(tr * tc);
        for (keel::usize c = 0u; c < tc; ++c) {
            for (keel::usize r = 0u; r < tr; ++r) {
                const keel::usize si = c * col_stride + r * row_stride;
                if (si < n_sub && sub_v.isString()) {
                    resp.string_cells.push_back(
                        strings::isMissing(sub_v, si) ? keel::String::from("<missing>") : strings::elem(sub_v, si)
                    );
                } else {
                    resp.string_cells.push_back(buildValuePreview(sub_v));
                }
            }
        }
    }
}

} // namespace

void handleHdf5GetVarTile(
    Engine& engine,
    const VarTileRequest& treq,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    ResolvedHdf5Node node;
    keel::String err;
    if (!resolveHdf5Target(engine, treq.root_name.as_ref(), treq.path.as_ref(), node, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    VarTileResponse resp;
    if (node.kind == Hdf5NodeKind::JsonDataset || node.kind == Hdf5NodeKind::Attribute) {
        keel::Array<Value> owners;
        const keel::ArrayRef<InspectStep> rem(
            treq.path.data() + node.sub_step_offset,
            treq.path.size() - node.sub_step_offset
        );
        const Value* target = resolveSubValueSteps(&node.sub_root, rem, owners, err);
        if (!target) {
            sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
            return;
        }
        populateVarTileFromValue(*target, treq, resp);
        auto f = encode_var_tile_resp(req_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    if (node.kind != Hdf5NodeKind::Dataset) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::InvalidArgument), "HDF5 group is not a tileable matrix", channel);
        return;
    }

    const keel::u64 total_bytes = node.shape.dataspace_numel * keel::max<keel::u64>(1u, node.shape.dt_byte_size);
    const bool use_full_read =
        node.shape.raw_dims.empty() ||
        node.shape.dataspace_numel <= kFullReadNumelLimit ||
        (node.shape.is_byte_packed && total_bytes <= kBytePackedFullReadMaxBytes);

    if (use_full_read) {
        Value full_v;
        if (!getCachedHdf5SmallValue(engine, node.file_path.as_ref(), node.h5_path.as_ref(), full_v)) {
            try {
                full_v = hdf5::h5read(
                    Value::fromString(node.file_path.as_ref()),
                    Value::fromString(node.h5_path.as_ref()),
                    {},
                    engine.fsContextMutPtr()
                );
                if (total_bytes <= 2u * 1024u * 1024u) {
                    putCachedHdf5SmallValue(engine, node.file_path.as_ref(), node.h5_path.as_ref(), full_v);
                }
            } catch (const Error& e) {
                sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::IoError), e.message(), channel);
                return;
            }
        }
        if (node.has_compound_member) {
            if (!full_v.isStruct() || !structs::hasField(full_v, node.compound_member.as_ref())) {
                sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), "Compound member not found", channel);
                return;
            }
            full_v = structs::field(full_v, node.compound_member.as_ref());
        }
        populateVarTileFromValue(full_v, treq, resp);
        auto f = encode_var_tile_resp(req_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    // Streaming hyperslab fast-path for large 1D/2D/3D/4D+ HDF5 datasets
    const Dims d = displayDimsToDims(node.shape.display_dims.as_ref());
    const SliceLayout lay = computeSliceLayout(d, treq.slice, treq.page);
    for (keel::usize i = 0u; i < node.shape.display_dims.size(); ++i) {
        resp.dims.push_back(node.shape.display_dims[i]);
    }
    resp.total_rows = keel::as<keel::u64>(lay.total_rows);
    resp.total_cols = keel::as<keel::u64>(lay.total_cols);
    resp.total_pages = keel::max<keel::u64>(1u, lay.total_slices);
    resp.page = lay.linear_page;
    resp.row0 = treq.row0;
    resp.col0 = treq.col0;

    if (lay.total_rows == 0u || lay.total_cols == 0u ||
        treq.row0 >= resp.total_rows || treq.col0 >= resp.total_cols ||
        treq.rows == 0u || treq.cols == 0u) {
        auto f = encode_var_tile_resp(req_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    const keel::u64 r1 = keel::min<keel::u64>(resp.total_rows, treq.row0 + treq.rows);
    const keel::u64 c1 = keel::min<keel::u64>(resp.total_cols, treq.col0 + treq.cols);
    const keel::usize tr = keel::as<keel::usize>(r1 - treq.row0);
    const keel::usize tc = keel::as<keel::usize>(c1 - treq.col0);

    keel::SmallArray<keel::u64, 8> h5_start;
    keel::SmallArray<keel::u64, 8> h5_count;
    keel::usize sub_row_dim = 0u;
    keel::usize sub_col_dim = 1u;
    buildHyperslabWindow(node.shape, lay, treq.row0, treq.col0, tr, tc, h5_start, h5_count, sub_row_dim, sub_col_dim);

    Value sub_v;
    try {
        Value opts[2] = {makeH5IndexRow(h5_start.as_ref()), makeH5IndexRow(h5_count.as_ref())};
        sub_v = hdf5::h5read(
            Value::fromString(node.file_path.as_ref()),
            Value::fromString(node.h5_path.as_ref()),
            keel::ArrayRef<Value>(opts, 2u),
            engine.fsContextMutPtr()
        );
    } catch (const Error& e) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::IoError), e.message(), channel);
        return;
    }

    if (node.has_compound_member) {
        if (!sub_v.isStruct() || !structs::hasField(sub_v, node.compound_member.as_ref())) {
            sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), "Compound member not found", channel);
            return;
        }
        sub_v = structs::field(sub_v, node.compound_member.as_ref());
    }

    copyHyperslabTileIntoResp(sub_v, node.shape, h5_count.as_ref(), sub_row_dim, sub_col_dim, tr, tc, resp);
    auto f = encode_var_tile_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void handleHdf5GetVarStats(
    Engine& engine,
    const VarStatsRequest& sreq,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    ResolvedHdf5Node node;
    keel::String err;
    if (!resolveHdf5Target(engine, sreq.root_name.as_ref(), sreq.path.as_ref(), node, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }

    VarStatsResponse resp;
    if (sreq.scope == VarStatsScope::None) {
        auto f = encode_var_stats_resp(req_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    if (node.kind == Hdf5NodeKind::JsonDataset || node.kind == Hdf5NodeKind::Attribute) {
        keel::Array<Value> owners;
        const keel::ArrayRef<InspectStep> rem(
            sreq.path.data() + node.sub_step_offset,
            sreq.path.size() - node.sub_step_offset
        );
        const Value* target = resolveSubValueSteps(&node.sub_root, rem, owners, err);
        if (!target) {
            sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
            return;
        }
        resp.stats = computeVarStatsRange(*target, 0u, target->numel(), false, sreq.scope);
        auto f = encode_var_stats_resp(req_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    if (node.kind != Hdf5NodeKind::Dataset || node.shape.raw_dims.empty()) {
        auto f = encode_var_stats_resp(req_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    const Dims d = displayDimsToDims(node.shape.display_dims.as_ref());
    const keel::u64 fallback_page = (sreq.page >= 0) ? keel::as<keel::u64>(sreq.page) : 0u;
    const SliceLayout lay = computeSliceLayout(d, sreq.slice, fallback_page);
    if (lay.total_rows == 0u || lay.total_cols == 0u) {
        auto f = encode_var_stats_resp(req_id, resp);
        if (f.is_ok()) keel::discard(channel.send(f.value()));
        return;
    }

    keel::SmallArray<keel::u64, 8> h5_start;
    keel::SmallArray<keel::u64, 8> h5_count;
    keel::SmallArray<keel::u64, 8> h5_stride;
    keel::usize sub_row_dim = 0u;
    keel::usize sub_col_dim = 1u;
    buildHyperslabWindow(
        node.shape, lay, 0u, 0u, lay.total_rows, lay.total_cols,
        h5_start, h5_count, sub_row_dim, sub_col_dim
    );
    h5_stride.resize(node.shape.raw_dims.size(), 1u);

    auto activeCount = [&]() -> keel::u64 {
        keel::u64 prod = 1u;
        for (keel::usize i = 0u; i < h5_count.size(); ++i) prod *= h5_count[i];
        return prod;
    };
    while (activeCount() > kMaxStatsSliceNumel) {
        keel::usize best = 0u;
        for (keel::usize i = 1u; i < h5_count.size(); ++i) {
            if (h5_count[i] > h5_count[best]) best = i;
        }
        if (h5_count[best] <= 1u) break;
        ++h5_stride[best];
        const keel::u64 avail = node.shape.raw_dims[best] - (h5_start[best] - 1u);
        h5_count[best] = (avail + h5_stride[best] - 1u) / h5_stride[best];
    }

    try {
        Value opts[3] = {
            makeH5IndexRow(h5_start.as_ref()),
            makeH5IndexRow(h5_count.as_ref()),
            makeH5IndexRow(h5_stride.as_ref())
        };
        Value slice_v = hdf5::h5read(
            Value::fromString(node.file_path.as_ref()),
            Value::fromString(node.h5_path.as_ref()),
            keel::ArrayRef<Value>(opts, 3u),
            engine.fsContextMutPtr()
        );
        if (node.has_compound_member) {
            if (!slice_v.isStruct() || !structs::hasField(slice_v, node.compound_member.as_ref())) {
                sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), "Compound member not found", channel);
                return;
            }
            slice_v = structs::field(slice_v, node.compound_member.as_ref());
        }
        resp.stats = computeVarStatsRange(slice_v, 0u, slice_v.numel(), false, sreq.scope);
    } catch (const Error& e) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::IoError), e.message(), channel);
        return;
    }

    auto f = encode_var_stats_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

} // namespace numkit::ide
