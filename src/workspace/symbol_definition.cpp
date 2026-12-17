#include "workspace/symbol_definition.hpp"

#include "workspace/var_service.hpp"

#include <keel/algo.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/sync.h>
#include <keel/time.h>
#include <numkit/engine/ast.hpp>
#include <numkit/engine/lexer.hpp>
#include <numkit/engine/parser.hpp>

namespace numkit::ide {

SymbolResolverSnapshot SymbolResolverSnapshot::clone() const {
    SymbolResolverSnapshot out;
    out.cwd = cwd.clone();
    out.search_paths.reserve(search_paths.size());
    for (keel::usize i = 0u; i < search_paths.size(); ++i) {
        out.search_paths.push_back(search_paths[i].clone());
    }
    out.sorted_builtins.reserve(sorted_builtins.size());
    for (keel::usize i = 0u; i < sorted_builtins.size(); ++i) {
        out.sorted_builtins.push_back(sorted_builtins[i].clone());
    }
    return out;
}

SymbolResolverSnapshot buildSymbolResolverSnapshot(
    const Engine& engine,
    const SymbolResolverSnapshot* prev
) {
    keel::discard(prev);
    SymbolResolverSnapshot snap;
    snap.cwd = engine.cwd().clone();
    const auto& paths = engine.path();
    snap.search_paths.reserve(paths.size());
    for (keel::usize i = 0u; i < paths.size(); ++i) {
        snap.search_paths.push_back(paths[i].clone());
    }

    const auto& short_idx = engine.shortNameIndex();
    keel::Array<keel::String> names;
    names.reserve(short_idx.size() * 2u);
    for (const auto& kv : short_idx) {
        if (!kv.key.empty()) {
            names.push_back(kv.key.clone());
        }
        for (keel::usize i = 0u; i < kv.value.size(); ++i) {
            if (!kv.value[i].empty()) {
                names.push_back(kv.value[i].clone());
            }
        }
    }
    if (!names.empty()) {
        keel::sort(names.begin(), names.end(), [](const keel::String& a, const keel::String& b) {
            return a.as_ref() < b.as_ref();
        });
        snap.sorted_builtins.reserve(names.size());
        for (keel::usize i = 0u; i < names.size(); ++i) {
            if (snap.sorted_builtins.empty() || snap.sorted_builtins.back() != names[i]) {
                snap.sorted_builtins.push_back(keel::move(names[i]));
            }
        }
    }
    return snap;
}

namespace {

[[nodiscard]] bool pathEqAscii(keel::StringRef a, keel::StringRef b) noexcept {
#ifdef _WIN32
    return a.equals_ignore_ascii_case(b);
#else
    return a == b;
#endif
}

[[nodiscard]] bool shouldSkipGenpathSubdir(keel::StringRef name) noexcept {
    if (name.empty()) {
        return true;
    }
    if (name[0u] == '.' || name[0u] == '+' || name[0u] == '@') {
        return true;
    }
    return pathEqAscii(name, "private") ||
           pathEqAscii(name, "node_modules") ||
           pathEqAscii(name, "__pycache__") ||
           pathEqAscii(name, "build") ||
           pathEqAscii(name, "out");
}

[[nodiscard]] keel::String stripTrailingSlashesKeepRoot(keel::StringRef norm) {
    keel::String out = keel::String::from(norm);
    while (out.size() > 1u && out.back() == '/') {
        if (out.size() == 3u && out[1u] == ':') {
            break;
        }
        out.pop_back();
    }
    return out;
}

} // namespace

bool isSameOrSubpathNormalized(keel::StringRef parent_dir, keel::StringRef candidate_dir) {
    if (parent_dir.empty() || candidate_dir.empty()) {
        return false;
    }
    const keel::String np = stripTrailingSlashesKeepRoot(keel::path_normalize(parent_dir).as_ref());
    const keel::String nc = stripTrailingSlashesKeepRoot(keel::path_normalize(candidate_dir).as_ref());
    if (pathEqAscii(np.as_ref(), nc.as_ref())) {
        return true;
    }
    if (nc.size() <= np.size()) {
        return false;
    }
    const keel::StringRef prefix = nc.as_ref().substr(0u, np.size());
    if (!pathEqAscii(prefix, np.as_ref())) {
        return false;
    }
    if (!np.empty() && np.back() == '/') {
        return true;
    }
    return nc[np.size()] == '/';
}

void collectMatlabGenpathDirs(
    keel::StringRef root_dir,
    keel::Array<keel::String>& out_dirs,
    keel::u32 max_depth,
    keel::usize max_dirs
) {
    if (root_dir.empty() || out_dirs.size() >= max_dirs) {
        return;
    }
    const keel::String root_norm = keel::path_normalize(root_dir);
    if (!keel::fs_is_dir(root_norm.as_ref())) {
        return;
    }

    auto pushUniqueDir = [&](keel::StringRef p) -> bool {
        if (out_dirs.size() >= max_dirs) {
            return false;
        }
        for (keel::usize i = 0u; i < out_dirs.size(); ++i) {
            const keel::String a = stripTrailingSlashesKeepRoot(out_dirs[i].as_ref());
            const keel::String b = stripTrailingSlashesKeepRoot(p);
            if (pathEqAscii(a.as_ref(), b.as_ref())) {
                return true;
            }
        }
        out_dirs.push_back(keel::String::from(p));
        return out_dirs.size() < max_dirs;
    };

    auto walk = [&](auto& self, keel::StringRef dir, keel::u32 depth) -> void {
        if (!pushUniqueDir(dir) || depth >= max_depth) {
            return;
        }
        keel::Array<keel::String> children;
        keel::discard(keel::fs_read_dir(dir, [&](const keel::DirEntry& e) {
            if (!e.is_dir || shouldSkipGenpathSubdir(e.name)) {
                return true;
            }
            children.push_back(keel::path_normalize(e.full_path));
            return children.size() < max_dirs;
        }));
        if (!children.empty()) {
            keel::sort(children.begin(), children.end(), [](const keel::String& a, const keel::String& b) {
                return a.as_ref() < b.as_ref();
            });
            for (keel::usize i = 0u; i < children.size() && out_dirs.size() < max_dirs; ++i) {
                self(self, children[i].as_ref(), depth + 1u);
            }
        }
    };

    walk(walk, root_norm.as_ref(), 0u);
}

namespace {

struct GenpathCacheEntry {
    keel::String root_norm{};
    keel::u32 max_depth = 0u;
    keel::usize max_dirs = 0u;
    keel::i64 root_mtime_ns = 0;
    keel::u64 cached_at_ns = 0ULL;
    keel::Array<keel::String> dirs{};
};

constexpr keel::usize kGenpathCacheCap = 8u;
constexpr keel::u64 kGenpathCacheTtlNs = 1500ULL * 1000000ULL;

keel::Mutex g_genpathCacheMutex;
keel::Array<GenpathCacheEntry> g_genpathCache;

void appendUniqueDirs(keel::Array<keel::String>& out_dirs, keel::ArrayRef<keel::String> more, keel::usize max_dirs) {
    for (keel::usize i = 0u; i < more.size() && out_dirs.size() < max_dirs; ++i) {
        const keel::String b = stripTrailingSlashesKeepRoot(more[i].as_ref());
        bool dup = false;
        for (keel::usize j = 0u; j < out_dirs.size(); ++j) {
            const keel::String a = stripTrailingSlashesKeepRoot(out_dirs[j].as_ref());
            if (pathEqAscii(a.as_ref(), b.as_ref())) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out_dirs.push_back(more[i].clone());
        }
    }
}

} // namespace

void invalidateMatlabGenpathCache() noexcept {
    keel::LockGuard<keel::Mutex> lock(g_genpathCacheMutex);
    g_genpathCache.clear();
}

void collectMatlabGenpathDirsCached(
    keel::StringRef root_dir,
    keel::Array<keel::String>& out_dirs,
    keel::u32 max_depth,
    keel::usize max_dirs
) {
    if (root_dir.empty() || out_dirs.size() >= max_dirs) {
        return;
    }
    const keel::String root_norm = stripTrailingSlashesKeepRoot(keel::path_normalize(root_dir).as_ref());
    const auto st = keel::fs_stat(root_norm.as_ref());
    if (!st.is_ok() || !st.value().is_dir) {
        return;
    }
    const keel::i64 mtime_ns = st.value().mtime_ns;
    const keel::u64 now_ns = keel::monotonic_ns();

    {
        keel::LockGuard<keel::Mutex> lock(g_genpathCacheMutex);
        for (keel::usize i = 0u; i < g_genpathCache.size(); ++i) {
            const GenpathCacheEntry& e = g_genpathCache[i];
            if (pathEqAscii(e.root_norm.as_ref(), root_norm.as_ref()) &&
                e.max_depth == max_depth &&
                e.max_dirs == max_dirs &&
                e.root_mtime_ns == mtime_ns &&
                now_ns >= e.cached_at_ns &&
                (now_ns - e.cached_at_ns) <= kGenpathCacheTtlNs) {
                appendUniqueDirs(out_dirs, e.dirs.as_ref(), max_dirs);
                return;
            }
        }
    }

    keel::Array<keel::String> fresh;
    collectMatlabGenpathDirs(root_norm.as_ref(), fresh, max_depth, max_dirs);
    const keel::u64 store_ns = keel::monotonic_ns();

    {
        keel::LockGuard<keel::Mutex> lock(g_genpathCacheMutex);
        keel::usize slot = keel::kInvalidIndex;
        keel::usize oldest_slot = 0u;
        keel::u64 oldest_ns = ~0ULL;
        for (keel::usize i = 0u; i < g_genpathCache.size(); ++i) {
            const GenpathCacheEntry& e = g_genpathCache[i];
            if (pathEqAscii(e.root_norm.as_ref(), root_norm.as_ref()) &&
                e.max_depth == max_depth &&
                e.max_dirs == max_dirs) {
                slot = i;
                break;
            }
            if (e.cached_at_ns < oldest_ns) {
                oldest_ns = e.cached_at_ns;
                oldest_slot = i;
            }
        }
        GenpathCacheEntry entry;
        entry.root_norm = root_norm.clone();
        entry.max_depth = max_depth;
        entry.max_dirs = max_dirs;
        entry.root_mtime_ns = mtime_ns;
        entry.cached_at_ns = store_ns;
        entry.dirs.reserve(fresh.size());
        for (keel::usize i = 0u; i < fresh.size(); ++i) {
            entry.dirs.push_back(fresh[i].clone());
        }
        if (slot != keel::kInvalidIndex) {
            g_genpathCache[slot] = keel::move(entry);
        } else if (g_genpathCache.size() < kGenpathCacheCap) {
            g_genpathCache.push_back(keel::move(entry));
        } else {
            g_genpathCache[oldest_slot] = keel::move(entry);
        }
    }

    appendUniqueDirs(out_dirs, fresh.as_ref(), max_dirs);
}

namespace {

[[nodiscard]] bool isBuiltinSymbol(const SymbolResolverSnapshot& snap, keel::StringRef sym) noexcept {
    if (sym.empty() || snap.sorted_builtins.empty()) {
        return false;
    }
    return keel::binary_search(
        snap.sorted_builtins.begin(),
        snap.sorted_builtins.end(),
        sym,
        [](keel::StringRef a, keel::StringRef b) {
            return a < b;
        }
    );
}

[[nodiscard]] bool isIdentCharAscii(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

[[nodiscard]] bool isValidIdentName(keel::StringRef s) noexcept {
    if (s.empty()) {
        return false;
    }
    const char c0 = s[0u];
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_')) {
        return false;
    }
    for (keel::usize i = 1u; i < s.size(); ++i) {
        if (!isIdentCharAscii(s[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool hasDirSeparator(keel::StringRef p) noexcept {
    for (keel::usize i = 0u; i < p.size(); ++i) {
        if (p[i] == '/' || p[i] == '\\') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool samePathNormalized(keel::StringRef a, keel::StringRef b) {
    if (a.empty() || b.empty()) {
        return false;
    }
    const keel::String na = stripTrailingSlashesKeepRoot(keel::path_normalize(a).as_ref());
    const keel::String nb = stripTrailingSlashesKeepRoot(keel::path_normalize(b).as_ref());
    return pathEqAscii(na.as_ref(), nb.as_ref());
}

[[nodiscard]] keel::String stripExtensionStem(keel::StringRef path_or_name) {
    const keel::StringRef base = keel::path_basename(path_or_name);
    const keel::usize dot = base.rfind('.');
    if (dot != keel::kInvalidIndex && dot > 0u) {
        return keel::String::from(base.substr(0u, dot));
    }
    return keel::String::from(base);
}

[[nodiscard]] keel::Array<Token> tokenizeSafe(keel::StringRef src) {
    try {
        Lexer lex(src);
        return lex.tokenize();
    } catch (...) {
        return {};
    }
}

[[nodiscard]] ASTNodePtr parseTokensSafe(keel::ArrayRef<Token> raw_tokens, bool allow_prefix_recovery) {
    if (raw_tokens.empty()) {
        return nullptr;
    }
    try {
        Parser p(raw_tokens);
        return p.parse();
    } catch (...) {
    }
    if (!allow_prefix_recovery) {
        return nullptr;
    }

    // Retry truncating after earlier top-level newline boundaries so broken lines near the
    // end of the buffer do not wipe out earlier function/variable declarations.
    keel::Array<keel::usize> nl_ends;
    for (keel::usize i = 0u; i < raw_tokens.size(); ++i) {
        if (raw_tokens[i].type == TokenType::NEWLINE) {
            nl_ends.push_back(i + 1u);
        }
    }
    keel::usize checked = 0u;
    for (keel::usize k = nl_ends.size(); k > 0u && checked < 24u; --k, ++checked) {
        const keel::usize prefix_len = nl_ends[k - 1u];
        if (prefix_len == 0u || prefix_len >= raw_tokens.size()) {
            continue;
        }
        keel::Array<Token> sub;
        sub.reserve(prefix_len + 1u);
        for (keel::usize i = 0u; i < prefix_len; ++i) {
            sub.push_back(raw_tokens[i].clone());
        }
        Token eof_tok;
        eof_tok.type = TokenType::END_OF_INPUT;
        eof_tok.line = raw_tokens[prefix_len - 1u].line;
        eof_tok.col = raw_tokens[prefix_len - 1u].endCol;
        eof_tok.endLine = eof_tok.line;
        eof_tok.endCol = eof_tok.col;
        sub.push_back(keel::move(eof_tok));
        try {
            Parser p(keel::move(sub));
            ASTNodePtr ast = p.parse();
            if (ast) {
                return ast;
            }
        } catch (...) {
        }
    }
    return nullptr;
}

[[nodiscard]] bool findSourceFileContent(
    keel::StringRef file_path,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    keel::String& out_content,
    bool* out_from_dirty = nullptr
) {
    if (out_from_dirty != nullptr) {
        *out_from_dirty = false;
    }
    for (keel::usize i = 0u; i < dirty_buffers.size(); ++i) {
        const WireOpenBuffer& buf = dirty_buffers[i];
        if (!buf.file_path.empty() && buf.is_dirty && samePathNormalized(buf.file_path.as_ref(), file_path)) {
            out_content = buf.code.clone();
            if (out_from_dirty != nullptr) {
                *out_from_dirty = true;
            }
            return true;
        }
        if (buf.file_path.empty() && !buf.title.empty() && !hasDirSeparator(file_path)) {
            if (samePathNormalized(buf.title.as_ref(), file_path)) {
                out_content = buf.code.clone();
                if (out_from_dirty != nullptr) {
                    *out_from_dirty = true;
                }
                return true;
            }
        }
    }
    if (keel::fs_is_file(file_path)) {
        auto read_res = keel::fs_read_text(file_path);
        if (read_res.is_ok()) {
            out_content = keel::move(read_res.value());
            return true;
        }
    }
    return false;
}

struct FileCandidate {
    keel::String path{};
    keel::String content{};
};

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
    const ASTNode* ast,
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
        const ASTNode* node,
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
                const ASTNode* row = node->children[0u].get();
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
        const ASTNode* range_expr,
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
        auto pushElem = [&](const ASTNode* elem) {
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
            const ASTNode* row = range_expr->children[r].get();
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
        const ASTNode* node,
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
                const ASTNode* ch = node->children[i].get();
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

struct LineCol {
    keel::u32 line = 0u;
    keel::u32 col = 0u;
    [[nodiscard]] bool valid() const noexcept { return line > 0u && col > 0u; }
};

[[nodiscard]] LineCol findTokenIdentInRange(
    keel::ArrayRef<Token> tokens,
    keel::StringRef name,
    keel::i32 start_line,
    keel::i32 end_line,
    keel::i32 after_line = 0,
    keel::i32 after_col = 0
) noexcept {
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const Token& tok = tokens[i];
        if (tok.line < start_line) {
            continue;
        }
        if (end_line > 0 && tok.line > end_line) {
            break;
        }
        if (tok.line < after_line || (tok.line == after_line && tok.col < after_col)) {
            continue;
        }
        if (tok.type == TokenType::IDENTIFIER && tok.value.as_ref() == name) {
            return LineCol{keel::as<keel::u32>(tok.line), keel::as<keel::u32>(tok.col)};
        }
    }
    return {};
}

[[nodiscard]] LineCol findFunctionNamePosInHeader(
    keel::ArrayRef<Token> tokens,
    const ASTNode* fn
) noexcept {
    if (fn == nullptr || fn->type != NodeType::FUNCTION_DEF) {
        return {};
    }
    keel::StringRef lookup_name = fn->strValue.as_ref();
    if (lookup_name.starts_with("get.") || lookup_name.starts_with("set.")) {
        lookup_name = lookup_name.substr(4u);
    }
    if (lookup_name.empty()) {
        return {};
    }

    // Locate the `function` keyword at or near fn->line (or method start).
    keel::usize idx = 0u;
    while (idx < tokens.size() && tokens[idx].line < fn->line) {
        ++idx;
    }
    while (idx < tokens.size() && tokens[idx].line <= fn->line + 1) {
        if (tokens[idx].type == TokenType::KW_FUNCTION) {
            ++idx;
            break;
        }
        if (tokens[idx].type == TokenType::IDENTIFIER && tokens[idx].value.as_ref() == lookup_name) {
            // Standalone handle inside classdef signature line before or without explicit scan
            return LineCol{keel::as<keel::u32>(tokens[idx].line), keel::as<keel::u32>(tokens[idx].col)};
        }
        ++idx;
    }

    // Header spans until '(' or newline/comment/LPAREN+RPAREN closure. Walk to find either `=`
    // or direct function name IDENTIFIER.
    keel::usize scan = idx;
    keel::usize eq_pos = keel::kInvalidIndex;
    while (scan < tokens.size()) {
        const TokenType tt = tokens[scan].type;
        if (tt == TokenType::NEWLINE || tt == TokenType::SEMICOLON || tt == TokenType::END_OF_INPUT) {
            break;
        }
        if (tt == TokenType::ELLIPSIS || tt == TokenType::COMMENT) {
            ++scan;
            continue;
        }
        if (tt == TokenType::ASSIGN) {
            eq_pos = scan;
            break;
        }
        if (tt == TokenType::LPAREN) {
            break;
        }
        ++scan;
    }
    keel::usize name_search_start = (eq_pos != keel::kInvalidIndex) ? (eq_pos + 1u) : idx;
    for (keel::usize k = name_search_start; k < tokens.size(); ++k) {
        const Token& tk = tokens[k];
        if (tk.type == TokenType::END_OF_INPUT || tk.type == TokenType::NEWLINE) {
            break;
        }
        if (tk.type == TokenType::COMMENT || tk.type == TokenType::ELLIPSIS) {
            continue;
        }
        if (tk.type == TokenType::IDENTIFIER && tk.value.as_ref() == lookup_name) {
            return LineCol{keel::as<keel::u32>(tk.line), keel::as<keel::u32>(tk.col)};
        }
    }
    return LineCol{keel::as<keel::u32>(keel::max(1, fn->line)), keel::as<keel::u32>(keel::max(1, fn->col))};
}

[[nodiscard]] LineCol findClassNamePos(keel::ArrayRef<Token> tokens, const ASTNode* cls) noexcept {
    if (cls == nullptr || cls->type != NodeType::CLASSDEF_DEF) {
        return {};
    }
    keel::usize i = 0u;
    while (i < tokens.size() && tokens[i].line < cls->line) {
        ++i;
    }
    while (i < tokens.size() && tokens[i].type != TokenType::KW_CLASSDEF && tokens[i].line <= cls->line + 1) {
        ++i;
    }
    if (i < tokens.size() && tokens[i].type == TokenType::KW_CLASSDEF) {
        ++i;
        keel::i32 paren_depth = 0;
        for (; i < tokens.size(); ++i) {
            const Token& tk = tokens[i];
            if (tk.type == TokenType::END_OF_INPUT) {
                break;
            }
            if (tk.type == TokenType::LPAREN) {
                ++paren_depth;
            } else if (tk.type == TokenType::RPAREN && paren_depth > 0) {
                --paren_depth;
            } else if (paren_depth == 0 && tk.type == TokenType::IDENTIFIER && tk.value.as_ref() == cls->strValue.as_ref()) {
                return LineCol{keel::as<keel::u32>(tk.line), keel::as<keel::u32>(tk.col)};
            } else if (paren_depth == 0 && tk.type == TokenType::NEWLINE) {
                break;
            }
        }
    }
    return LineCol{keel::as<keel::u32>(keel::max(1, cls->line)), keel::as<keel::u32>(keel::max(1, cls->col))};
}

[[nodiscard]] LineCol findFunctionParamOrReturnPos(
    keel::ArrayRef<Token> tokens,
    const ASTNode* fn,
    keel::StringRef sym
) noexcept {
    if (fn == nullptr || fn->type != NodeType::FUNCTION_DEF || sym.empty()) {
        return {};
    }
    // Check `arguments` blocks first (MATLAB prefers typed/declared entry if duplicated).
    if (!fn->children.empty() && fn->children[0u] && fn->children[0u]->type == NodeType::BLOCK) {
        const ASTNode* body = fn->children[0u].get();
        for (keel::usize i = 0u; i < body->children.size(); ++i) {
            const ASTNode* st = body->children[i].get();
            if (st != nullptr && st->type == NodeType::ARGUMENTS_BLOCK) {
                for (keel::usize a = 0u; a < st->children.size(); ++a) {
                    const ASTNode* arg = st->children[a].get();
                    if (arg != nullptr && arg->type == NodeType::ARG_DECL && arg->strValue.as_ref() == sym) {
                        if (arg->line > 0 && arg->col > 0) {
                            return LineCol{keel::as<keel::u32>(arg->line), keel::as<keel::u32>(arg->col)};
                        }
                    }
                }
            }
        }
    }

    bool in_header = false;
    for (keel::usize i = 0u; i < fn->paramNames.size(); ++i) {
        if (fn->paramNames[i].as_ref() == sym) {
            in_header = true;
            break;
        }
    }
    if (!in_header) {
        for (keel::usize i = 0u; i < fn->returnNames.size(); ++i) {
            if (fn->returnNames[i].as_ref() == sym) {
                in_header = true;
                break;
            }
        }
    }
    if (!in_header) {
        return {};
    }

    // Header tokens span from KW_FUNCTION on fn->line up to newline ending signature.
    bool seen_func_kw = false;
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const Token& tk = tokens[i];
        if (!seen_func_kw) {
            if (tk.line >= fn->line && tk.type == TokenType::KW_FUNCTION) {
                seen_func_kw = true;
            }
            continue;
        }
        if (tk.type == TokenType::NEWLINE || tk.type == TokenType::END_OF_INPUT) {
            break;
        }
        if (tk.type == TokenType::COMMENT || tk.type == TokenType::ELLIPSIS) {
            continue;
        }
        if (tk.type == TokenType::IDENTIFIER && tk.value.as_ref() == sym) {
            // Skip function name token unless param/return explicitly shares the name.
            bool matches_fn_name = (sym == fn->strValue.as_ref());
            if (!matches_fn_name) {
                return LineCol{keel::as<keel::u32>(tk.line), keel::as<keel::u32>(tk.col)};
            }
            // If param/return shares the function's own name, verify it sits inside [...] or (...).
            for (keel::usize p = i; p > 0u; --p) {
                const TokenType pt = tokens[p - 1u].type;
                if (pt == TokenType::LBRACKET || pt == TokenType::LPAREN || pt == TokenType::COMMA) {
                    return LineCol{keel::as<keel::u32>(tk.line), keel::as<keel::u32>(tk.col)};
                }
                if (pt == TokenType::KW_FUNCTION || pt == TokenType::ASSIGN) {
                    break;
                }
            }
        }
    }
    return {};
}

[[nodiscard]] const ASTNode* extractRootIdentNode(const ASTNode* lhs) noexcept {
    const ASTNode* cur = lhs;
    for (keel::u32 depth = 0u; depth < 32u && cur != nullptr; ++depth) {
        switch (cur->type) {
        case NodeType::IDENTIFIER:
            return cur;
        case NodeType::CALL:
        case NodeType::INDEX:
        case NodeType::CELL_INDEX:
        case NodeType::FIELD_ACCESS:
        case NodeType::DYNAMIC_FIELD_ACCESS:
            cur = cur->children.empty() ? nullptr : cur->children[0u].get();
            break;
        default:
            return nullptr;
        }
    }
    return nullptr;
}

[[nodiscard]] const ASTNode* matchDottedFieldLhs(
    const ASTNode* lhs,
    keel::ArrayRef<keel::String> chain
) noexcept {
    if (lhs == nullptr || chain.size() < 2u) {
        return nullptr;
    }
    const ASTNode* cur = lhs;
    for (keel::u32 depth = 0u; depth < 16u && cur != nullptr && cur->type != NodeType::FIELD_ACCESS; ++depth) {
        if (cur->type == NodeType::INDEX || cur->type == NodeType::CELL_INDEX || cur->type == NodeType::CALL) {
            cur = cur->children.empty() ? nullptr : cur->children[0u].get();
        } else {
            return nullptr;
        }
    }
    if (cur == nullptr || cur->type != NodeType::FIELD_ACCESS) {
        return nullptr;
    }
    const ASTNode* outermost_field = cur;
    keel::usize seg = chain.size();
    for (keel::u32 step = 0u; step < 32u && cur != nullptr && seg > 1u; ++step) {
        while (cur != nullptr && (cur->type == NodeType::INDEX || cur->type == NodeType::CELL_INDEX || cur->type == NodeType::CALL)) {
            cur = cur->children.empty() ? nullptr : cur->children[0u].get();
        }
        if (cur == nullptr || cur->type != NodeType::FIELD_ACCESS || cur->strValue.as_ref() != chain[seg - 1u].as_ref()) {
            return nullptr;
        }
        --seg;
        cur = cur->children.empty() ? nullptr : cur->children[0u].get();
    }
    if (seg != 1u) {
        return nullptr;
    }
    for (keel::u32 depth = 0u; depth < 16u && cur != nullptr; ++depth) {
        if (cur->type == NodeType::IDENTIFIER) {
            return (cur->strValue.as_ref() == chain[0u].as_ref()) ? outermost_field : nullptr;
        }
        if (cur->type == NodeType::INDEX || cur->type == NodeType::CELL_INDEX || cur->type == NodeType::CALL) {
            cur = cur->children.empty() ? nullptr : cur->children[0u].get();
        } else {
            return nullptr;
        }
    }
    return nullptr;
}

[[nodiscard]] LineCol findFieldTokenOnAssign(
    keel::ArrayRef<Token> tokens,
    const ASTNode* field_node,
    keel::StringRef field_name
) noexcept {
    if (field_node == nullptr || field_name.empty()) {
        return {};
    }
    const keel::i32 min_line = keel::max(1, field_node->line);
    const keel::i32 max_line = keel::max(min_line + 4, field_node->endLine);
    LineCol best{};
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const Token& tk = tokens[i];
        if (tk.line < min_line) {
            continue;
        }
        if (tk.line > max_line || tk.type == TokenType::ASSIGN || tk.type == TokenType::END_OF_INPUT) {
            break;
        }
        if (tk.type == TokenType::DOT) {
            for (keel::usize k = i + 1u; k < tokens.size() && tokens[k].line <= max_line; ++k) {
                const TokenType ntt = tokens[k].type;
                if (ntt == TokenType::COMMENT || ntt == TokenType::ELLIPSIS || ntt == TokenType::NEWLINE) {
                    continue;
                }
                if (ntt == TokenType::IDENTIFIER && tokens[k].value.as_ref() == field_name) {
                    best = LineCol{keel::as<keel::u32>(tokens[k].line), keel::as<keel::u32>(tokens[k].col)};
                }
                break;
            }
        }
    }
    return best;
}

[[nodiscard]] LineCol findStructFieldAssignInBlock(
    const ASTNode* block,
    keel::ArrayRef<Token> tokens,
    keel::ArrayRef<keel::String> chain,
    keel::i32 max_line = 0
) noexcept {
    if (block == nullptr || chain.size() < 2u) {
        return {};
    }
    const keel::StringRef tail_field = chain[chain.size() - 1u].as_ref();
    auto visitStmt = [&](auto& self, const ASTNode* node, keel::i32 lim) noexcept -> LineCol {
        if (node == nullptr) {
            return {};
        }
        if (lim > 0 && node->type != NodeType::BLOCK && node->line > lim) {
            return {};
        }
        switch (node->type) {
        case NodeType::FUNCTION_DEF:
        case NodeType::CLASSDEF_DEF:
            return {};
        case NodeType::ASSIGN:
            if (!node->children.empty()) {
                if (const ASTNode* fn = matchDottedFieldLhs(node->children[0u].get(), chain)) {
                    const LineCol lc = findFieldTokenOnAssign(tokens, fn, tail_field);
                    if (lc.valid()) {
                        return lc;
                    }
                    return LineCol{keel::as<keel::u32>(keel::max(1, fn->line)), keel::as<keel::u32>(keel::max(1, fn->col))};
                }
            }
            return {};
        case NodeType::MULTI_ASSIGN:
            for (keel::usize i = 0u; i < node->lhsTargets.size(); ++i) {
                if (const ASTNode* fn = matchDottedFieldLhs(node->lhsTargets[i].get(), chain)) {
                    const LineCol lc = findFieldTokenOnAssign(tokens, fn, tail_field);
                    if (lc.valid()) {
                        return lc;
                    }
                    return LineCol{keel::as<keel::u32>(keel::max(1, fn->line)), keel::as<keel::u32>(keel::max(1, fn->col))};
                }
            }
            return {};
        case NodeType::IF_STMT:
        case NodeType::SWITCH_STMT:
            for (keel::usize i = 0u; i < node->branches.size(); ++i) {
                if (const LineCol hit = self(self, node->branches[i].body.get(), lim); hit.valid()) {
                    return hit;
                }
            }
            return self(self, node->elseBranch.get(), lim);
        case NodeType::TRY_STMT:
            if (!node->children.empty()) {
                if (const LineCol hit = self(self, node->children[0u].get(), lim); hit.valid()) {
                    return hit;
                }
            }
            if (node->children.size() >= 2u) {
                return self(self, node->children[1u].get(), lim);
            }
            return {};
        case NodeType::FOR_STMT:
        case NodeType::WHILE_STMT:
        case NodeType::BLOCK:
            for (keel::usize i = 0u; i < node->children.size(); ++i) {
                if (const LineCol hit = self(self, node->children[i].get(), lim); hit.valid()) {
                    return hit;
                }
            }
            return {};
        default:
            return {};
        }
    };
    return visitStmt(visitStmt, block, max_line);
}

[[nodiscard]] LineCol findLocalBindingInBlock(
    const ASTNode* block,
    keel::ArrayRef<Token> tokens,
    keel::StringRef sym,
    keel::i32 max_line = 0
) noexcept {
    if (block == nullptr || sym.empty()) {
        return {};
    }

    auto visitStmt = [&](auto& self, const ASTNode* node, keel::i32 lim) noexcept -> LineCol {
        if (node == nullptr) {
            return {};
        }
        if (lim > 0 && node->type != NodeType::BLOCK && node->line > lim) {
            return {};
        }
        switch (node->type) {
        case NodeType::FUNCTION_DEF:
        case NodeType::CLASSDEF_DEF:
            // Do not cross into nested/local functions or classes when collecting bindings of the current scope.
            return {};

        case NodeType::GLOBAL_STMT:
        case NodeType::PERSISTENT_STMT:
            for (keel::usize i = 0u; i < node->paramNames.size(); ++i) {
                if (node->paramNames[i].as_ref() == sym) {
                    const LineCol lc = findTokenIdentInRange(
                        tokens, sym, node->line, node->endLine > 0 ? node->endLine : node->line + 4
                    );
                    if (lc.valid()) {
                        return lc;
                    }
                    return LineCol{keel::as<keel::u32>(keel::max(1, node->line)), keel::as<keel::u32>(keel::max(1, node->col))};
                }
            }
            return {};

        case NodeType::ASSIGN: {
            if (!node->children.empty()) {
                if (const ASTNode* root_id = extractRootIdentNode(node->children[0u].get())) {
                    if (root_id->strValue.as_ref() == sym) {
                        const LineCol lc = findTokenIdentInRange(
                            tokens, sym, root_id->line, root_id->line, root_id->line, root_id->col
                        );
                        if (lc.valid()) {
                            return lc;
                        }
                        return LineCol{keel::as<keel::u32>(keel::max(1, root_id->line)), keel::as<keel::u32>(keel::max(1, root_id->col))};
                    }
                }
            }
            return {};
        }

        case NodeType::MULTI_ASSIGN: {
            if (!node->lhsTargets.empty()) {
                for (keel::usize i = 0u; i < node->lhsTargets.size(); ++i) {
                    if (const ASTNode* root_id = extractRootIdentNode(node->lhsTargets[i].get())) {
                        if (root_id->strValue.as_ref() == sym) {
                            const LineCol lc = findTokenIdentInRange(
                                tokens, sym, root_id->line, root_id->line, root_id->line, root_id->col
                            );
                            if (lc.valid()) {
                                return lc;
                            }
                            return LineCol{keel::as<keel::u32>(keel::max(1, root_id->line)), keel::as<keel::u32>(keel::max(1, root_id->col))};
                        }
                    }
                }
            } else {
                for (keel::usize i = 0u; i < node->returnNames.size(); ++i) {
                    if (node->returnNames[i].as_ref() == sym) {
                        const LineCol lc = findTokenIdentInRange(
                            tokens, sym, node->line, node->line + 3, node->line, node->col
                        );
                        if (lc.valid()) {
                            return lc;
                        }
                        return LineCol{keel::as<keel::u32>(keel::max(1, node->line)), keel::as<keel::u32>(keel::max(1, node->col))};
                    }
                }
            }
            return {};
        }

        case NodeType::FOR_STMT: {
            if (node->strValue.as_ref() == sym) {
                const LineCol lc = findTokenIdentInRange(
                    tokens, sym, node->line, node->line + 1, node->line, node->col
                );
                if (lc.valid()) {
                    return lc;
                }
                return LineCol{keel::as<keel::u32>(keel::max(1, node->line)), keel::as<keel::u32>(keel::max(1, node->col))};
            }
            if (!node->children.empty()) {
                for (keel::usize i = 0u; i < node->children.size(); ++i) {
                    if (const LineCol hit = self(self, node->children[i].get(), lim); hit.valid()) {
                        return hit;
                    }
                }
            }
            return {};
        }

        case NodeType::TRY_STMT: {
            // `try` body is children[0]; optional `catch` body is children[1].
            if (!node->children.empty()) {
                if (const LineCol hit = self(self, node->children[0u].get(), lim); hit.valid()) {
                    return hit;
                }
            }
            if (node->strValue.as_ref() == sym) {
                const keel::i32 end_l = (node->endLine > 0) ? node->endLine : (node->line + 64);
                for (keel::usize i = 0u; i + 1u < tokens.size(); ++i) {
                    if (tokens[i].line >= node->line && tokens[i].line <= end_l &&
                        (lim == 0 || tokens[i].line <= lim) &&
                        tokens[i].type == TokenType::KW_CATCH) {
                        for (keel::usize k = i + 1u; k < tokens.size() && tokens[k].line <= end_l; ++k) {
                            if (tokens[k].type == TokenType::NEWLINE) {
                                break;
                            }
                            if (tokens[k].type == TokenType::IDENTIFIER && tokens[k].value.as_ref() == sym) {
                                return LineCol{keel::as<keel::u32>(tokens[k].line), keel::as<keel::u32>(tokens[k].col)};
                            }
                        }
                    }
                }
            }
            if (node->children.size() >= 2u) {
                if (const LineCol hit = self(self, node->children[1u].get(), lim); hit.valid()) {
                    return hit;
                }
            }
            return {};
        }

        case NodeType::IF_STMT:
        case NodeType::SWITCH_STMT: {
            for (keel::usize i = 0u; i < node->branches.size(); ++i) {
                if (const LineCol hit = self(self, node->branches[i].body.get(), lim); hit.valid()) {
                    return hit;
                }
            }
            if (const LineCol hit = self(self, node->elseBranch.get(), lim); hit.valid()) {
                return hit;
            }
            return {};
        }

        case NodeType::WHILE_STMT:
        case NodeType::BLOCK: {
            for (keel::usize i = 0u; i < node->children.size(); ++i) {
                if (const LineCol hit = self(self, node->children[i].get(), lim); hit.valid()) {
                    return hit;
                }
            }
            return {};
        }

        default:
            return {};
        }
    };

    return visitStmt(visitStmt, block, max_line);
}

[[nodiscard]] bool nodeContainsLine(
    const ASTNode* node,
    keel::i32 line,
    keel::i32 clamped_end_line
) noexcept {
    if (node == nullptr || node->line <= 0) {
        return false;
    }
    if (line < node->line) {
        return false;
    }
    if (clamped_end_line > 0) {
        return line <= clamped_end_line;
    }
    if (node->endLine > 0) {
        return line <= node->endLine;
    }
    return true;
}

struct ScopeChain {
    keel::Array<const ASTNode*> functions{}; // outermost -> innermost
    const ASTNode* enclosingClass = nullptr;
    const ASTNode* enclosingAnonFunc = nullptr;
};

void collectEnclosingScopes(
    const ASTNode* root_block,
    keel::i32 target_line,
    keel::i32 total_lines,
    ScopeChain& out
) {
    if (root_block == nullptr) {
        return;
    }

    auto computeClampedSiblingEnd = [&](keel::ArrayRef<ASTNodePtr> list, keel::usize idx, keel::i32 fallback_end) noexcept -> keel::i32 {
        const ASTNode* cur = list[idx].get();
        keel::i32 end_l = (cur->endLine > 0) ? cur->endLine : fallback_end;
        for (keel::usize j = idx + 1u; j < list.size(); ++j) {
            const ASTNode* nxt = list[j].get();
            if (nxt != nullptr && (nxt->type == NodeType::FUNCTION_DEF || nxt->type == NodeType::CLASSDEF_DEF) &&
                nxt->line > cur->line) {
                const keel::i32 before_next = nxt->line - 1;
                if (cur->endLine == 0 || end_l >= nxt->line) {
                    end_l = before_next;
                }
                break;
            }
        }
        return end_l;
    };

    auto scanBlockForFn = [&](auto& self, const ASTNode* blk, keel::i32 blk_end) -> void {
        if (blk == nullptr || blk->type != NodeType::BLOCK) {
            return;
        }
        for (keel::usize i = 0u; i < blk->children.size(); ++i) {
            const ASTNode* st = blk->children[i].get();
            if (st == nullptr) {
                continue;
            }
            if (st->type == NodeType::FUNCTION_DEF) {
                const keel::i32 fn_end = computeClampedSiblingEnd(blk->children.as_ref(), i, blk_end);
                if (nodeContainsLine(st, target_line, fn_end)) {
                    out.functions.push_back(st);
                    if (!st->children.empty()) {
                        self(self, st->children[0u].get(), fn_end);
                    }
                    return;
                }
            } else if (st->type == NodeType::CLASSDEF_DEF) {
                const keel::i32 cls_end = (st->endLine > 0) ? st->endLine : blk_end;
                if (nodeContainsLine(st, target_line, cls_end)) {
                    out.enclosingClass = st;
                    for (keel::usize c = 0u; c < st->children.size(); ++c) {
                        const ASTNode* m = st->children[c].get();
                        if (m != nullptr && m->type == NodeType::FUNCTION_DEF) {
                            const keel::i32 m_end = (m->endLine > 0) ? m->endLine : cls_end;
                            if (nodeContainsLine(m, target_line, m_end)) {
                                out.functions.push_back(m);
                                if (!m->children.empty()) {
                                    self(self, m->children[0u].get(), m_end);
                                }
                                return;
                            }
                        }
                    }
                    return;
                }
            }
        }
    };

    scanBlockForFn(scanBlockForFn, root_block, total_lines);

    // Also locate innermost ANON_FUNC on/covering target_line if present inside the active block/expr.
    const ASTNode* search_root = !out.functions.empty() ? out.functions.back() : root_block;
    auto findAnon = [&](auto& self, const ASTNode* node) -> void {
        if (node == nullptr) {
            return;
        }
        if (node->type == NodeType::ANON_FUNC) {
            const keel::i32 anon_end = (node->endLine > 0) ? node->endLine : node->line;
            if (node->line <= target_line && target_line <= anon_end) {
                out.enclosingAnonFunc = node;
            }
        }
        for (keel::usize i = 0u; i < node->children.size(); ++i) {
            self(self, node->children[i].get());
        }
        for (keel::usize i = 0u; i < node->branches.size(); ++i) {
            self(self, node->branches[i].cond.get());
            self(self, node->branches[i].body.get());
        }
        self(self, node->elseBranch.get());
    };
    findAnon(findAnon, search_root);
}

[[nodiscard]] LineCol findMemberInClassNode(
    const ASTNode* cls,
    keel::ArrayRef<Token> tokens,
    keel::StringRef member
) noexcept {
    if (cls == nullptr || cls->type != NodeType::CLASSDEF_DEF || member.empty()) {
        return {};
    }
    for (keel::usize i = 0u; i < cls->children.size(); ++i) {
        const ASTNode* ch = cls->children[i].get();
        if (ch == nullptr) {
            continue;
        }
        if (ch->type == NodeType::CLASSDEF_PROPERTY ||
            ch->type == NodeType::CLASSDEF_ENUM_MEMBER ||
            ch->type == NodeType::CLASSDEF_EVENT) {
            if (ch->strValue.as_ref() == member) {
                return LineCol{keel::as<keel::u32>(keel::max(1, ch->line)), keel::as<keel::u32>(keel::max(1, ch->col))};
            }
        } else if (ch->type == NodeType::FUNCTION_DEF) {
            if (ch->strValue.as_ref() == member) {
                return findFunctionNamePosInHeader(tokens, ch);
            }
        }
    }
    return {};
}

[[nodiscard]] const ASTNode* findClassNodeInAst(const ASTNode* ast, keel::StringRef class_name = {}) noexcept {
    if (ast == nullptr) {
        return nullptr;
    }
    for (keel::usize i = 0u; i < ast->children.size(); ++i) {
        const ASTNode* ch = ast->children[i].get();
        if (ch != nullptr && ch->type == NodeType::CLASSDEF_DEF) {
            if (class_name.empty() || ch->strValue.as_ref() == class_name) {
                return ch;
            }
        }
    }
    return nullptr;
}

[[nodiscard]] LineCol inspectMFileLanding(
    keel::StringRef content,
    keel::StringRef member_name = {}
) {
    const keel::Array<Token> tokens = tokenizeSafe(content);
    const ASTNodePtr ast = parseTokensSafe(tokens.as_ref(), /*allow_prefix_recovery=*/true);

    if (!member_name.empty() && ast) {
        if (const ASTNode* cls = findClassNodeInAst(ast.get())) {
            if (const LineCol hit = findMemberInClassNode(cls, tokens.as_ref(), member_name); hit.valid()) {
                return hit;
            }
        }
    }

    if (ast) {
        for (keel::usize i = 0u; i < ast->children.size(); ++i) {
            const ASTNode* ch = ast->children[i].get();
            if (ch == nullptr) {
                continue;
            }
            if (ch->type == NodeType::CLASSDEF_DEF) {
                if (!member_name.empty() && ch->strValue.as_ref() == member_name) {
                    if (const LineCol ctor = findMemberInClassNode(ch, tokens.as_ref(), member_name); ctor.valid()) {
                        return ctor;
                    }
                }
                return findClassNamePos(tokens.as_ref(), ch);
            }
            if (ch->type == NodeType::FUNCTION_DEF) {
                return findFunctionNamePosInHeader(tokens.as_ref(), ch);
            }
            // Top-level executable statement in a script file: jump past header comments!
            if (ch->line > 0) {
                for (keel::usize ti = 0u; ti < tokens.size(); ++ti) {
                    const Token& tk = tokens[ti];
                    if (tk.type == TokenType::END_OF_INPUT) {
                        break;
                    }
                    if (tk.type != TokenType::COMMENT && tk.type != TokenType::NEWLINE && tk.type != TokenType::ELLIPSIS) {
                        return LineCol{keel::as<keel::u32>(keel::max(1, tk.line)), keel::as<keel::u32>(keel::max(1, tk.col))};
                    }
                }
            }
            break;
        }
    }

    // Token-level fallback for primary function/classdef or first executable token.
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const Token& tk = tokens[i];
        if (tk.type == TokenType::END_OF_INPUT) {
            break;
        }
        if (tk.type == TokenType::COMMENT || tk.type == TokenType::NEWLINE || tk.type == TokenType::ELLIPSIS) {
            continue;
        }
        if (tk.type == TokenType::KW_FUNCTION) {
            ASTNode fake_fn(NodeType::FUNCTION_DEF);
            fake_fn.line = tk.line;
            fake_fn.col = tk.col;
            // Find the function name identifier after optional `lhs =`.
            keel::usize scan = i + 1u;
            keel::usize eq = keel::kInvalidIndex;
            while (scan < tokens.size() && tokens[scan].type != TokenType::NEWLINE &&
                   tokens[scan].type != TokenType::LPAREN && tokens[scan].type != TokenType::END_OF_INPUT) {
                if (tokens[scan].type == TokenType::ASSIGN) {
                    eq = scan;
                    break;
                }
                ++scan;
            }
            const keel::usize s = (eq != keel::kInvalidIndex) ? (eq + 1u) : (i + 1u);
            for (keel::usize k = s; k < tokens.size() && tokens[k].type != TokenType::NEWLINE; ++k) {
                if (tokens[k].type == TokenType::IDENTIFIER) {
                    return LineCol{keel::as<keel::u32>(tokens[k].line), keel::as<keel::u32>(tokens[k].col)};
                }
            }
        }
        return LineCol{keel::as<keel::u32>(keel::max(1, tk.line)), keel::as<keel::u32>(keel::max(1, tk.col))};
    }

    return LineCol{1u, 1u};
}

[[nodiscard]] bool findClassFileByQualifiedName(
    keel::StringRef qualified_class,
    keel::ArrayRef<keel::String> roots,
    bool check_private_in_first_root,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    FileCandidate& out_file,
    keel::StringRef* out_leaf = nullptr
) {
    if (qualified_class.empty()) {
        return false;
    }
    keel::Array<keel::String> pkg_parts;
    keel::StringRef leaf_class = qualified_class;
    keel::usize pos = 0u;
    for (;;) {
        const keel::usize dot = qualified_class.find('.', pos);
        if (dot == keel::kInvalidIndex) {
            leaf_class = qualified_class.substr(pos);
            break;
        }
        pkg_parts.push_back(keel::String::from(qualified_class.substr(pos, dot - pos)));
        pos = dot + 1u;
    }
    if (leaf_class.empty()) {
        return false;
    }
    if (out_leaf != nullptr) {
        *out_leaf = leaf_class;
    }

    const keel::String pkg_dir = buildPackageRelDir(pkg_parts.as_ref());
    if (pkg_dir.empty()) {
        return findExternalMFile(
            leaf_class,
            roots,
            check_private_in_first_root,
            dirty_buffers,
            check_private_in_first_root,
            false,
            out_file
        );
    }
    const keel::String rel1 = keel::format("{}/{}.m", pkg_dir, leaf_class);
    const keel::String rel2 = keel::format("{}/@{}/{}.m", pkg_dir, leaf_class, leaf_class);
    return tryOpenRelPathInRoots(roots, rel1.as_ref(), false, {}, dirty_buffers, out_file) ||
           tryOpenRelPathInRoots(roots, rel2.as_ref(), false, {}, dirty_buffers, out_file);
}

[[nodiscard]] bool findClassFileAndResolveMember(
    keel::StringRef qualified_class,
    keel::StringRef member_name,
    keel::ArrayRef<keel::String> roots,
    bool check_private_in_first_root,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    ResolveDefinitionResponse& out,
    keel::u32 depth = 0u
) {
    if (qualified_class.empty() || member_name.empty() || depth >= 8u) {
        return false;
    }

    keel::StringRef leaf_class;
    keel::Array<keel::String> pkg_parts;
    keel::usize pos = 0u;
    for (;;) {
        const keel::usize dot = qualified_class.find('.', pos);
        if (dot == keel::kInvalidIndex) {
            leaf_class = qualified_class.substr(pos);
            break;
        }
        pkg_parts.push_back(keel::String::from(qualified_class.substr(pos, dot - pos)));
        pos = dot + 1u;
    }
    if (leaf_class.empty()) {
        return false;
    }

    const keel::String pkg_dir = buildPackageRelDir(pkg_parts.as_ref());

    // 1. Standalone method file inside `@ClassName/member.m` (or `+pkg/@ClassName/member.m`)
    {
        FileCandidate method_file;
        const keel::String method_rel = pkg_dir.empty()
            ? keel::format("@{}/{}.m", leaf_class, member_name)
            : keel::format("{}/@{}/{}.m", pkg_dir, leaf_class, member_name);
        if (tryOpenRelPathInRoots(roots, method_rel.as_ref(), false, {}, dirty_buffers, method_file)) {
            const LineCol lc = inspectMFileLanding(method_file.content.as_ref());
            out.kind = DefinitionTargetKind::Location;
            out.target_file = keel::move(method_file.path);
            out.target_line = lc.line;
            out.target_col = lc.col;
            out.symbol_display = keel::String::from(member_name);
            return true;
        }
    }

    // 2. Classdef file (`ClassName.m`, `@ClassName/ClassName.m`, or under `+pkg/`)
    FileCandidate cls_file;
    if (!findClassFileByQualifiedName(qualified_class, roots, check_private_in_first_root, dirty_buffers, cls_file)) {
        return false;
    }

    const keel::Array<Token> cls_toks = tokenizeSafe(cls_file.content.as_ref());
    const ASTNodePtr cls_ast = parseTokensSafe(cls_toks.as_ref(), /*allow_prefix_recovery=*/true);
    const ASTNode* cls = findClassNodeInAst(cls_ast.get());
    if (cls == nullptr) {
        return false;
    }
    if (const LineCol hit = findMemberInClassNode(cls, cls_toks.as_ref(), member_name); hit.valid()) {
        out.kind = DefinitionTargetKind::Location;
        out.target_file = keel::move(cls_file.path);
        out.target_line = hit.line;
        out.target_col = hit.col;
        out.symbol_display = keel::String::from(member_name);
        return true;
    }
    for (keel::usize bi = 0u; bi < cls->paramNames.size(); ++bi) {
        if (findClassFileAndResolveMember(
                cls->paramNames[bi].as_ref(),
                member_name,
                roots,
                check_private_in_first_root,
                dirty_buffers,
                out,
                depth + 1u
            )) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool isMethodStatic(const ASTNode* fn) noexcept {
    if (fn == nullptr) {
        return false;
    }
    for (keel::usize i = 0u; i < fn->classAttrs.size(); ++i) {
        if (fn->classAttrs[i] == "Static") {
            return true;
        }
    }
    return false;
}

[[nodiscard]] keel::String findFirstConstructorTypeInBlock(
    const ASTNode* block,
    keel::StringRef var_name,
    keel::i32 max_line = 0
) {
    if (block == nullptr || var_name.empty()) {
        return {};
    }
    auto visitStmt = [&](auto& self, const ASTNode* node, keel::i32 lim) -> keel::String {
        if (node == nullptr) {
            return {};
        }
        if (lim > 0 && node->type != NodeType::BLOCK && node->line > lim) {
            return {};
        }
        switch (node->type) {
        case NodeType::FUNCTION_DEF:
        case NodeType::CLASSDEF_DEF:
            return {};
        case NodeType::ASSIGN:
            if (node->children.size() >= 2u) {
                const ASTNode* lhs = node->children[0u].get();
                const ASTNode* rhs = node->children[1u].get();
                if (lhs != nullptr && lhs->type == NodeType::IDENTIFIER && lhs->strValue.as_ref() == var_name &&
                    rhs != nullptr && rhs->type == NodeType::CALL && !rhs->children.empty() && rhs->children[0u]) {
                    const ASTNode* fn_node = rhs->children[0u].get();
                    if (fn_node->type == NodeType::IDENTIFIER) {
                        return fn_node->strValue.clone();
                    }
                    if (fn_node->type == NodeType::FIELD_ACCESS) {
                        keel::String qn = tryBuildQualifiedName(fn_node);
                        if (!qn.empty()) {
                            return qn;
                        }
                    }
                }
            }
            return {};
        case NodeType::IF_STMT:
        case NodeType::SWITCH_STMT:
            for (keel::usize i = 0u; i < node->branches.size(); ++i) {
                keel::String hit = self(self, node->branches[i].body.get(), lim);
                if (!hit.empty()) {
                    return hit;
                }
            }
            return self(self, node->elseBranch.get(), lim);
        case NodeType::TRY_STMT:
            if (!node->children.empty()) {
                keel::String hit = self(self, node->children[0u].get(), lim);
                if (!hit.empty()) {
                    return hit;
                }
            }
            if (node->children.size() >= 2u) {
                return self(self, node->children[1u].get(), lim);
            }
            return {};
        case NodeType::FOR_STMT:
        case NodeType::WHILE_STMT:
        case NodeType::BLOCK:
            for (keel::usize i = 0u; i < node->children.size(); ++i) {
                keel::String hit = self(self, node->children[i].get(), lim);
                if (!hit.empty()) {
                    return hit;
                }
            }
            return {};
        default:
            return {};
        }
    };
    return visitStmt(visitStmt, block, max_line);
}

[[nodiscard]] LineCol findLocalFunctionInAstOrTokens(
    const ASTNode* ast,
    keel::ArrayRef<Token> tokens,
    keel::StringRef sym
) noexcept {
    if (sym.empty()) {
        return {};
    }
    if (ast != nullptr) {
        const LineCol ast_hit = [&]() noexcept -> LineCol {
            auto visit = [&](auto& self, const ASTNode* node) noexcept -> LineCol {
                if (node == nullptr) {
                    return {};
                }
                if (node->type == NodeType::FUNCTION_DEF && node->strValue.as_ref() == sym) {
                    return findFunctionNamePosInHeader(tokens, node);
                }
                for (keel::usize i = 0u; i < node->children.size(); ++i) {
                    if (const LineCol hit = self(self, node->children[i].get()); hit.valid()) {
                        return hit;
                    }
                }
                return {};
            };
            return visit(visit, ast);
        }();
        if (ast_hit.valid()) {
            return ast_hit;
        }
    }

    // Token-level fallback for broken files: locate `function ... sym(...)` headers directly.
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        if (tokens[i].type == TokenType::KW_FUNCTION) {
            keel::usize scan = i + 1u;
            keel::usize eq = keel::kInvalidIndex;
            while (scan < tokens.size() && tokens[scan].type != TokenType::NEWLINE &&
                   tokens[scan].type != TokenType::LPAREN && tokens[scan].type != TokenType::END_OF_INPUT) {
                if (tokens[scan].type == TokenType::ASSIGN) {
                    eq = scan;
                    break;
                }
                ++scan;
            }
            const keel::usize s = (eq != keel::kInvalidIndex) ? (eq + 1u) : (i + 1u);
            for (keel::usize k = s; k < tokens.size() && tokens[k].type != TokenType::NEWLINE; ++k) {
                if (tokens[k].type == TokenType::COMMENT || tokens[k].type == TokenType::ELLIPSIS) {
                    continue;
                }
                if (tokens[k].type == TokenType::IDENTIFIER) {
                    if (tokens[k].value.as_ref() == sym) {
                        return LineCol{keel::as<keel::u32>(tokens[k].line), keel::as<keel::u32>(tokens[k].col)};
                    }
                    break;
                }
            }
        } else if (tokens[i].type == TokenType::KW_CLASSDEF) {
            ASTNode fake_cls(NodeType::CLASSDEF_DEF);
            fake_cls.line = tokens[i].line;
            fake_cls.col = tokens[i].col;
            fake_cls.strValue = keel::String::from(sym);
            keel::usize k = i + 1u;
            keel::i32 pd = 0;
            for (; k < tokens.size() && tokens[k].type != TokenType::NEWLINE; ++k) {
                if (tokens[k].type == TokenType::LPAREN) ++pd;
                else if (tokens[k].type == TokenType::RPAREN && pd > 0) --pd;
                else if (pd == 0 && tokens[k].type == TokenType::IDENTIFIER) {
                    if (tokens[k].value.as_ref() == sym) {
                        return LineCol{keel::as<keel::u32>(tokens[k].line), keel::as<keel::u32>(tokens[k].col)};
                    }
                    break;
                }
            }
        }
    }
    return {};
}

[[nodiscard]] ResolveDefinitionResponse makeLocationResp(
    keel::StringRef target_file,
    LineCol lc,
    keel::StringRef disp
) {
    ResolveDefinitionResponse r;
    r.kind = DefinitionTargetKind::Location;
    r.target_file = keel::String::from(target_file);
    r.target_line = lc.line;
    r.target_col = lc.col;
    r.symbol_display = keel::String::from(disp);
    return r;
}

} // namespace

ResolveDefinitionResponse resolveSymbolDefinition(
    const SymbolResolverSnapshot& snap,
    const ResolveDefinitionRequest& req
) {
    ResolveDefinitionResponse out;
    if (req.line == 0u || req.col == 0u || req.code.empty()) {
        out.symbol_display = req.symbol.clone();
        return out;
    }

    const keel::Array<Token> tokens = tokenizeSafe(req.code.as_ref());
    if (tokens.empty()) {
        out.symbol_display = req.symbol.clone();
        return out;
    }

    const keel::i32 q_line = keel::as<keel::i32>(req.line);
    const keel::i32 q_col = keel::as<keel::i32>(req.col);

    // 1. Locate the target identifier token at (req.line, req.col).
    keel::usize target_raw_idx = keel::kInvalidIndex;
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const Token& tk = tokens[i];
        if (tk.type != TokenType::IDENTIFIER || tk.line != q_line || tk.endLine != q_line) {
            continue;
        }
        if (q_col >= tk.col && q_col <= tk.endCol) {
            if (!req.symbol.empty() && tk.value.as_ref() != req.symbol.as_ref()) {
                continue;
            }
            if (target_raw_idx == keel::kInvalidIndex || q_col < tk.endCol) {
                target_raw_idx = i;
                if (q_col < tk.endCol) {
                    break;
                }
            }
        }
    }
    if (target_raw_idx == keel::kInvalidIndex && !req.symbol.empty() && isValidIdentName(req.symbol.as_ref())) {
        // Fallback: match req.symbol anywhere on req.line starting near q_col.
        for (keel::usize i = 0u; i < tokens.size(); ++i) {
            const Token& tk = tokens[i];
            if (tk.type == TokenType::IDENTIFIER && tk.line == q_line && tk.value.as_ref() == req.symbol.as_ref()) {
                target_raw_idx = i;
                break;
            }
        }
    }
    if (target_raw_idx == keel::kInvalidIndex) {
        return out;
    }

    const Token& target_tok = tokens[target_raw_idx];
    const keel::StringRef target_sym = target_tok.value.as_ref();
    out.symbol_display = keel::String::from(target_sym);

    // Build compact view of non-trivia tokens so dotted chains across `...` continuations resolve cleanly.
    keel::Array<keel::usize> compact_to_raw;
    compact_to_raw.reserve(tokens.size());
    keel::usize target_compact_idx = keel::kInvalidIndex;
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const TokenType tt = tokens[i].type;
        if (tt == TokenType::COMMENT || tt == TokenType::ELLIPSIS) {
            continue;
        }
        if (i == target_raw_idx) {
            target_compact_idx = compact_to_raw.size();
        }
        compact_to_raw.push_back(i);
    }

    bool is_member_segment = false;
    bool has_expr_receiver = false;
    bool had_subscript = false;
    keel::Array<keel::String> chain;
    if (target_compact_idx != keel::kInvalidIndex && target_compact_idx > 0u) {
        const keel::usize prev_raw = compact_to_raw[target_compact_idx - 1u];
        if (tokens[prev_raw].type == TokenType::DOT) {
            is_member_segment = true;
            keel::Array<keel::String> rev_chain;
            rev_chain.push_back(keel::String::from(target_sym));
            keel::usize cursor = target_compact_idx;
            while (cursor >= 2u) {
                const keel::usize dot_raw = compact_to_raw[cursor - 1u];
                if (tokens[dot_raw].type != TokenType::DOT) {
                    break;
                }
                keel::usize lhs_pos = cursor - 2u;
                // Skip balanced indexing `(...)` or `{...}` (e.g. `cfg(1).gain`) back to root identifier.
                while (lhs_pos > 0u &&
                       (tokens[compact_to_raw[lhs_pos]].type == TokenType::RPAREN ||
                        tokens[compact_to_raw[lhs_pos]].type == TokenType::RBRACE)) {
                    had_subscript = true;
                    const TokenType close_tt = tokens[compact_to_raw[lhs_pos]].type;
                    const TokenType open_tt = (close_tt == TokenType::RPAREN) ? TokenType::LPAREN : TokenType::LBRACE;
                    keel::i32 depth = 1;
                    bool matched_open = false;
                    while (lhs_pos > 0u) {
                        --lhs_pos;
                        const TokenType cur_tt = tokens[compact_to_raw[lhs_pos]].type;
                        if (cur_tt == close_tt) {
                            ++depth;
                        } else if (cur_tt == open_tt) {
                            --depth;
                            if (depth == 0) {
                                matched_open = true;
                                break;
                            }
                        }
                    }
                    if (!matched_open || lhs_pos == 0u) {
                        has_expr_receiver = true;
                        break;
                    }
                    --lhs_pos;
                }
                if (has_expr_receiver) {
                    break;
                }
                const keel::usize lhs_raw = compact_to_raw[lhs_pos];
                if (tokens[lhs_raw].type == TokenType::IDENTIFIER) {
                    rev_chain.push_back(tokens[lhs_raw].value.clone());
                    cursor = lhs_pos;
                } else {
                    has_expr_receiver = true;
                    break;
                }
            }
            if (rev_chain.size() < 2u) {
                has_expr_receiver = true;
            }
            chain.reserve(rev_chain.size());
            for (keel::usize i = rev_chain.size(); i > 0u; --i) {
                chain.push_back(keel::move(rev_chain[i - 1u]));
            }
        }
    }

    // Detect whether target_sym is a call site `foo(...)` vs bare identifier/LHS indexed assignment.
    bool is_call_site = false;
    if (!is_member_segment && target_compact_idx != keel::kInvalidIndex &&
        target_compact_idx + 1u < compact_to_raw.size() &&
        tokens[compact_to_raw[target_compact_idx + 1u]].type == TokenType::LPAREN) {
        keel::i32 depth = 0;
        keel::usize after_rparen = keel::kInvalidIndex;
        for (keel::usize c = target_compact_idx + 1u; c < compact_to_raw.size(); ++c) {
            const TokenType tt = tokens[compact_to_raw[c]].type;
            if (tt == TokenType::LPAREN) {
                ++depth;
            } else if (tt == TokenType::RPAREN) {
                --depth;
                if (depth == 0) {
                    after_rparen = c + 1u;
                    break;
                }
            }
        }
        is_call_site = (after_rparen == keel::kInvalidIndex ||
                        after_rparen >= compact_to_raw.size() ||
                        tokens[compact_to_raw[after_rparen]].type != TokenType::ASSIGN);
    }

    // 2. Determine active directory for relative/`private/`/`+pkg`/`@Class` lookups.
    keel::String active_dir = !req.script_dir.empty()
        ? req.script_dir.clone()
        : (!req.script_file.empty() && hasDirSeparator(req.script_file.as_ref())
            ? keel::String::from(keel::path_dirname(req.script_file.as_ref()))
            : snap.cwd.clone());

    keel::i32 total_lines = q_line;
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        if (tokens[i].line > total_lines) {
            total_lines = tokens[i].line;
        }
    }

    const ASTNodePtr ast = parseTokensSafe(tokens.as_ref(), /*allow_prefix_recovery=*/true);
    ScopeChain scopes;
    if (ast) {
        collectEnclosingScopes(ast.get(), q_line, total_lines, scopes);
    }

    // 3. Build deterministic primary roots:
    //    `[active_dir, snap.cwd, snap.search_paths..., static addpath/genpath in active file & open tabs]`.
    keel::Array<keel::String> primary_roots;
    appendUniqueRoot(primary_roots, active_dir.as_ref());
    appendUniqueRoot(primary_roots, snap.cwd.as_ref());
    appendUniqueRoots(primary_roots, snap.search_paths.as_ref());
    if (ast) {
        extractStaticAddpathDirs(ast.get(), req.script_file.as_ref(), active_dir.as_ref(), snap.cwd.as_ref(), primary_roots);
    }
    for (keel::usize i = 0u; i < req.dirty_buffers.size(); ++i) {
        const WireOpenBuffer& buf = req.dirty_buffers[i];
        if (buf.code.as_ref().find("addpath") == keel::kInvalidIndex) {
            continue;
        }
        const keel::StringRef buf_dir = !buf.file_path.empty() && hasDirSeparator(buf.file_path.as_ref())
            ? keel::path_dirname(buf.file_path.as_ref())
            : active_dir.as_ref();
        const keel::Array<Token> buf_toks = tokenizeSafe(buf.code.as_ref());
        const ASTNodePtr buf_ast = parseTokensSafe(buf_toks.as_ref(), /*allow_prefix_recovery=*/true);
        if (buf_ast) {
            const keel::StringRef buf_file = !buf.file_path.empty() ? buf.file_path.as_ref() : buf.title.as_ref();
            extractStaticAddpathDirs(buf_ast.get(), buf_file, buf_dir, snap.cwd.as_ref(), primary_roots);
        }
    }

    // Lazily constructed project workspace subtree fallback (`cwd` subtree + strictly downward `active_dir` subtree).
    keel::Array<keel::String> fallback_roots;
    bool fallback_built = false;
    auto getFallbackRoots = [&]() -> keel::ArrayRef<keel::String> {
        if (!fallback_built) {
            fallback_built = true;
            keel::Array<keel::String> candidates;
            if (!snap.cwd.empty()) {
                collectMatlabGenpathDirsCached(snap.cwd.as_ref(), candidates);
            }
            if (!active_dir.empty() && !isSameOrSubpathNormalized(snap.cwd.as_ref(), active_dir.as_ref())) {
                collectMatlabGenpathDirsCached(active_dir.as_ref(), candidates);
            }
            for (keel::usize i = 0u; i < candidates.size(); ++i) {
                bool dup = false;
                for (keel::usize j = 0u; j < primary_roots.size(); ++j) {
                    if (samePathNormalized(candidates[i].as_ref(), primary_roots[j].as_ref())) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    fallback_roots.push_back(candidates[i].clone());
                }
            }
        }
        return fallback_roots.as_ref();
    };

    // ── Case 0: Superclass-qualified call (`obj@Base(...)` or `method@Base(obj, ...)`) ──
    if (!is_member_segment && target_compact_idx != keel::kInvalidIndex &&
        target_compact_idx + 2u < compact_to_raw.size() &&
        tokens[compact_to_raw[target_compact_idx + 1u]].type == TokenType::AT &&
        tokens[compact_to_raw[target_compact_idx + 2u]].type == TokenType::IDENTIFIER) {
        keel::String qual_base = tokens[compact_to_raw[target_compact_idx + 2u]].value.clone();
        keel::StringRef leaf_base = qual_base.as_ref();
        keel::usize scan_c = target_compact_idx + 3u;
        while (scan_c + 1u < compact_to_raw.size() &&
               tokens[compact_to_raw[scan_c]].type == TokenType::DOT &&
               tokens[compact_to_raw[scan_c + 1u]].type == TokenType::IDENTIFIER) {
            qual_base.push_back('.');
            const keel::String& seg = tokens[compact_to_raw[scan_c + 1u]].value;
            qual_base.append(seg.as_ref());
            leaf_base = seg.as_ref();
            scan_c += 2u;
        }

        const ASTNode* cur_cls = scopes.enclosingClass;
        const ASTNode* cur_fn = !scopes.functions.empty() ? scopes.functions.back() : nullptr;
        const bool is_ctor_self =
            cur_cls != nullptr && cur_fn != nullptr &&
            cur_fn->strValue.as_ref() == cur_cls->strValue.as_ref() &&
            !cur_fn->returnNames.empty() &&
            cur_fn->returnNames[0u].as_ref() == target_sym;
        const keel::StringRef desired_member = is_ctor_self ? leaf_base : target_sym;

        if (ast && qual_base.as_ref().find('.') == keel::kInvalidIndex) {
            if (const ASTNode* local_sup = findClassNodeInAst(ast.get(), qual_base.as_ref())) {
                if (const LineCol hit = findMemberInClassNode(local_sup, tokens.as_ref(), desired_member); hit.valid()) {
                    return makeLocationResp({}, hit, desired_member);
                }
                if (is_ctor_self) {
                    return makeLocationResp({}, findClassNamePos(tokens.as_ref(), local_sup), leaf_base);
                }
            }
        }
        ResolveDefinitionResponse sup_res;
        if (findClassFileAndResolveMember(
                qual_base.as_ref(),
                desired_member,
                primary_roots.as_ref(),
                true,
                req.dirty_buffers.as_ref(),
                sup_res
            ) ||
            findClassFileAndResolveMember(
                qual_base.as_ref(),
                desired_member,
                getFallbackRoots(),
                false,
                req.dirty_buffers.as_ref(),
                sup_res
            )) {
            return sup_res;
        }
        if (is_ctor_self) {
            FileCandidate sup_file;
            if (findClassFileByQualifiedName(
                    qual_base.as_ref(),
                    primary_roots.as_ref(),
                    true,
                    req.dirty_buffers.as_ref(),
                    sup_file
                ) ||
                findClassFileByQualifiedName(
                    qual_base.as_ref(),
                    getFallbackRoots(),
                    false,
                    req.dirty_buffers.as_ref(),
                    sup_file
                )) {
                const LineCol lc = inspectMFileLanding(sup_file.content.as_ref(), leaf_base);
                return makeLocationResp(sup_file.path.as_ref(), lc, leaf_base);
            }
        }
    }

    // ── Case A: Dotted member access (`obj.method`, `pkg.sub.fn`, `ClassName.const`, `s.field`) ──
    if (is_member_segment) {
        if (scopes.enclosingClass != nullptr && chain.size() == 2u) {
            const ASTNode* cls = scopes.enclosingClass;
            const ASTNode* cur_fn = !scopes.functions.empty() ? scopes.functions.back() : nullptr;
            const bool is_self_param =
                cur_fn != nullptr && !isMethodStatic(cur_fn) && !cur_fn->paramNames.empty() &&
                cur_fn->paramNames[0u].as_ref() == chain[0u].as_ref();
            const bool is_class_ref = (cls->strValue.as_ref() == chain[0u].as_ref());
            if (is_self_param || is_class_ref) {
                if (const LineCol hit = findMemberInClassNode(cls, tokens.as_ref(), target_sym); hit.valid()) {
                    return makeLocationResp({}, hit, target_sym);
                }
                for (keel::usize bi = 0u; bi < cls->paramNames.size(); ++bi) {
                    ResolveDefinitionResponse sup_res;
                    if (findClassFileAndResolveMember(
                            cls->paramNames[bi].as_ref(),
                            target_sym,
                            primary_roots.as_ref(),
                            true,
                            req.dirty_buffers.as_ref(),
                            sup_res
                        ) ||
                        findClassFileAndResolveMember(
                            cls->paramNames[bi].as_ref(),
                            target_sym,
                            getFallbackRoots(),
                            false,
                            req.dirty_buffers.as_ref(),
                            sup_res
                        )) {
                        return sup_res;
                    }
                }
            }
        }

        if (!has_expr_receiver && chain.size() >= 2u) {
            if (!had_subscript) {
                keel::ArrayRef<keel::String> pkg_segs(chain.data(), chain.size() - 1u);
                const keel::String pkg_dir = buildPackageRelDir(pkg_segs);

                // 2a. Package function/class `+pkg1/+pkg2/.../target_sym.m` or `@target_sym/target_sym.m`
                {
                    FileCandidate pkg_file;
                    const keel::String rel1 = keel::format("{}/{}.m", pkg_dir, target_sym);
                    const keel::String rel2 = keel::format("{}/@{}/{}.m", pkg_dir, target_sym, target_sym);
                    if (tryOpenRelPathInRoots(primary_roots.as_ref(), rel1.as_ref(), false, {}, req.dirty_buffers.as_ref(), pkg_file) ||
                        tryOpenRelPathInRoots(primary_roots.as_ref(), rel2.as_ref(), false, {}, req.dirty_buffers.as_ref(), pkg_file)) {
                        const LineCol lc = inspectMFileLanding(pkg_file.content.as_ref(), target_sym);
                        return makeLocationResp(pkg_file.path.as_ref(), lc, target_sym);
                    }
                }

                // 2b. Package-qualified class or local/external class member `pkg.Class.member` / `Class.member`
                {
                    keel::String owner_cls;
                    for (keel::usize i = 0u; i + 1u < chain.size(); ++i) {
                        if (!owner_cls.empty()) {
                            owner_cls.push_back('.');
                        }
                        owner_cls.append(chain[i].as_ref());
                    }
                    // Check classdef defined in active buffer first when chain.size() == 2
                    if (chain.size() == 2u && ast) {
                        if (const ASTNode* local_cls = findClassNodeInAst(ast.get(), chain[0u].as_ref())) {
                            if (const LineCol hit = findMemberInClassNode(local_cls, tokens.as_ref(), target_sym); hit.valid()) {
                                return makeLocationResp({}, hit, target_sym);
                            }
                            for (keel::usize bi = 0u; bi < local_cls->paramNames.size(); ++bi) {
                                ResolveDefinitionResponse sup_res;
                                if (findClassFileAndResolveMember(
                                        local_cls->paramNames[bi].as_ref(),
                                        target_sym,
                                        primary_roots.as_ref(),
                                        true,
                                        req.dirty_buffers.as_ref(),
                                        sup_res
                                    )) {
                                    return sup_res;
                                }
                            }
                        }
                    }
                    ResolveDefinitionResponse cls_mem;
                    if (findClassFileAndResolveMember(
                            owner_cls.as_ref(),
                            target_sym,
                            primary_roots.as_ref(),
                            true,
                            req.dirty_buffers.as_ref(),
                            cls_mem
                        )) {
                        return cls_mem;
                    }
                }
            }

            // 2c. Local variable constructed via `v = ClassName(...)` -> `v.member` (across control-flow blocks)
            if (chain.size() == 2u && ast) {
                keel::String ctor_name;
                if (!scopes.functions.empty()) {
                    for (keel::usize fi = scopes.functions.size(); fi > 0u && ctor_name.empty(); --fi) {
                        const ASTNode* fn = scopes.functions[fi - 1u];
                        if (!fn->children.empty() && fn->children[0u]) {
                            ctor_name = findFirstConstructorTypeInBlock(fn->children[0u].get(), chain[0u].as_ref(), q_line);
                            if (ctor_name.empty()) {
                                ctor_name = findFirstConstructorTypeInBlock(fn->children[0u].get(), chain[0u].as_ref(), 0);
                            }
                        }
                    }
                } else {
                    ctor_name = findFirstConstructorTypeInBlock(ast.get(), chain[0u].as_ref(), q_line);
                    if (ctor_name.empty()) {
                        ctor_name = findFirstConstructorTypeInBlock(ast.get(), chain[0u].as_ref(), 0);
                    }
                }
                if (!ctor_name.empty()) {
                    if (const ASTNode* local_cls = findClassNodeInAst(ast.get(), ctor_name.as_ref())) {
                        if (const LineCol hit = findMemberInClassNode(local_cls, tokens.as_ref(), target_sym); hit.valid()) {
                            return makeLocationResp({}, hit, target_sym);
                        }
                    }
                    ResolveDefinitionResponse ctor_mem;
                    if (findClassFileAndResolveMember(
                            ctor_name.as_ref(),
                            target_sym,
                            primary_roots.as_ref(),
                            true,
                            req.dirty_buffers.as_ref(),
                            ctor_mem
                        ) ||
                        findClassFileAndResolveMember(
                            ctor_name.as_ref(),
                            target_sym,
                            getFallbackRoots(),
                            false,
                            req.dirty_buffers.as_ref(),
                            ctor_mem
                        )) {
                        return ctor_mem;
                    }
                }
            }

            // 2d. Struct field assignment (`s.field = ...`, `s(i).field = ...`, `s.sub.field = ...`)
            if (ast) {
                LineCol field_hit{};
                if (!scopes.functions.empty()) {
                    for (keel::usize fi = scopes.functions.size(); fi > 0u && !field_hit.valid(); --fi) {
                        const ASTNode* fn = scopes.functions[fi - 1u];
                        if (!fn->children.empty() && fn->children[0u]) {
                            field_hit = findStructFieldAssignInBlock(fn->children[0u].get(), tokens.as_ref(), chain.as_ref(), q_line);
                            if (!field_hit.valid()) {
                                field_hit = findStructFieldAssignInBlock(fn->children[0u].get(), tokens.as_ref(), chain.as_ref(), 0);
                            }
                        }
                    }
                } else {
                    field_hit = findStructFieldAssignInBlock(ast.get(), tokens.as_ref(), chain.as_ref(), q_line);
                    if (!field_hit.valid()) {
                        field_hit = findStructFieldAssignInBlock(ast.get(), tokens.as_ref(), chain.as_ref(), 0);
                    }
                }
                if (field_hit.valid()) {
                    return makeLocationResp({}, field_hit, target_sym);
                }
            }

            // 2e. Dotted namespace built-in function (e.g. `signal.fft` / `linalg.eig`)
            if (!had_subscript) {
                keel::String joined;
                for (keel::usize i = 0u; i < chain.size(); ++i) {
                    if (!joined.empty()) {
                        joined.push_back('.');
                    }
                    joined.append(chain[i].as_ref());
                }
                if (isBuiltinSymbol(snap, joined.as_ref())) {
                    out.kind = DefinitionTargetKind::Builtin;
                    out.symbol_display = keel::move(joined);
                    return out;
                }

                // 2f. Package/class fallback inside cached project subtree
                const keel::ArrayRef<keel::String> fb = getFallbackRoots();
                if (!fb.empty()) {
                    keel::ArrayRef<keel::String> pkg_segs(chain.data(), chain.size() - 1u);
                    const keel::String pkg_dir = buildPackageRelDir(pkg_segs);
                    FileCandidate pkg_file;
                    const keel::String rel1 = keel::format("{}/{}.m", pkg_dir, target_sym);
                    const keel::String rel2 = keel::format("{}/@{}/{}.m", pkg_dir, target_sym, target_sym);
                    if (tryOpenRelPathInRoots(fb, rel1.as_ref(), false, {}, req.dirty_buffers.as_ref(), pkg_file) ||
                        tryOpenRelPathInRoots(fb, rel2.as_ref(), false, {}, req.dirty_buffers.as_ref(), pkg_file)) {
                        const LineCol lc = inspectMFileLanding(pkg_file.content.as_ref(), target_sym);
                        return makeLocationResp(pkg_file.path.as_ref(), lc, target_sym);
                    }
                    keel::String owner_cls;
                    for (keel::usize i = 0u; i + 1u < chain.size(); ++i) {
                        if (!owner_cls.empty()) {
                            owner_cls.push_back('.');
                        }
                        owner_cls.append(chain[i].as_ref());
                    }
                    ResolveDefinitionResponse cls_mem;
                    if (findClassFileAndResolveMember(
                            owner_cls.as_ref(),
                            target_sym,
                            fb,
                            false,
                            req.dirty_buffers.as_ref(),
                            cls_mem
                        )) {
                        return cls_mem;
                    }
                }
            }
        }
        return out;
    }

    // ── Case B: Bare / Root Identifier ──
    // 1. Anonymous function parameter
    if (scopes.enclosingAnonFunc != nullptr) {
        for (keel::usize i = 0u; i < scopes.enclosingAnonFunc->paramNames.size(); ++i) {
            if (scopes.enclosingAnonFunc->paramNames[i].as_ref() == target_sym) {
                const LineCol lc = findTokenIdentInRange(
                    tokens.as_ref(),
                    target_sym,
                    scopes.enclosingAnonFunc->line,
                    scopes.enclosingAnonFunc->line + 2,
                    scopes.enclosingAnonFunc->line,
                    scopes.enclosingAnonFunc->col
                );
                if (lc.valid()) {
                    return makeLocationResp({}, lc, target_sym);
                }
            }
        }
    }

    auto findScopedLocalBinding = [&](keel::i32 max_l) noexcept -> LineCol {
        if (!scopes.functions.empty()) {
            for (keel::usize fi = scopes.functions.size(); fi > 0u; --fi) {
                const ASTNode* fn = scopes.functions[fi - 1u];
                if (const LineCol param_hit = findFunctionParamOrReturnPos(tokens.as_ref(), fn, target_sym); param_hit.valid()) {
                    return param_hit;
                }
                if (!fn->children.empty() && fn->children[0u]) {
                    if (const LineCol bind_hit = findLocalBindingInBlock(fn->children[0u].get(), tokens.as_ref(), target_sym, max_l);
                        bind_hit.valid()) {
                        return bind_hit;
                    }
                }
            }
        } else if (ast) {
            if (const LineCol bind_hit = findLocalBindingInBlock(ast.get(), tokens.as_ref(), target_sym, max_l); bind_hit.valid()) {
                return bind_hit;
            }
        }
        return {};
    };

    // 2. Local params/returns & variable bindings on or above `q_line` (plus below `q_line` when not a call site)
    if (const LineCol prior_bind = findScopedLocalBinding(q_line); prior_bind.valid()) {
        return makeLocationResp({}, prior_bind, target_sym);
    }
    if (!is_call_site) {
        if (const LineCol later_bind = findScopedLocalBinding(0); later_bind.valid()) {
            return makeLocationResp({}, later_bind, target_sym);
        }
    }

    // 3. Enclosing classdef or local subfunctions in active buffer (including fallback token scan on syntax error)
    if (ast) {
        if (const ASTNode* local_cls = findClassNodeInAst(ast.get(), target_sym)) {
            if (const LineCol ctor = findMemberInClassNode(local_cls, tokens.as_ref(), target_sym); ctor.valid()) {
                return makeLocationResp({}, ctor, target_sym);
            }
            return makeLocationResp({}, findClassNamePos(tokens.as_ref(), local_cls), target_sym);
        }
    }
    if (const LineCol local_fn = findLocalFunctionInAstOrTokens(ast.get(), tokens.as_ref(), target_sym);
        local_fn.valid()) {
        return makeLocationResp({}, local_fn, target_sym);
    }

    // 4. Primary roots: `private/`, `active_dir`, `cwd`, `engine.path()`, static AST `addpath/genpath`, dirty/untitled tabs
    FileCandidate ext_file;
    if (findExternalMFile(
            target_sym,
            primary_roots.as_ref(),
            true,
            req.dirty_buffers.as_ref(),
            true,
            false,
            ext_file
        )) {
        const LineCol lc = inspectMFileLanding(ext_file.content.as_ref(), target_sym);
        return makeLocationResp(ext_file.path.as_ref(), lc, target_sym);
    }

    // 5. Built-in registered function without `.m` source (beats un-added subfolder index)
    if (isBuiltinSymbol(snap, target_sym)) {
        out.kind = DefinitionTargetKind::Builtin;
        out.symbol_display = keel::String::from(target_sym);
        return out;
    }

    // 6. Workspace subtree fallback (`cwd` genpath subtree + strictly downward `active_dir` subtree + clean open tabs)
    if (findExternalMFile(
            target_sym,
            getFallbackRoots(),
            false,
            req.dirty_buffers.as_ref(),
            false,
            true,
            ext_file
        )) {
        const LineCol lc = inspectMFileLanding(ext_file.content.as_ref(), target_sym);
        return makeLocationResp(ext_file.path.as_ref(), lc, target_sym);
    }

    // 6. Fallback: variable first assigned below a call/index site `arr(i)` -> ... -> `arr = ...`
    if (is_call_site) {
        if (const LineCol later_bind = findScopedLocalBinding(0); later_bind.valid()) {
            return makeLocationResp({}, later_bind, target_sym);
        }
    }

    return out;
}

void handleResolveDefinition(
    const SymbolResolverSnapshot& snap,
    const keel::ipc::Frame& req,
    keel::ipc::IpcChannel& channel
) {
    auto dec = decode_resolve_definition_req(req.bytes());
    if (dec.is_err()) {
        sendError(req.request_id, keel::as<keel::i32>(dec.error().code), "Malformed ResolveDefinitionReq", channel);
        return;
    }
    const ResolveDefinitionResponse resp = resolveSymbolDefinition(snap, dec.value());
    auto f = encode_resolve_definition_resp(req.request_id, resp);
    if (f.is_ok()) {
        keel::discard(channel.send(f.value()));
    }
}

} // namespace numkit::ide
