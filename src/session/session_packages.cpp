// SPDX-License-Identifier: 0BSD
// src/session/session_packages.cpp — NKIP handlers for `.nkpkg` catalog, package actions, and lazy examples.

#include "session/session_state.hpp"

#include <keel/format.h>
#include <keel/fs.h>
#include <numkit/pkg.hpp>

namespace numkit::ide {

void IdeSession::Impl::onVfsSyncedPackages(keel::ipc::IpcChannel& channel) {
    if (initialAutoloadRestored_) {
        return;
    }
    pkg::PackageManager pm;
    const keel::String autoload_path = keel::path_join(pm.modulesDir(), "autoload.json");
    if (!keel::fs_is_file(autoload_path.as_ref())) {
        return;
    }
    initialAutoloadRestored_ = true;
    const auto prev_paths = snapshotEngineSearchPath();
    pm.restoreAutoloadPackages(engine_);
    lastSyncedPkgGen_ = pkg::PackageManager::mutationGeneration();
    refreshResolverSnapshot();
    pushSearchPathIfChanged(prev_paths.as_ref(), channel);
}

void IdeSession::Impl::handleGetPackagesCatalog(
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_get_packages_catalog_req(req.bytes());
    PackagesCatalogResponse resp;
    resp.host_platform = keel::String::from(pkg::PackageManager::currentPlatformTag());
    if (dec.is_err()) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Malformed GetPackagesCatalogReq");
        if (auto f = encode_packages_catalog_resp(req.request_id, resp); f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return;
    }

    pkg::PackageManager pm;
    resp.modules_dir = keel::path_normalize(pm.modulesDir());
    const auto pkgs = pm.queryCatalog(&engine_, dec.value().include_resources);
    const auto exs = pm.queryExamples(&engine_);

    resp.ok = true;
    resp.packages.reserve(pkgs.size());
    for (keel::usize i = 0u; i < pkgs.size(); ++i) {
        const pkg::CatalogPackageInfo& src = pkgs[i];
        WirePackageItem dst;
        dst.name = src.name.clone();
        dst.version = src.version.clone();
        dst.installed_version = src.installedVersion.clone();
        dst.description = src.description.clone();
        dst.author = src.author.clone();
        dst.license = src.license.clone();
        dst.readme = src.readme.clone();
        dst.platform = src.platform.clone();
        dst.archive_bytes = src.archiveBytes;
        dst.is_resource = (src.kind == pkg::PackageKind::Resource);
        dst.is_official = src.isOfficial;
        dst.is_installed = src.isInstalled;
        dst.is_loaded = src.isLoaded;
        dst.is_static_builtin = src.isStaticBuiltin;
        resp.packages.push_back(keel::move(dst));
    }

    resp.examples.reserve(exs.size());
    for (keel::usize i = 0u; i < exs.size(); ++i) {
        const pkg::ExampleEntry& src = exs[i];
        WireExampleItem dst;
        dst.package_name = src.packageName.clone();
        dst.domain = src.domain.clone();
        dst.rel_path = src.relPath.clone();
        dst.title = src.title.clone();
        dst.archive_bytes = src.archiveBytes;
        dst.is_installed = src.isInstalled;
        resp.examples.push_back(keel::move(dst));
    }

    if (auto f = encode_packages_catalog_resp(req.request_id, resp); f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

void IdeSession::Impl::handlePackageOp(
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_package_op_req(req.bytes());
    PackageOpResponse resp;
    if (dec.is_err()) {
        resp.ok = false;
        resp.error_msg = keel::String::from("Malformed PackageOpReq");
        if (auto f = encode_package_op_resp(req.request_id, resp); f.is_ok()) {
            keel::discard(channel.send(f.value()));
        }
        return;
    }

    const PackageOpRequest& oreq = dec.value();
    resp.op = oreq.op;
    resp.target = oreq.target.clone();

    const keel::String prev_cwd = engine_.cwd().clone();
    const auto prev_paths = snapshotEngineSearchPath();
    pkg::PackageManager pm;

    auto isSameOrSubpathPkg = [](keel::StringRef candidate, keel::StringRef boundary) -> bool {
        if (candidate.empty() || boundary.empty()) return false;
        keel::String nc = keel::path_normalize(candidate);
        keel::String nb = keel::path_normalize(boundary);
        while (nc.size() > 1u && nc.back() == '/') nc.pop_back();
        while (nb.size() > 1u && nb.back() == '/') nb.pop_back();
        if (keel::ascii_equals_ignore_case(nc.as_ref(), nb.as_ref())) return true;
        if (nc.size() <= nb.size()) return false;
        if (!keel::ascii_equals_ignore_case(nc.as_ref().substr(0u, nb.size()), nb.as_ref())) return false;
        return nb.back() == '/' || nc[nb.size()] == '/';
    };

    switch (oreq.op) {
    case WirePackageOp::Install: {
        const keel::i32 rc = pm.install(oreq.target.as_ref(), /*verbose=*/false);
        resp.ok = (rc == 0);
        if (resp.ok) {
            resp.status_msg = keel::format("Installed package '{}'.", oreq.target);
        } else {
            resp.error_msg = keel::format("Failed to install '{}'.", oreq.target);
        }
        break;
    }
    case WirePackageOp::InstallAndLoad: {
        const pkg::PackageTarget parsedTarget = pkg::PackageManager::resolveTarget(oreq.target.as_ref());
        const keel::i32 irc = pm.install(oreq.target.as_ref(), /*verbose=*/false);
        if (irc != 0) {
            resp.ok = false;
            resp.error_msg = keel::format("Failed to install '{}'.", oreq.target);
            break;
        }
        if (!parsedTarget.name.empty()) {
            const keel::i32 lrc = pm.load(parsedTarget.name.as_ref(), engine_);
            resp.ok = (lrc == 0);
            if (resp.ok) {
                resp.status_msg = keel::format("Installed and loaded '{}'.", parsedTarget.name);
            } else {
                resp.error_msg = keel::format("Installed '{}', but failed to load into session.", parsedTarget.name);
            }
        } else {
            resp.ok = true;
            resp.status_msg = keel::format("Installed '{}'.", oreq.target);
        }
        break;
    }
    case WirePackageOp::Load: {
        const keel::i32 rc = pm.load(oreq.target.as_ref(), engine_, oreq.secondary_arg.as_ref());
        resp.ok = (rc == 0);
        if (resp.ok) {
            resp.status_msg = keel::format("Loaded package '{}'.", oreq.target);
        } else {
            resp.error_msg = keel::format("Failed to load package '{}'.", oreq.target);
        }
        break;
    }
    case WirePackageOp::Remove: {
        const keel::String mods_dir = keel::path_normalize(pm.modulesDir());
        const keel::String pkg_dir = keel::path_normalize(keel::path_join(mods_dir.as_ref(), oreq.target.as_ref()));
        if (!engine_.cwd().empty() && !pkg_dir.empty() &&
            isSameOrSubpathPkg(engine_.cwd().as_ref(), pkg_dir.as_ref())) {
            keel::String fallback{};
            if (auto hd = keel::fs_home_dir(); hd.is_ok() && !hd.value().empty()) {
                const keel::String proj = keel::path_normalize(keel::path_join(hd.value().as_ref(), "projects").as_ref());
                if (keel::fs_is_dir(proj.as_ref()) && !isSameOrSubpathPkg(proj.as_ref(), pkg_dir.as_ref())) {
                    fallback = proj.clone();
                } else if (keel::fs_is_dir(hd.value().as_ref()) &&
                           !isSameOrSubpathPkg(hd.value().as_ref(), pkg_dir.as_ref())) {
                    fallback = keel::path_normalize(hd.value().as_ref());
                }
            }
            if (fallback.empty() && keel::fs_is_dir(mods_dir.as_ref()) &&
                !isSameOrSubpathPkg(mods_dir.as_ref(), pkg_dir.as_ref())) {
                fallback = mods_dir.clone();
            }
            if (!fallback.empty()) {
                engine_.setCwd(fallback.as_ref());
                keel::discard(keel::fs_set_current_dir(fallback.as_ref()));
            }
        }
        const keel::i32 rc = pm.remove(oreq.target.as_ref(), &engine_);
        resp.ok = (rc == 0);
        if (resp.ok) {
            resp.status_msg = keel::format("Removed package '{}'.", oreq.target);
        } else {
            resp.error_msg = keel::format("Failed to remove package '{}'.", oreq.target);
        }
        break;
    }
    case WirePackageOp::OpenExample: {
        const keel::String wsRoot = !oreq.workspace_root.empty()
            ? oreq.workspace_root.clone()
            : (!engine_.cwd().empty() ? engine_.cwd().clone() : keel::String::from("."));
        auto exRes = pm.openExample(
            oreq.target.as_ref(),
            oreq.secondary_arg.as_ref(),
            wsRoot.as_ref(),
            &engine_
        );
        if (exRes.is_ok()) {
            resp.ok = true;
            resp.opened_file_path = keel::move(exRes.value());
            resp.status_msg = keel::format("Prepared example '{}'.", oreq.secondary_arg);
        } else {
            resp.ok = false;
            resp.error_msg = keel::format("Failed to open example '{}/{}': {}",
                                          oreq.target, oreq.secondary_arg,
                                          keel::error_message(exRes.error()));
        }
        break;
    }
    }

    // Clean up temporary staging archives inside `~/.numkit/.staging` if used.
    if (oreq.target.as_ref().contains("/.numkit/.staging/") && keel::fs_is_file(oreq.target.as_ref())) {
        keel::discard(keel::fs_remove_all(oreq.target.as_ref()));
    }

    refreshResolverSnapshot();
    pushCwdIfChanged(prev_cwd.as_ref(), channel);
    pushSearchPathIfChanged(prev_paths.as_ref(), channel);
    pushVfsDeltaIfEnabled(channel);

    if (auto f = encode_package_op_resp(req.request_id, resp); f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

} // namespace numkit::ide
