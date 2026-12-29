#include "workspace/datafile/datafile_inspector.hpp"

#include "workspace/datafile/audio_inspect_driver.hpp"
#include "workspace/datafile/hdf5_inspect_driver.hpp"
#include "workspace/datafile/mat_inspect_driver.hpp"
#include "workspace/var_service.hpp"

#include <keel/format.h>
#include <keel/fs.h>

namespace numkit::ide {

keel::String sanitizeImportIdentifier(keel::StringRef raw, keel::StringRef fallback) {
    keel::String out;
    out.reserve(raw.size() + 4u);
    for (keel::usize i = 0u; i < raw.size(); ++i) {
        const char c = raw[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_';
        if (ok) {
            out.push_back(c);
        } else if (!out.empty() && out.back() != '_') {
            out.push_back('_');
        }
    }
    while (!out.empty() && out.back() == '_') {
        out.pop_back();
    }
    if (out.empty()) {
        keel::String fb = fallback.empty()
            ? keel::String::from("data")
            : sanitizeImportIdentifier(fallback, {});
        if (fb.empty()) {
            return keel::String::from("data");
        }
        return fb;
    }
    if (out[0u] >= '0' && out[0u] <= '9') {
        const keel::String prefix = fallback.empty() ? keel::String::from("v") : sanitizeImportIdentifier(fallback, {});
        return keel::format("{}_{}", prefix.empty() ? keel::StringRef("v") : prefix.as_ref(), out);
    }
    return out;
}

keel::String lowercaseExtensionNoDot(keel::StringRef path) {
    keel::StringRef ext = keel::path_extension(path);
    if (!ext.empty() && ext[0u] == '.') {
        ext = ext.substr(1u);
    }
    keel::String out;
    out.reserve(ext.size());
    for (keel::usize i = 0u; i < ext.size(); ++i) {
        char c = ext[i];
        if (c >= 'A' && c <= 'Z') {
            c = keel::as<char>(c - 'A' + 'a');
        }
        out.push_back(c);
    }
    return out;
}

DataFileInspector::DataFileInspector() {
    registerDriver(keel::make_unique<MatInspectDriver>());
    registerDriver(keel::make_unique<Hdf5InspectDriver>());
    registerDriver(keel::make_unique<AudioInspectDriver>());
}

void DataFileInspector::registerDriver(keel::UniquePtr<IDataFileInspectDriver> driver) {
    if (driver) {
        drivers_.push_back(keel::move(driver));
    }
}

void DataFileInspector::invalidateAll() noexcept {
    for (keel::usize i = 0u; i < drivers_.size(); ++i) {
        drivers_[i]->invalidateAll();
    }
}

DataFormatsResponse DataFileInspector::supportedFormats() const {
    DataFormatsResponse resp;
    for (keel::usize i = 0u; i < drivers_.size(); ++i) {
        drivers_[i]->appendSupportedFormats(resp.formats);
    }
    return resp;
}

IDataFileInspectDriver* DataFileInspector::resolveDriver(
    Engine& engine,
    keel::StringRef raw_target,
    FsContext::ResolvedPath& out_rp,
    DataFileStatKey& out_key,
    keel::String& err_out
) {
    if (raw_target.empty()) {
        err_out = keel::String::from("Empty data file path");
        return nullptr;
    }

    const FsContext& fsc = engine.fsContext();
    out_rp = fsc.resolvePath(raw_target);
    if (!out_rp.fs || !out_rp.fs->exists(out_rp.path.as_ref())) {
        if (!keel::path_is_absolute(raw_target) && !engine.cwd().empty()) {
            const keel::String joined = keel::path_join(engine.cwd().as_ref(), raw_target);
            auto alt = fsc.resolvePath(joined.as_ref());
            if (alt.fs && alt.fs->exists(alt.path.as_ref())) {
                out_rp = keel::move(alt);
            }
        }
    }
    if (!out_rp.fs || !out_rp.fs->exists(out_rp.path.as_ref())) {
        err_out = keel::format("Data file '{}' not found", raw_target);
        return nullptr;
    }

    out_key = DataFileStatKey{};
    out_key.norm_path = out_rp.fs->canonicalPath(out_rp.path.as_ref());
    if (out_key.norm_path.empty()) {
        out_key.norm_path = keel::path_normalize(out_rp.path.as_ref());
    }
    if (const auto vfs_st = out_rp.fs->stat(out_rp.path.as_ref()); vfs_st.has_value()) {
        out_key.file_size = (vfs_st->size > 0) ? keel::as<keel::u64>(vfs_st->size) : 0u;
        out_key.mtime_ns = (vfs_st->mtimeNs != 0) ? vfs_st->mtimeNs : (vfs_st->mtime * 1000000000LL);
    } else if (const auto native_st = keel::fs_stat(out_key.norm_path.as_ref()); native_st.is_ok()) {
        out_key.file_size = native_st.value().size;
        out_key.mtime_ns = native_st.value().mtime_ns;
    }

    keel::u8 probe[528]{};
    keel::usize probe_n = 0u;
    try {
        auto reader = out_rp.fs->openRead(out_rp.path.as_ref());
        if (reader) {
            if (out_key.file_size == 0u) {
                out_key.file_size = reader->size();
            }
            const auto rd = reader->read_at(0u, keel::MutByteRef(probe, sizeof(probe)));
            if (rd.is_ok()) {
                probe_n = rd.value();
            }
        }
    } catch (...) {
        err_out = keel::format("Failed to read data file '{}'", out_rp.path);
        return nullptr;
    }

    const keel::String ext_lower = lowercaseExtensionNoDot(out_rp.path.as_ref());
    const keel::ByteRef prefix(probe, probe_n);

    for (keel::usize i = 0u; i < drivers_.size(); ++i) {
        if (drivers_[i]->matchesFormat(ext_lower.as_ref(), prefix)) {
            return drivers_[i].get();
        }
    }

    err_out = keel::format("Unsupported data file format '{}'", keel::path_basename(out_rp.path.as_ref()));
    return nullptr;
}

void DataFileInspector::handleInspectPath(
    Engine& engine,
    const InspectPathRequest& req,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    FsContext::ResolvedPath rp;
    DataFileStatKey key;
    keel::String err;
    IDataFileInspectDriver* drv = resolveDriver(engine, req.root.target.as_ref(), rp, key, err);
    if (!drv) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    InspectPathResponse resp;
    if (!drv->inspectPath(engine, rp, key, req, resp, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    resp.read_only = true;
    auto f = encode_inspect_path_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void DataFileInspector::handleGetVarShape(
    Engine& engine,
    const VarShapeRequest& req,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    FsContext::ResolvedPath rp;
    DataFileStatKey key;
    keel::String err;
    IDataFileInspectDriver* drv = resolveDriver(engine, req.root.target.as_ref(), rp, key, err);
    if (!drv) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    VarShapeResponse resp;
    if (!drv->getVarShape(engine, rp, key, req, resp, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    auto f = encode_var_shape_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void DataFileInspector::handleGetVarTile(
    Engine& engine,
    const VarTileRequest& req,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    FsContext::ResolvedPath rp;
    DataFileStatKey key;
    keel::String err;
    IDataFileInspectDriver* drv = resolveDriver(engine, req.root.target.as_ref(), rp, key, err);
    if (!drv) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    VarTileResponse resp;
    if (!drv->getVarTile(engine, rp, key, req, resp, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::IoError), err.as_ref(), channel);
        return;
    }
    auto f = encode_var_tile_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void DataFileInspector::handleGetVarStats(
    Engine& engine,
    const VarStatsRequest& req,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    FsContext::ResolvedPath rp;
    DataFileStatKey key;
    keel::String err;
    IDataFileInspectDriver* drv = resolveDriver(engine, req.root.target.as_ref(), rp, key, err);
    if (!drv) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    VarStatsResponse resp;
    if (!drv->getVarStats(engine, rp, key, req, resp, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::IoError), err.as_ref(), channel);
        return;
    }
    auto f = encode_var_stats_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void DataFileInspector::handleGetSignalWindow(
    Engine& engine,
    const GetSignalWindowRequest& req,
    keel::u32 req_id,
    keel::ipc::IpcChannel& channel
) {
    FsContext::ResolvedPath rp;
    DataFileStatKey key;
    keel::String err;
    IDataFileInspectDriver* drv = resolveDriver(engine, req.root.target.as_ref(), rp, key, err);
    if (!drv) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::NotFound), err.as_ref(), channel);
        return;
    }
    GetSignalWindowResponse resp;
    if (!drv->getSignalWindow(engine, rp, key, req, resp, err)) {
        sendError(req_id, keel::as<keel::i32>(keel::ErrorCode::IoError), err.as_ref(), channel);
        return;
    }
    auto f = encode_get_signal_window_resp(req_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

ImportInspectedNodeResponse DataFileInspector::importNode(
    Engine& engine,
    const ImportInspectedNodeRequest& req
) {
    ImportInspectedNodeResponse resp;
    if (!req.root.isDataFile()) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Import requires a data file root");
        return resp;
    }

    FsContext::ResolvedPath rp;
    DataFileStatKey key;
    keel::String err;
    IDataFileInspectDriver* drv = resolveDriver(engine, req.root.target.as_ref(), rp, key, err);
    if (!drv) {
        resp.ok = false;
        resp.error_msg = keel::move(err);
        return resp;
    }
    keel::discard(drv->importNode(engine, rp, key, req, resp));
    return resp;
}

} // namespace numkit::ide
