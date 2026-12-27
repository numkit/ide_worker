#include "workspace/symbol_definition_internal.hpp"

#include "workspace/var_service.hpp"

#include <keel/algo.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/sync.h>
#include <keel/time.h>
#include <numkit/m_lang/parser.hpp>

namespace numkit::ide::symdef_detail {

void appendUniqueRoot(keel::Array<keel::String>& roots, keel::StringRef dir) {
    if (dir.empty()) {
        return;
    }
    const keel::String norm = keel::path_normalize(dir);
    for (keel::usize i = 0u; i < roots.size(); ++i) {
        if (samePathNormalized(roots[i].as_ref(), norm.as_ref())) {
            return;
        }
    }
    roots.push_back(norm.clone());
}

void appendUniqueRoots(keel::Array<keel::String>& roots, keel::ArrayRef<keel::String> more) {
    for (keel::usize i = 0u; i < more.size(); ++i) {
        appendUniqueRoot(roots, more[i].as_ref());
    }
}

[[nodiscard]] bool isAddpathOptionToken(keel::StringRef s) noexcept {
    return s == "-begin" || s == "-end" || s == "-frozen";
}

void appendSplitPathEntries(
    keel::StringRef raw,
    keel::StringRef base_dir,
    bool resolve_relative,
    keel::Array<keel::String>& out
) {
    if (raw.empty()) {
        return;
    }
    const bool split_colon = (keel::fs_path_list_sep() == ':');
    keel::usize start = 0u;
    while (start <= raw.size()) {
        keel::usize sep = raw.find(';', start);
        if (split_colon) {
            const keel::usize csep = raw.find(':', start);
            if (csep != keel::kInvalidIndex && (sep == keel::kInvalidIndex || csep < sep)) {
                sep = csep;
            }
        }
        const keel::StringRef part = (sep == keel::kInvalidIndex)
            ? raw.substr(start)
            : raw.substr(start, sep - start);
        if (!part.empty() && !isAddpathOptionToken(part)) {
            if (resolve_relative && !base_dir.empty() && !keel::path_is_absolute(part)) {
                out.push_back(keel::path_normalize(keel::path_join(base_dir, part).as_ref()));
            } else {
                out.push_back(keel::path_normalize(part));
            }
        }
        if (sep == keel::kInvalidIndex) {
            break;
        }
        start = sep + 1u;
    }
}

/// Evaluates static MATLAB path expressions (`mfilename('fullpath')`, `fileparts`, `fullfile`,
/// `genpath`, `pwd`, string vars) inside `ast` and appends `addpath(...)` directories to `io_dirs`.
void extractStaticAddpathDirs(
    const m_lang::ASTNode* ast,
    keel::StringRef script_file,
    keel::StringRef script_dir,
    keel::StringRef fallback_cwd,
    keel::Array<keel::String>& io_dirs
) {
    if (ast == nullptr) {
        return;
    }
    const keel::String base_dir = !script_dir.empty()
        ? keel::path_normalize(script_dir)
        : (!script_file.empty() && hasDirSeparator(script_file)
            ? keel::path_normalize(keel::path_dirname(script_file))
            : (!fallback_cwd.empty() ? keel::path_normalize(fallback_cwd) : keel::String{}));

    const keel::String mfile_fullpath = [&]() -> keel::String {
        keel::String joined;
        if (!script_file.empty() && hasDirSeparator(script_file)) {
            joined = keel::path_normalize(script_file);
        } else if (!base_dir.empty()) {
            const keel::StringRef fname = !script_file.empty() ? script_file : keel::StringRef("script.m");
            joined = keel::path_normalize(keel::path_join(base_dir.as_ref(), fname));
        } else {
            return {};
        }
        const keel::StringRef ext = keel::path_extension(joined.as_ref());
        if (!ext.empty() && (pathEqAscii(ext, ".m") || pathEqAscii(ext, ".nk"))) {
            return keel::String::from(joined.as_ref().substr(0u, joined.size() - ext.size()));
        }
        return joined;
    }();

    struct StaticStrVar {
        keel::String name{};
        keel::String val{};

        [[nodiscard]] StaticStrVar clone() const {
            return StaticStrVar{name.clone(), val.clone()};
        }
    };

    auto cloneVars = [](const keel::Array<StaticStrVar>& src) -> keel::Array<StaticStrVar> {
        keel::Array<StaticStrVar> dst;
        dst.reserve(src.size());
        for (keel::usize i = 0u; i < src.size(); ++i) {
            dst.push_back(src[i].clone());
        }
        return dst;
    };

    auto findVar = [](const keel::Array<StaticStrVar>& scope_vars, keel::StringRef name) noexcept -> keel::StringRef {
        for (keel::usize i = 0u; i < scope_vars.size(); ++i) {
            if (scope_vars[i].name.as_ref() == name) {
                return scope_vars[i].val.as_ref();
            }
        }
        return {};
    };

    auto setVar = [](keel::Array<StaticStrVar>& scope_vars, keel::StringRef name, keel::StringRef val, bool keep_if_nonempty) {
        if (name.empty() || val.empty()) {
            return;
        }
        for (keel::usize i = 0u; i < scope_vars.size(); ++i) {
            if (scope_vars[i].name.as_ref() == name) {
                if (!keep_if_nonempty || scope_vars[i].val.empty()) {
                    scope_vars[i].val = keel::String::from(val);
                }
                return;
            }
        }
        if (scope_vars.size() < 32u) {
            scope_vars.push_back(StaticStrVar{keel::String::from(name), keel::String::from(val)});
        }
    };

    const keel::StringRef native_pathsep = (keel::fs_path_list_sep() == ';') ? ";" : ":";

    auto evalExpr = [&](
        auto& self,
        const m_lang::ASTNode* node,
        const keel::Array<StaticStrVar>& scope_vars,
        keel::Array<keel::String>& out,
        keel::u32 depth
    ) -> void {
        if (node == nullptr || depth >= 16u) {
            return;
        }
        switch (node->type) {
        case NodeType::STRING_LITERAL:
        case NodeType::DQSTRING_LITERAL:
            appendSplitPathEntries(node->strValue.as_ref(), {}, false, out);
            return;

        case NodeType::IDENTIFIER: {
            const keel::StringRef id = node->strValue.as_ref();
            if (id == "pwd" || id == "cd") {
                if (!base_dir.empty()) {
                    out.push_back(base_dir.clone());
                }
            } else if (id == "filesep") {
                out.push_back(keel::String::from("/"));
            } else if (id == "pathsep") {
                out.push_back(keel::String::from(native_pathsep));
            } else if (id == "mfilename") {
                if (!script_file.empty()) {
                    out.push_back(stripExtensionStem(script_file));
                }
            } else {
                const keel::StringRef bound = findVar(scope_vars, id);
                if (!bound.empty()) {
                    appendSplitPathEntries(bound, {}, false, out);
                }
            }
            return;
        }

        case NodeType::CELL_INDEX: {
            if (node->children.size() == 2u &&
                node->children[0u] && node->children[0u]->type == NodeType::IDENTIFIER &&
                node->children[1u] && node->children[1u]->type == NodeType::NUMBER_LITERAL &&
                node->children[1u]->numValue == 1.0) {
                const keel::StringRef bound = findVar(scope_vars, node->children[0u]->strValue.as_ref());
                if (!bound.empty()) {
                    appendSplitPathEntries(bound, {}, false, out);
                }
            }
            return;
        }

        case NodeType::MATRIX_LITERAL: {
            if (node->children.size() == 1u && node->children[0u]) {
                const m_lang::ASTNode* row = node->children[0u].get();
                keel::String combined;
                bool ok = !row->children.empty();
                for (keel::usize i = 0u; i < row->children.size(); ++i) {
                    keel::Array<keel::String> piece;
                    self(self, row->children[i].get(), scope_vars, piece, depth + 1u);
                    if (piece.size() != 1u) {
                        ok = false;
                        break;
                    }
                    combined.append(piece[0u].as_ref());
                }
                if (ok && !combined.empty()) {
                    out.push_back(keel::path_normalize(combined.as_ref()));
                }
            }
            return;
        }

        case NodeType::BINARY_OP: {
            if (node->strValue == "+" && node->children.size() >= 2u) {
                keel::Array<keel::String> lhs, rhs;
                self(self, node->children[0u].get(), scope_vars, lhs, depth + 1u);
                self(self, node->children[1u].get(), scope_vars, rhs, depth + 1u);
                if (lhs.size() == 1u && rhs.size() == 1u) {
                    keel::String joined = lhs[0u].clone();
                    joined.append(rhs[0u].as_ref());
                    out.push_back(keel::path_normalize(joined.as_ref()));
                }
            }
            return;
        }

        case NodeType::CALL: {
            if (node->children.empty() || !node->children[0u] || node->children[0u]->type != NodeType::IDENTIFIER) {
                return;
            }
            const keel::StringRef fn = node->children[0u]->strValue.as_ref();
            if (fn == "mfilename") {
                if (node->children.size() >= 2u && node->children[1u] &&
                    (node->children[1u]->type == NodeType::STRING_LITERAL || node->children[1u]->type == NodeType::DQSTRING_LITERAL) &&
                    pathEqAscii(node->children[1u]->strValue.as_ref(), "fullpath")) {
                    if (!mfile_fullpath.empty()) {
                        out.push_back(mfile_fullpath.clone());
                    }
                } else if (!script_file.empty()) {
                    out.push_back(stripExtensionStem(script_file));
                }
                return;
            }
            if (fn == "pwd") {
                if (!base_dir.empty()) {
                    out.push_back(base_dir.clone());
                }
                return;
            }
            if (fn == "filesep") {
                out.push_back(keel::String::from("/"));
                return;
            }
            if (fn == "pathsep") {
                out.push_back(keel::String::from(native_pathsep));
                return;
            }
            if (fn == "fileparts") {
                if (node->children.size() >= 2u) {
                    keel::Array<keel::String> inner;
                    self(self, node->children[1u].get(), scope_vars, inner, depth + 1u);
                    if (!inner.empty() && !inner[0u].empty()) {
                        const keel::StringRef dir = keel::path_dirname(inner[0u].as_ref());
                        if (!dir.empty()) {
                            out.push_back(keel::path_normalize(dir));
                        }
                    }
                }
                return;
            }
            if (fn == "fullfile") {
                keel::String acc;
                bool ok = node->children.size() >= 2u;
                for (keel::usize i = 1u; i < node->children.size(); ++i) {
                    keel::Array<keel::String> seg;
                    self(self, node->children[i].get(), scope_vars, seg, depth + 1u);
                    if (seg.size() != 1u || seg[0u].empty()) {
                        ok = false;
                        break;
                    }
                    acc = acc.empty() ? seg[0u].clone() : keel::path_join(acc.as_ref(), seg[0u].as_ref());
                }
                if (ok && !acc.empty()) {
                    out.push_back(keel::path_normalize(acc.as_ref()));
                }
                return;
            }
            if (fn == "genpath") {
                keel::Array<keel::String> roots;
                if (node->children.size() >= 2u) {
                    self(self, node->children[1u].get(), scope_vars, roots, depth + 1u);
                } else if (!base_dir.empty()) {
                    roots.push_back(base_dir.clone());
                }
                for (keel::usize i = 0u; i < roots.size(); ++i) {
                    const keel::String resolved = (!base_dir.empty() && !keel::path_is_absolute(roots[i].as_ref()))
                        ? keel::path_normalize(keel::path_join(base_dir.as_ref(), roots[i].as_ref()).as_ref())
                        : keel::path_normalize(roots[i].as_ref());
                    collectMatlabGenpathDirsCached(resolved.as_ref(), out);
                }
                return;
            }
            return;
        }

        default:
            return;
        }
    };

    auto pushAddpathDirs = [&](keel::ArrayRef<keel::String> dirs) {
        for (keel::usize i = 0u; i < dirs.size(); ++i) {
            const keel::StringRef d = dirs[i].as_ref();
            if (d.empty() || isAddpathOptionToken(d)) {
                continue;
            }
            if (!base_dir.empty() && !keel::path_is_absolute(d)) {
                appendUniqueRoot(io_dirs, keel::path_join(base_dir.as_ref(), d).as_ref());
            } else {
                appendUniqueRoot(io_dirs, d);
            }
        }
    };

    auto collectLoopStringItems = [&](
        const m_lang::ASTNode* range_expr,
        const keel::Array<StaticStrVar>& scope_vars,
        keel::Array<keel::String>& out_items
    ) {
        if (range_expr == nullptr) {
            return;
        }
        const bool is_cell = (range_expr->type == NodeType::CELL_LITERAL);
        const bool is_mat = (range_expr->type == NodeType::MATRIX_LITERAL);
        if (!is_cell && !is_mat) {
            return;
        }
        constexpr keel::usize kMaxLoopItems = 16u;
        auto pushElem = [&](const m_lang::ASTNode* elem) {
            if (elem == nullptr || out_items.size() >= kMaxLoopItems) {
                return;
            }
            if (is_mat && elem->type != NodeType::DQSTRING_LITERAL) {
                return;
            }
            keel::Array<keel::String> vals;
            evalExpr(evalExpr, elem, scope_vars, vals, 0u);
            if (vals.size() == 1u && !vals[0u].empty()) {
                out_items.push_back(keel::move(vals[0u]));
            }
        };
        for (keel::usize r = 0u; r < range_expr->children.size() && out_items.size() < kMaxLoopItems; ++r) {
            const m_lang::ASTNode* row = range_expr->children[r].get();
            if (row == nullptr) {
                continue;
            }
            if (row->type == NodeType::BLOCK) {
                for (keel::usize c = 0u; c < row->children.size() && out_items.size() < kMaxLoopItems; ++c) {
                    pushElem(row->children[c].get());
                }
            } else {
                pushElem(row);
            }
        }
    };

    auto walkStmts = [&](
        auto& self,
        const m_lang::ASTNode* node,
        keel::Array<StaticStrVar>& scope_vars,
        bool in_conditional,
        bool inside_function
    ) -> void {
        if (node == nullptr) {
            return;
        }
        switch (node->type) {
        case NodeType::FUNCTION_DEF: {
            keel::Array<StaticStrVar> fn_vars = inside_function ? cloneVars(scope_vars) : keel::Array<StaticStrVar>{};
            for (keel::usize i = 0u; i < node->children.size(); ++i) {
                self(self, node->children[i].get(), fn_vars, false, true);
            }
            return;
        }

        case NodeType::CLASSDEF_DEF:
            for (keel::usize i = 0u; i < node->children.size(); ++i) {
                const m_lang::ASTNode* ch = node->children[i].get();
                if (ch != nullptr && ch->type == NodeType::FUNCTION_DEF) {
                    keel::Array<StaticStrVar> fn_vars;
                    self(self, ch, fn_vars, false, true);
                }
            }
            return;

        case NodeType::BLOCK:
            for (keel::usize i = 0u; i < node->children.size(); ++i) {
                self(self, node->children[i].get(), scope_vars, in_conditional, inside_function);
            }
            return;

        case NodeType::EXPR_STMT:
            if (!node->children.empty()) {
                self(self, node->children[0u].get(), scope_vars, in_conditional, inside_function);
            }
            return;

        case NodeType::ASSIGN:
            if (node->children.size() >= 2u && node->children[0u] &&
                node->children[0u]->type == NodeType::IDENTIFIER) {
                keel::Array<keel::String> vals;
                evalExpr(evalExpr, node->children[1u].get(), scope_vars, vals, 0u);
                if (vals.size() == 1u && !vals[0u].empty()) {
                    setVar(scope_vars, node->children[0u]->strValue.as_ref(), vals[0u].as_ref(), in_conditional);
                }
            }
            return;

        case NodeType::MULTI_ASSIGN:
            if (!node->returnNames.empty() && !node->children.empty() &&
                node->children[0u] && node->children[0u]->type == NodeType::CALL &&
                !node->children[0u]->children.empty() && node->children[0u]->children[0u] &&
                node->children[0u]->children[0u]->type == NodeType::IDENTIFIER &&
                node->children[0u]->children[0u]->strValue == "fileparts") {
                keel::Array<keel::String> vals;
                evalExpr(evalExpr, node->children[0u].get(), scope_vars, vals, 0u);
                if (vals.size() == 1u && !vals[0u].empty()) {
                    setVar(scope_vars, node->returnNames[0u].as_ref(), vals[0u].as_ref(), in_conditional);
                }
            }
            return;

        case NodeType::CALL:
            if (!node->children.empty() && node->children[0u] &&
                node->children[0u]->type == NodeType::IDENTIFIER &&
                node->children[0u]->strValue == "addpath") {
                for (keel::usize a = 1u; a < node->children.size(); ++a) {
                    keel::Array<keel::String> dirs;
                    evalExpr(evalExpr, node->children[a].get(), scope_vars, dirs, 0u);
                    pushAddpathDirs(dirs.as_ref());
                }
            }
            return;

        case NodeType::COMMAND_CALL:
            if (node->strValue == "addpath") {
                for (keel::usize a = 0u; a < node->children.size(); ++a) {
                    if (!node->children[a]) {
                        continue;
                    }
                    keel::Array<keel::String> dirs;
                    appendSplitPathEntries(node->children[a]->strValue.as_ref(), {}, false, dirs);
                    pushAddpathDirs(dirs.as_ref());
                }
            }
            return;

        case NodeType::IF_STMT:
        case NodeType::SWITCH_STMT:
            for (keel::usize i = 0u; i < node->branches.size(); ++i) {
                self(self, node->branches[i].body.get(), scope_vars, true, inside_function);
            }
            self(self, node->elseBranch.get(), scope_vars, true, inside_function);
            return;

        case NodeType::WHILE_STMT:
            for (keel::usize i = 1u; i < node->children.size(); ++i) {
                self(self, node->children[i].get(), scope_vars, true, inside_function);
            }
            return;

        case NodeType::FOR_STMT:
            if (node->children.size() >= 2u) {
                keel::Array<keel::String> loop_items;
                collectLoopStringItems(node->children[0u].get(), scope_vars, loop_items);
                if (!loop_items.empty() && !node->strValue.empty()) {
                    for (keel::usize i = 0u; i < loop_items.size(); ++i) {
                        keel::Array<StaticStrVar> iter_vars = cloneVars(scope_vars);
                        setVar(iter_vars, node->strValue.as_ref(), loop_items[i].as_ref(), /*keep_if_nonempty=*/false);
                        self(self, node->children[1u].get(), iter_vars, false, inside_function);
                    }
                } else {
                    self(self, node->children[1u].get(), scope_vars, true, inside_function);
                }
            }
            return;

        case NodeType::TRY_STMT:
            for (keel::usize i = 0u; i < node->children.size(); ++i) {
                self(self, node->children[i].get(), scope_vars, true, inside_function);
            }
            return;

        default:
            return;
        }
    };

    keel::Array<StaticStrVar> top_vars;
    walkStmts(walkStmts, ast, top_vars, false, false);
}

[[nodiscard]] bool tryOpenRelPathInRoots(
    keel::ArrayRef<keel::String> roots,
    keel::StringRef rel_path,
    bool check_private_first,
    keel::StringRef stem_for_private,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    FileCandidate& out
) {
    if (check_private_first && !roots.empty() && !stem_for_private.empty()) {
        const keel::String priv_rel = keel::format("private/{}.m", stem_for_private);
        const keel::String cand = keel::path_normalize(keel::path_join(roots[0u].as_ref(), priv_rel.as_ref()));
        if (findSourceFileContent(cand.as_ref(), dirty_buffers, out.content)) {
            out.path = cand.clone();
            return true;
        }
    }
    for (keel::usize i = 0u; i < roots.size(); ++i) {
        const keel::String cand = keel::path_normalize(keel::path_join(roots[i].as_ref(), rel_path));
        if (findSourceFileContent(cand.as_ref(), dirty_buffers, out.content)) {
            out.path = cand.clone();
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool findExternalMFile(
    keel::StringRef stem,
    keel::ArrayRef<keel::String> roots,
    bool check_private_in_first_root,
    keel::ArrayRef<WireOpenBuffer> open_buffers,
    bool check_dirty_or_untitled_tabs,
    bool check_clean_saved_tabs,
    FileCandidate& out
) {
    if (stem.empty()) {
        return false;
    }
    const keel::String plain_rel = keel::format("{}.m", stem);
    if (tryOpenRelPathInRoots(roots, plain_rel.as_ref(), check_private_in_first_root, stem, open_buffers, out)) {
        return true;
    }
    const keel::String cls_rel = keel::format("@{}/{}.m", stem, stem);
    if (tryOpenRelPathInRoots(roots, cls_rel.as_ref(), false, {}, open_buffers, out)) {
        return true;
    }

    if (check_dirty_or_untitled_tabs || check_clean_saved_tabs) {
        for (keel::usize i = 0u; i < open_buffers.size(); ++i) {
            const WireOpenBuffer& buf = open_buffers[i];
            const bool is_dirty_or_untitled = buf.is_dirty || buf.file_path.empty();
            if (is_dirty_or_untitled && !check_dirty_or_untitled_tabs) {
                continue;
            }
            if (!is_dirty_or_untitled && !check_clean_saved_tabs) {
                continue;
            }
            const keel::StringRef id_str = !buf.file_path.empty() ? buf.file_path.as_ref() : buf.title.as_ref();
            if (id_str.empty()) {
                continue;
            }
            const keel::String buf_stem = stripExtensionStem(id_str);
            if (pathEqAscii(buf_stem.as_ref(), stem)) {
                out.path = keel::String::from(id_str);
                out.content = buf.code.clone();
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] keel::String buildPackageRelDir(keel::ArrayRef<keel::String> pkg_segments) {
    keel::String out;
    for (keel::usize i = 0u; i < pkg_segments.size(); ++i) {
        if (!out.empty()) {
            out.push_back('/');
        }
        out.push_back('+');
        out.append(pkg_segments[i].as_ref());
    }
    return out;
}


} // namespace numkit::ide::symdef_detail
