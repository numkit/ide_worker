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

[[nodiscard]] bool nodeContainsLine(
    const m_lang::ASTNode* node,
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

void collectEnclosingScopes(
    const m_lang::ASTNode* root_block,
    keel::i32 target_line,
    keel::i32 total_lines,
    ScopeChain& out
) {
    if (root_block == nullptr) {
        return;
    }

    auto computeClampedSiblingEnd = [&](keel::ArrayRef<m_lang::ASTNodePtr> list, keel::usize idx, keel::i32 fallback_end) noexcept -> keel::i32 {
        const m_lang::ASTNode* cur = list[idx].get();
        keel::i32 end_l = (cur->endLine > 0) ? cur->endLine : fallback_end;
        for (keel::usize j = idx + 1u; j < list.size(); ++j) {
            const m_lang::ASTNode* nxt = list[j].get();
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

    auto scanBlockForFn = [&](auto& self, const m_lang::ASTNode* blk, keel::i32 blk_end) -> void {
        if (blk == nullptr || blk->type != NodeType::BLOCK) {
            return;
        }
        for (keel::usize i = 0u; i < blk->children.size(); ++i) {
            const m_lang::ASTNode* st = blk->children[i].get();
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
                        const m_lang::ASTNode* m = st->children[c].get();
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
    const m_lang::ASTNode* search_root = !out.functions.empty() ? out.functions.back() : root_block;
    auto findAnon = [&](auto& self, const m_lang::ASTNode* node) -> void {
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
    const m_lang::ASTNode* cls,
    keel::ArrayRef<m_lang::Token> tokens,
    keel::StringRef member
) noexcept {
    if (cls == nullptr || cls->type != NodeType::CLASSDEF_DEF || member.empty()) {
        return {};
    }
    for (keel::usize i = 0u; i < cls->children.size(); ++i) {
        const m_lang::ASTNode* ch = cls->children[i].get();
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

[[nodiscard]] const m_lang::ASTNode* findClassNodeInAst(const m_lang::ASTNode* ast, keel::StringRef class_name) noexcept {
    if (ast == nullptr) {
        return nullptr;
    }
    for (keel::usize i = 0u; i < ast->children.size(); ++i) {
        const m_lang::ASTNode* ch = ast->children[i].get();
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
    keel::StringRef member_name
) {
    const keel::Array<m_lang::Token> tokens = tokenizeSafe(content);
    const m_lang::ASTNodePtr ast = parseTokensSafe(tokens.as_ref(), /*allow_prefix_recovery=*/true);

    if (!member_name.empty() && ast) {
        if (const m_lang::ASTNode* cls = findClassNodeInAst(ast.get())) {
            if (const LineCol hit = findMemberInClassNode(cls, tokens.as_ref(), member_name); hit.valid()) {
                return hit;
            }
        }
    }

    if (ast) {
        for (keel::usize i = 0u; i < ast->children.size(); ++i) {
            const m_lang::ASTNode* ch = ast->children[i].get();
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
                    const m_lang::Token& tk = tokens[ti];
                    if (tk.type == m_lang::TokenType::END_OF_INPUT) {
                        break;
                    }
                    if (tk.type != m_lang::TokenType::COMMENT && tk.type != m_lang::TokenType::NEWLINE && tk.type != m_lang::TokenType::ELLIPSIS) {
                        return LineCol{keel::as<keel::u32>(keel::max(1, tk.line)), keel::as<keel::u32>(keel::max(1, tk.col))};
                    }
                }
            }
            break;
        }
    }

    // m_lang::Token-level fallback for primary function/classdef or first executable token.
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const m_lang::Token& tk = tokens[i];
        if (tk.type == m_lang::TokenType::END_OF_INPUT) {
            break;
        }
        if (tk.type == m_lang::TokenType::COMMENT || tk.type == m_lang::TokenType::NEWLINE || tk.type == m_lang::TokenType::ELLIPSIS) {
            continue;
        }
        if (tk.type == m_lang::TokenType::KW_FUNCTION) {
            m_lang::ASTNode fake_fn(NodeType::FUNCTION_DEF);
            fake_fn.line = tk.line;
            fake_fn.col = tk.col;
            // Find the function name identifier after optional `lhs =`.
            keel::usize scan = i + 1u;
            keel::usize eq = keel::kInvalidIndex;
            while (scan < tokens.size() && tokens[scan].type != m_lang::TokenType::NEWLINE &&
                   tokens[scan].type != m_lang::TokenType::LPAREN && tokens[scan].type != m_lang::TokenType::END_OF_INPUT) {
                if (tokens[scan].type == m_lang::TokenType::ASSIGN) {
                    eq = scan;
                    break;
                }
                ++scan;
            }
            const keel::usize s = (eq != keel::kInvalidIndex) ? (eq + 1u) : (i + 1u);
            for (keel::usize k = s; k < tokens.size() && tokens[k].type != m_lang::TokenType::NEWLINE; ++k) {
                if (tokens[k].type == m_lang::TokenType::IDENTIFIER) {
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
    keel::StringRef* out_leaf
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
    keel::u32 depth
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

    const keel::Array<m_lang::Token> cls_toks = tokenizeSafe(cls_file.content.as_ref());
    const m_lang::ASTNodePtr cls_ast = parseTokensSafe(cls_toks.as_ref(), /*allow_prefix_recovery=*/true);
    const m_lang::ASTNode* cls = findClassNodeInAst(cls_ast.get());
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

[[nodiscard]] bool isMethodStatic(const m_lang::ASTNode* fn) noexcept {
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
    const m_lang::ASTNode* block,
    keel::StringRef var_name,
    keel::i32 max_line
) {
    if (block == nullptr || var_name.empty()) {
        return {};
    }
    auto visitStmt = [&](auto& self, const m_lang::ASTNode* node, keel::i32 lim) -> keel::String {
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
                const m_lang::ASTNode* lhs = node->children[0u].get();
                const m_lang::ASTNode* rhs = node->children[1u].get();
                if (lhs != nullptr && lhs->type == NodeType::IDENTIFIER && lhs->strValue.as_ref() == var_name &&
                    rhs != nullptr && rhs->type == NodeType::CALL && !rhs->children.empty() && rhs->children[0u]) {
                    const m_lang::ASTNode* fn_node = rhs->children[0u].get();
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
    const m_lang::ASTNode* ast,
    keel::ArrayRef<m_lang::Token> tokens,
    keel::StringRef sym
) noexcept {
    if (sym.empty()) {
        return {};
    }
    if (ast != nullptr) {
        const LineCol ast_hit = [&]() noexcept -> LineCol {
            auto visit = [&](auto& self, const m_lang::ASTNode* node) noexcept -> LineCol {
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

    // m_lang::Token-level fallback for broken files: locate `function ... sym(...)` headers directly.
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        if (tokens[i].type == m_lang::TokenType::KW_FUNCTION) {
            keel::usize scan = i + 1u;
            keel::usize eq = keel::kInvalidIndex;
            while (scan < tokens.size() && tokens[scan].type != m_lang::TokenType::NEWLINE &&
                   tokens[scan].type != m_lang::TokenType::LPAREN && tokens[scan].type != m_lang::TokenType::END_OF_INPUT) {
                if (tokens[scan].type == m_lang::TokenType::ASSIGN) {
                    eq = scan;
                    break;
                }
                ++scan;
            }
            const keel::usize s = (eq != keel::kInvalidIndex) ? (eq + 1u) : (i + 1u);
            for (keel::usize k = s; k < tokens.size() && tokens[k].type != m_lang::TokenType::NEWLINE; ++k) {
                if (tokens[k].type == m_lang::TokenType::COMMENT || tokens[k].type == m_lang::TokenType::ELLIPSIS) {
                    continue;
                }
                if (tokens[k].type == m_lang::TokenType::IDENTIFIER) {
                    if (tokens[k].value.as_ref() == sym) {
                        return LineCol{keel::as<keel::u32>(tokens[k].line), keel::as<keel::u32>(tokens[k].col)};
                    }
                    break;
                }
            }
        } else if (tokens[i].type == m_lang::TokenType::KW_CLASSDEF) {
            m_lang::ASTNode fake_cls(NodeType::CLASSDEF_DEF);
            fake_cls.line = tokens[i].line;
            fake_cls.col = tokens[i].col;
            fake_cls.strValue = keel::String::from(sym);
            keel::usize k = i + 1u;
            keel::i32 pd = 0;
            for (; k < tokens.size() && tokens[k].type != m_lang::TokenType::NEWLINE; ++k) {
                if (tokens[k].type == m_lang::TokenType::LPAREN) ++pd;
                else if (tokens[k].type == m_lang::TokenType::RPAREN && pd > 0) --pd;
                else if (pd == 0 && tokens[k].type == m_lang::TokenType::IDENTIFIER) {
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


} // namespace numkit::ide::symdef_detail
