#include "workspace/symbol_definition.hpp"

#include "workspace/var_service.hpp"

#include <keel/algo.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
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

SymbolResolverSnapshot buildSymbolResolverSnapshot(const Engine& engine) {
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
    const keel::String na = keel::path_normalize(a);
    const keel::String nb = keel::path_normalize(b);
#ifdef _WIN32
    return na.as_ref().equals_ignore_ascii_case(nb.as_ref());
#else
    return na == nb;
#endif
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
        if (!buf.file_path.empty() && samePathNormalized(buf.file_path.as_ref(), file_path)) {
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

[[nodiscard]] keel::Array<keel::String> collectSearchRoots(
    keel::StringRef active_dir,
    const SymbolResolverSnapshot& snap
) {
    keel::Array<keel::String> roots;
    auto pushUniqueRoot = [&](keel::StringRef dir) {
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
    };
    pushUniqueRoot(active_dir);
    pushUniqueRoot(snap.cwd.as_ref());
    for (keel::usize i = 0u; i < snap.search_paths.size(); ++i) {
        pushUniqueRoot(snap.search_paths[i].as_ref());
    }
    return roots;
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
    keel::StringRef active_dir,
    const SymbolResolverSnapshot& snap,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    FileCandidate& out
) {
    if (stem.empty()) {
        return false;
    }
    const keel::Array<keel::String> roots = collectSearchRoots(active_dir, snap);
    const keel::String plain_rel = keel::format("{}.m", stem);
    if (tryOpenRelPathInRoots(roots.as_ref(), plain_rel.as_ref(), true, stem, dirty_buffers, out)) {
        return true;
    }
    const keel::String cls_rel = keel::format("@{}/{}.m", stem, stem);
    if (tryOpenRelPathInRoots(roots.as_ref(), cls_rel.as_ref(), false, {}, dirty_buffers, out)) {
        return true;
    }

    // Also resolve unsaved open tabs (e.g. `helper.m` or untitled tabs) matching `stem`.
    for (keel::usize i = 0u; i < dirty_buffers.size(); ++i) {
        const WireOpenBuffer& buf = dirty_buffers[i];
        const keel::StringRef id_str = !buf.file_path.empty() ? buf.file_path.as_ref() : buf.title.as_ref();
        if (id_str.empty()) {
            continue;
        }
        const keel::String buf_stem = stripExtensionStem(id_str);
#ifdef _WIN32
        const bool stem_match = buf_stem.as_ref().equals_ignore_ascii_case(stem);
#else
        const bool stem_match = (buf_stem.as_ref() == stem);
#endif
        if (stem_match) {
            out.path = keel::String::from(id_str);
            out.content = buf.code.clone();
            return true;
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
    keel::StringRef active_dir,
    const SymbolResolverSnapshot& snap,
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

    const keel::Array<keel::String> roots = collectSearchRoots(active_dir, snap);
    const keel::String pkg_dir = buildPackageRelDir(pkg_parts.as_ref());
    if (pkg_dir.empty()) {
        return findExternalMFile(leaf_class, active_dir, snap, dirty_buffers, out_file);
    }
    const keel::String rel1 = keel::format("{}/{}.m", pkg_dir, leaf_class);
    const keel::String rel2 = keel::format("{}/@{}/{}.m", pkg_dir, leaf_class, leaf_class);
    return tryOpenRelPathInRoots(roots.as_ref(), rel1.as_ref(), false, {}, dirty_buffers, out_file) ||
           tryOpenRelPathInRoots(roots.as_ref(), rel2.as_ref(), false, {}, dirty_buffers, out_file);
}

[[nodiscard]] bool findClassFileAndResolveMember(
    keel::StringRef qualified_class,
    keel::StringRef member_name,
    keel::StringRef active_dir,
    const SymbolResolverSnapshot& snap,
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

    const keel::Array<keel::String> roots = collectSearchRoots(active_dir, snap);
    const keel::String pkg_dir = buildPackageRelDir(pkg_parts.as_ref());

    // 1. Standalone method file inside `@ClassName/member.m` (or `+pkg/@ClassName/member.m`)
    {
        FileCandidate method_file;
        const keel::String method_rel = pkg_dir.empty()
            ? keel::format("@{}/{}.m", leaf_class, member_name)
            : keel::format("{}/@{}/{}.m", pkg_dir, leaf_class, member_name);
        if (tryOpenRelPathInRoots(roots.as_ref(), method_rel.as_ref(), false, {}, dirty_buffers, method_file)) {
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
    if (!findClassFileByQualifiedName(qualified_class, active_dir, snap, dirty_buffers, cls_file)) {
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
                active_dir,
                snap,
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
                active_dir.as_ref(),
                snap,
                req.dirty_buffers.as_ref(),
                sup_res
            )) {
            return sup_res;
        }
        if (is_ctor_self) {
            FileCandidate sup_file;
            if (findClassFileByQualifiedName(
                    qual_base.as_ref(),
                    active_dir.as_ref(),
                    snap,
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
                            active_dir.as_ref(),
                            snap,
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
                const keel::Array<keel::String> roots = collectSearchRoots(active_dir.as_ref(), snap);
                keel::ArrayRef<keel::String> pkg_segs(chain.data(), chain.size() - 1u);
                const keel::String pkg_dir = buildPackageRelDir(pkg_segs);

                // 2a. Package function/class `+pkg1/+pkg2/.../target_sym.m` or `@target_sym/target_sym.m`
                {
                    FileCandidate pkg_file;
                    const keel::String rel1 = keel::format("{}/{}.m", pkg_dir, target_sym);
                    const keel::String rel2 = keel::format("{}/@{}/{}.m", pkg_dir, target_sym, target_sym);
                    if (tryOpenRelPathInRoots(roots.as_ref(), rel1.as_ref(), false, {}, req.dirty_buffers.as_ref(), pkg_file) ||
                        tryOpenRelPathInRoots(roots.as_ref(), rel2.as_ref(), false, {}, req.dirty_buffers.as_ref(), pkg_file)) {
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
                                        active_dir.as_ref(),
                                        snap,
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
                            active_dir.as_ref(),
                            snap,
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
                            active_dir.as_ref(),
                            snap,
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

    // 4. External `.m` files and unsaved open buffers (`private/`, `active_dir`, `cwd`, `path()`)
    FileCandidate ext_file;
    if (findExternalMFile(target_sym, active_dir.as_ref(), snap, req.dirty_buffers.as_ref(), ext_file)) {
        const LineCol lc = inspectMFileLanding(ext_file.content.as_ref(), target_sym);
        return makeLocationResp(ext_file.path.as_ref(), lc, target_sym);
    }

    // 5. Built-in registered function without `.m` source
    if (isBuiltinSymbol(snap, target_sym)) {
        out.kind = DefinitionTargetKind::Builtin;
        out.symbol_display = keel::String::from(target_sym);
        return out;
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
