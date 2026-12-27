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

ResolveDefinitionResponse resolveSymbolDefinition(
    const SymbolResolverSnapshot& snap,
    const ResolveDefinitionRequest& req
) {
    ResolveDefinitionResponse out;
    if (req.line == 0u || req.col == 0u || req.code.empty()) {
        out.symbol_display = req.symbol.clone();
        return out;
    }

    const keel::Array<m_lang::Token> tokens = tokenizeSafe(req.code.as_ref());
    if (tokens.empty()) {
        out.symbol_display = req.symbol.clone();
        return out;
    }

    const keel::i32 q_line = keel::as<keel::i32>(req.line);
    const keel::i32 q_col = keel::as<keel::i32>(req.col);

    // 1. Locate the target identifier token at (req.line, req.col).
    keel::usize target_raw_idx = keel::kInvalidIndex;
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const m_lang::Token& tk = tokens[i];
        if (tk.type != m_lang::TokenType::IDENTIFIER || tk.line != q_line || tk.endLine != q_line) {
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
            const m_lang::Token& tk = tokens[i];
            if (tk.type == m_lang::TokenType::IDENTIFIER && tk.line == q_line && tk.value.as_ref() == req.symbol.as_ref()) {
                target_raw_idx = i;
                break;
            }
        }
    }
    if (target_raw_idx == keel::kInvalidIndex) {
        return out;
    }

    const m_lang::Token& target_tok = tokens[target_raw_idx];
    const keel::StringRef target_sym = target_tok.value.as_ref();
    out.symbol_display = keel::String::from(target_sym);

    // Build compact view of non-trivia tokens so dotted chains across `...` continuations resolve cleanly.
    keel::Array<keel::usize> compact_to_raw;
    compact_to_raw.reserve(tokens.size());
    keel::usize target_compact_idx = keel::kInvalidIndex;
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const m_lang::TokenType tt = tokens[i].type;
        if (tt == m_lang::TokenType::COMMENT || tt == m_lang::TokenType::ELLIPSIS) {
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
        if (tokens[prev_raw].type == m_lang::TokenType::DOT) {
            is_member_segment = true;
            keel::Array<keel::String> rev_chain;
            rev_chain.push_back(keel::String::from(target_sym));
            keel::usize cursor = target_compact_idx;
            while (cursor >= 2u) {
                const keel::usize dot_raw = compact_to_raw[cursor - 1u];
                if (tokens[dot_raw].type != m_lang::TokenType::DOT) {
                    break;
                }
                keel::usize lhs_pos = cursor - 2u;
                // Skip balanced indexing `(...)` or `{...}` (e.g. `cfg(1).gain`) back to root identifier.
                while (lhs_pos > 0u &&
                       (tokens[compact_to_raw[lhs_pos]].type == m_lang::TokenType::RPAREN ||
                        tokens[compact_to_raw[lhs_pos]].type == m_lang::TokenType::RBRACE)) {
                    had_subscript = true;
                    const m_lang::TokenType close_tt = tokens[compact_to_raw[lhs_pos]].type;
                    const m_lang::TokenType open_tt = (close_tt == m_lang::TokenType::RPAREN) ? m_lang::TokenType::LPAREN : m_lang::TokenType::LBRACE;
                    keel::i32 depth = 1;
                    bool matched_open = false;
                    while (lhs_pos > 0u) {
                        --lhs_pos;
                        const m_lang::TokenType cur_tt = tokens[compact_to_raw[lhs_pos]].type;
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
                if (tokens[lhs_raw].type == m_lang::TokenType::IDENTIFIER) {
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
        tokens[compact_to_raw[target_compact_idx + 1u]].type == m_lang::TokenType::LPAREN) {
        keel::i32 depth = 0;
        keel::usize after_rparen = keel::kInvalidIndex;
        for (keel::usize c = target_compact_idx + 1u; c < compact_to_raw.size(); ++c) {
            const m_lang::TokenType tt = tokens[compact_to_raw[c]].type;
            if (tt == m_lang::TokenType::LPAREN) {
                ++depth;
            } else if (tt == m_lang::TokenType::RPAREN) {
                --depth;
                if (depth == 0) {
                    after_rparen = c + 1u;
                    break;
                }
            }
        }
        is_call_site = (after_rparen == keel::kInvalidIndex ||
                        after_rparen >= compact_to_raw.size() ||
                        tokens[compact_to_raw[after_rparen]].type != m_lang::TokenType::ASSIGN);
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

    const m_lang::ASTNodePtr ast = parseTokensSafe(tokens.as_ref(), /*allow_prefix_recovery=*/true);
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
        const keel::Array<m_lang::Token> buf_toks = tokenizeSafe(buf.code.as_ref());
        const m_lang::ASTNodePtr buf_ast = parseTokensSafe(buf_toks.as_ref(), /*allow_prefix_recovery=*/true);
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
        tokens[compact_to_raw[target_compact_idx + 1u]].type == m_lang::TokenType::AT &&
        tokens[compact_to_raw[target_compact_idx + 2u]].type == m_lang::TokenType::IDENTIFIER) {
        keel::String qual_base = tokens[compact_to_raw[target_compact_idx + 2u]].value.clone();
        keel::StringRef leaf_base = qual_base.as_ref();
        keel::usize scan_c = target_compact_idx + 3u;
        while (scan_c + 1u < compact_to_raw.size() &&
               tokens[compact_to_raw[scan_c]].type == m_lang::TokenType::DOT &&
               tokens[compact_to_raw[scan_c + 1u]].type == m_lang::TokenType::IDENTIFIER) {
            qual_base.push_back('.');
            const keel::String& seg = tokens[compact_to_raw[scan_c + 1u]].value;
            qual_base.append(seg.as_ref());
            leaf_base = seg.as_ref();
            scan_c += 2u;
        }

        const m_lang::ASTNode* cur_cls = scopes.enclosingClass;
        const m_lang::ASTNode* cur_fn = !scopes.functions.empty() ? scopes.functions.back() : nullptr;
        const bool is_ctor_self =
            cur_cls != nullptr && cur_fn != nullptr &&
            cur_fn->strValue.as_ref() == cur_cls->strValue.as_ref() &&
            !cur_fn->returnNames.empty() &&
            cur_fn->returnNames[0u].as_ref() == target_sym;
        const keel::StringRef desired_member = is_ctor_self ? leaf_base : target_sym;

        if (ast && qual_base.as_ref().find('.') == keel::kInvalidIndex) {
            if (const m_lang::ASTNode* local_sup = findClassNodeInAst(ast.get(), qual_base.as_ref())) {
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
            const m_lang::ASTNode* cls = scopes.enclosingClass;
            const m_lang::ASTNode* cur_fn = !scopes.functions.empty() ? scopes.functions.back() : nullptr;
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
                        if (const m_lang::ASTNode* local_cls = findClassNodeInAst(ast.get(), chain[0u].as_ref())) {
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
                        const m_lang::ASTNode* fn = scopes.functions[fi - 1u];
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
                    if (const m_lang::ASTNode* local_cls = findClassNodeInAst(ast.get(), ctor_name.as_ref())) {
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
                        const m_lang::ASTNode* fn = scopes.functions[fi - 1u];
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
                const m_lang::ASTNode* fn = scopes.functions[fi - 1u];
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
        if (const m_lang::ASTNode* local_cls = findClassNodeInAst(ast.get(), target_sym)) {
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
