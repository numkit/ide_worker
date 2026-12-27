#include "workspace/symbol_definition_internal.hpp"

#include "workspace/var_service.hpp"

#include <keel/algo.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/sync.h>
#include <keel/time.h>
#include <numkit/m_lang/parser.hpp>

namespace numkit::ide {
using namespace symdef_detail;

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


namespace symdef_detail {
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


} // namespace symdef_detail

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
    bool has_racy_dir = false;
    keel::u64 cached_at_ns = 0ULL;
    keel::Array<keel::String> dirs{};
    keel::Array<keel::i64> dir_mtimes_ns{};
};

constexpr keel::usize kGenpathCacheCap = 8u;
constexpr keel::u64 kGenpathCacheTtlNs = 1500ULL * 1000000ULL;

[[nodiscard]] bool isRacyDirMtime(keel::i64 snap_wall_ns, keel::i64 dir_mtime_ns) noexcept {
    constexpr keel::i64 kOneSecNs = 1000000000LL;
    constexpr keel::i64 kSubsecRacyWindowNs = 50LL * 1000000LL;
    constexpr keel::i64 kCoarseRacyWindowNs = 2LL * kOneSecNs;
    const keel::i64 window = ((dir_mtime_ns % kOneSecNs) == 0LL)
        ? kCoarseRacyWindowNs
        : kSubsecRacyWindowNs;
    const keel::i64 diff = (snap_wall_ns >= dir_mtime_ns)
        ? (snap_wall_ns - dir_mtime_ns)
        : (dir_mtime_ns - snap_wall_ns);
    return diff <= window;
}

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
    const auto root_st = keel::fs_stat(root_norm.as_ref());
    if (!root_st.is_ok() || !root_st.value().is_dir) {
        return;
    }
    const keel::i64 root_mtime_ns = root_st.value().mtime_ns;
    const keel::u64 now_ns = keel::monotonic_ns();

    keel::Array<keel::String> cached_dirs;
    keel::Array<keel::i64> cached_mtimes;
    bool has_candidate = false;
    {
        keel::LockGuard<keel::Mutex> lock(g_genpathCacheMutex);
        for (keel::usize i = 0u; i < g_genpathCache.size(); ++i) {
            const GenpathCacheEntry& e = g_genpathCache[i];
            if (pathEqAscii(e.root_norm.as_ref(), root_norm.as_ref()) &&
                e.max_depth == max_depth &&
                e.max_dirs == max_dirs &&
                !e.has_racy_dir &&
                !e.dirs.empty() &&
                e.dirs.size() == e.dir_mtimes_ns.size() &&
                e.dir_mtimes_ns[0u] == root_mtime_ns &&
                now_ns >= e.cached_at_ns &&
                (now_ns - e.cached_at_ns) <= kGenpathCacheTtlNs) {
                cached_dirs.reserve(e.dirs.size());
                cached_mtimes.reserve(e.dir_mtimes_ns.size());
                for (keel::usize k = 0u; k < e.dirs.size(); ++k) {
                    cached_dirs.push_back(e.dirs[k].clone());
                    cached_mtimes.push_back(e.dir_mtimes_ns[k]);
                }
                has_candidate = true;
                break;
            }
        }
    }

    if (has_candidate) {
        bool valid = true;
        for (keel::usize k = 1u; k < cached_dirs.size(); ++k) {
            const auto st = keel::fs_stat(cached_dirs[k].as_ref());
            if (!st.is_ok() || !st.value().is_dir || st.value().mtime_ns != cached_mtimes[k]) {
                valid = false;
                break;
            }
        }
        if (valid) {
            appendUniqueDirs(out_dirs, cached_dirs.as_ref(), max_dirs);
            return;
        }
    }

    const keel::i64 snap_wall_ns = keel::wall_clock_ns();
    keel::Array<keel::String> fresh;
    collectMatlabGenpathDirs(root_norm.as_ref(), fresh, max_depth, max_dirs);
    keel::Array<keel::i64> fresh_mtimes;
    fresh_mtimes.reserve(fresh.size());
    bool any_racy = false;
    for (keel::usize i = 0u; i < fresh.size(); ++i) {
        const auto st = keel::fs_stat(fresh[i].as_ref());
        if (!st.is_ok() || !st.value().is_dir) {
            fresh_mtimes.push_back(0LL);
            any_racy = true;
        } else {
            const keel::i64 mt = st.value().mtime_ns;
            fresh_mtimes.push_back(mt);
            if (isRacyDirMtime(snap_wall_ns, mt)) {
                any_racy = true;
            }
        }
    }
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
        entry.has_racy_dir = any_racy;
        entry.cached_at_ns = store_ns;
        entry.dirs.reserve(fresh.size());
        entry.dir_mtimes_ns.reserve(fresh_mtimes.size());
        for (keel::usize i = 0u; i < fresh.size(); ++i) {
            entry.dirs.push_back(fresh[i].clone());
            entry.dir_mtimes_ns.push_back(fresh_mtimes[i]);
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


namespace symdef_detail {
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

[[nodiscard]] keel::Array<m_lang::Token> tokenizeSafe(keel::StringRef src) {
    try {
        m_lang::Lexer lex(src);
        return lex.tokenize();
    } catch (...) {
        return {};
    }
}

[[nodiscard]] m_lang::ASTNodePtr parseTokensSafe(keel::ArrayRef<m_lang::Token> raw_tokens, bool allow_prefix_recovery) {
    if (raw_tokens.empty()) {
        return nullptr;
    }
    try {
        m_lang::Parser p(raw_tokens);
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
        if (raw_tokens[i].type == m_lang::TokenType::NEWLINE) {
            nl_ends.push_back(i + 1u);
        }
    }
    keel::usize checked = 0u;
    for (keel::usize k = nl_ends.size(); k > 0u && checked < 24u; --k, ++checked) {
        const keel::usize prefix_len = nl_ends[k - 1u];
        if (prefix_len == 0u || prefix_len >= raw_tokens.size()) {
            continue;
        }
        keel::Array<m_lang::Token> sub;
        sub.reserve(prefix_len + 1u);
        for (keel::usize i = 0u; i < prefix_len; ++i) {
            sub.push_back(raw_tokens[i].clone());
        }
        m_lang::Token eof_tok;
        eof_tok.type = m_lang::TokenType::END_OF_INPUT;
        eof_tok.line = raw_tokens[prefix_len - 1u].line;
        eof_tok.col = raw_tokens[prefix_len - 1u].endCol;
        eof_tok.endLine = eof_tok.line;
        eof_tok.endCol = eof_tok.col;
        sub.push_back(keel::move(eof_tok));
        try {
            m_lang::Parser p(keel::move(sub));
            m_lang::ASTNodePtr ast = p.parse();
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
    bool* out_from_dirty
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


} // namespace symdef_detail

} // namespace numkit::ide
