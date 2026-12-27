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


[[nodiscard]] LineCol findTokenIdentInRange(
    keel::ArrayRef<m_lang::Token> tokens,
    keel::StringRef name,
    keel::i32 start_line,
    keel::i32 end_line,
    keel::i32 after_line,
    keel::i32 after_col
) noexcept {
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const m_lang::Token& tok = tokens[i];
        if (tok.line < start_line) {
            continue;
        }
        if (end_line > 0 && tok.line > end_line) {
            break;
        }
        if (tok.line < after_line || (tok.line == after_line && tok.col < after_col)) {
            continue;
        }
        if (tok.type == m_lang::TokenType::IDENTIFIER && tok.value.as_ref() == name) {
            return LineCol{keel::as<keel::u32>(tok.line), keel::as<keel::u32>(tok.col)};
        }
    }
    return {};
}

[[nodiscard]] LineCol findFunctionNamePosInHeader(
    keel::ArrayRef<m_lang::Token> tokens,
    const m_lang::ASTNode* fn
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
        if (tokens[idx].type == m_lang::TokenType::KW_FUNCTION) {
            ++idx;
            break;
        }
        if (tokens[idx].type == m_lang::TokenType::IDENTIFIER && tokens[idx].value.as_ref() == lookup_name) {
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
        const m_lang::TokenType tt = tokens[scan].type;
        if (tt == m_lang::TokenType::NEWLINE || tt == m_lang::TokenType::SEMICOLON || tt == m_lang::TokenType::END_OF_INPUT) {
            break;
        }
        if (tt == m_lang::TokenType::ELLIPSIS || tt == m_lang::TokenType::COMMENT) {
            ++scan;
            continue;
        }
        if (tt == m_lang::TokenType::ASSIGN) {
            eq_pos = scan;
            break;
        }
        if (tt == m_lang::TokenType::LPAREN) {
            break;
        }
        ++scan;
    }
    keel::usize name_search_start = (eq_pos != keel::kInvalidIndex) ? (eq_pos + 1u) : idx;
    for (keel::usize k = name_search_start; k < tokens.size(); ++k) {
        const m_lang::Token& tk = tokens[k];
        if (tk.type == m_lang::TokenType::END_OF_INPUT || tk.type == m_lang::TokenType::NEWLINE) {
            break;
        }
        if (tk.type == m_lang::TokenType::COMMENT || tk.type == m_lang::TokenType::ELLIPSIS) {
            continue;
        }
        if (tk.type == m_lang::TokenType::IDENTIFIER && tk.value.as_ref() == lookup_name) {
            return LineCol{keel::as<keel::u32>(tk.line), keel::as<keel::u32>(tk.col)};
        }
    }
    return LineCol{keel::as<keel::u32>(keel::max(1, fn->line)), keel::as<keel::u32>(keel::max(1, fn->col))};
}

[[nodiscard]] LineCol findClassNamePos(keel::ArrayRef<m_lang::Token> tokens, const m_lang::ASTNode* cls) noexcept {
    if (cls == nullptr || cls->type != NodeType::CLASSDEF_DEF) {
        return {};
    }
    keel::usize i = 0u;
    while (i < tokens.size() && tokens[i].line < cls->line) {
        ++i;
    }
    while (i < tokens.size() && tokens[i].type != m_lang::TokenType::KW_CLASSDEF && tokens[i].line <= cls->line + 1) {
        ++i;
    }
    if (i < tokens.size() && tokens[i].type == m_lang::TokenType::KW_CLASSDEF) {
        ++i;
        keel::i32 paren_depth = 0;
        for (; i < tokens.size(); ++i) {
            const m_lang::Token& tk = tokens[i];
            if (tk.type == m_lang::TokenType::END_OF_INPUT) {
                break;
            }
            if (tk.type == m_lang::TokenType::LPAREN) {
                ++paren_depth;
            } else if (tk.type == m_lang::TokenType::RPAREN && paren_depth > 0) {
                --paren_depth;
            } else if (paren_depth == 0 && tk.type == m_lang::TokenType::IDENTIFIER && tk.value.as_ref() == cls->strValue.as_ref()) {
                return LineCol{keel::as<keel::u32>(tk.line), keel::as<keel::u32>(tk.col)};
            } else if (paren_depth == 0 && tk.type == m_lang::TokenType::NEWLINE) {
                break;
            }
        }
    }
    return LineCol{keel::as<keel::u32>(keel::max(1, cls->line)), keel::as<keel::u32>(keel::max(1, cls->col))};
}

[[nodiscard]] LineCol findFunctionParamOrReturnPos(
    keel::ArrayRef<m_lang::Token> tokens,
    const m_lang::ASTNode* fn,
    keel::StringRef sym
) noexcept {
    if (fn == nullptr || fn->type != NodeType::FUNCTION_DEF || sym.empty()) {
        return {};
    }
    // Check `arguments` blocks first (MATLAB prefers typed/declared entry if duplicated).
    if (!fn->children.empty() && fn->children[0u] && fn->children[0u]->type == NodeType::BLOCK) {
        const m_lang::ASTNode* body = fn->children[0u].get();
        for (keel::usize i = 0u; i < body->children.size(); ++i) {
            const m_lang::ASTNode* st = body->children[i].get();
            if (st != nullptr && st->type == NodeType::ARGUMENTS_BLOCK) {
                for (keel::usize a = 0u; a < st->children.size(); ++a) {
                    const m_lang::ASTNode* arg = st->children[a].get();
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
        const m_lang::Token& tk = tokens[i];
        if (!seen_func_kw) {
            if (tk.line >= fn->line && tk.type == m_lang::TokenType::KW_FUNCTION) {
                seen_func_kw = true;
            }
            continue;
        }
        if (tk.type == m_lang::TokenType::NEWLINE || tk.type == m_lang::TokenType::END_OF_INPUT) {
            break;
        }
        if (tk.type == m_lang::TokenType::COMMENT || tk.type == m_lang::TokenType::ELLIPSIS) {
            continue;
        }
        if (tk.type == m_lang::TokenType::IDENTIFIER && tk.value.as_ref() == sym) {
            // Skip function name token unless param/return explicitly shares the name.
            bool matches_fn_name = (sym == fn->strValue.as_ref());
            if (!matches_fn_name) {
                return LineCol{keel::as<keel::u32>(tk.line), keel::as<keel::u32>(tk.col)};
            }
            // If param/return shares the function's own name, verify it sits inside [...] or (...).
            for (keel::usize p = i; p > 0u; --p) {
                const m_lang::TokenType pt = tokens[p - 1u].type;
                if (pt == m_lang::TokenType::LBRACKET || pt == m_lang::TokenType::LPAREN || pt == m_lang::TokenType::COMMA) {
                    return LineCol{keel::as<keel::u32>(tk.line), keel::as<keel::u32>(tk.col)};
                }
                if (pt == m_lang::TokenType::KW_FUNCTION || pt == m_lang::TokenType::ASSIGN) {
                    break;
                }
            }
        }
    }
    return {};
}

[[nodiscard]] const m_lang::ASTNode* extractRootIdentNode(const m_lang::ASTNode* lhs) noexcept {
    const m_lang::ASTNode* cur = lhs;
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

[[nodiscard]] const m_lang::ASTNode* matchDottedFieldLhs(
    const m_lang::ASTNode* lhs,
    keel::ArrayRef<keel::String> chain
) noexcept {
    if (lhs == nullptr || chain.size() < 2u) {
        return nullptr;
    }
    const m_lang::ASTNode* cur = lhs;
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
    const m_lang::ASTNode* outermost_field = cur;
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
    keel::ArrayRef<m_lang::Token> tokens,
    const m_lang::ASTNode* field_node,
    keel::StringRef field_name
) noexcept {
    if (field_node == nullptr || field_name.empty()) {
        return {};
    }
    const keel::i32 min_line = keel::max(1, field_node->line);
    const keel::i32 max_line = keel::max(min_line + 4, field_node->endLine);
    LineCol best{};
    for (keel::usize i = 0u; i < tokens.size(); ++i) {
        const m_lang::Token& tk = tokens[i];
        if (tk.line < min_line) {
            continue;
        }
        if (tk.line > max_line || tk.type == m_lang::TokenType::ASSIGN || tk.type == m_lang::TokenType::END_OF_INPUT) {
            break;
        }
        if (tk.type == m_lang::TokenType::DOT) {
            for (keel::usize k = i + 1u; k < tokens.size() && tokens[k].line <= max_line; ++k) {
                const m_lang::TokenType ntt = tokens[k].type;
                if (ntt == m_lang::TokenType::COMMENT || ntt == m_lang::TokenType::ELLIPSIS || ntt == m_lang::TokenType::NEWLINE) {
                    continue;
                }
                if (ntt == m_lang::TokenType::IDENTIFIER && tokens[k].value.as_ref() == field_name) {
                    best = LineCol{keel::as<keel::u32>(tokens[k].line), keel::as<keel::u32>(tokens[k].col)};
                }
                break;
            }
        }
    }
    return best;
}

[[nodiscard]] LineCol findStructFieldAssignInBlock(
    const m_lang::ASTNode* block,
    keel::ArrayRef<m_lang::Token> tokens,
    keel::ArrayRef<keel::String> chain,
    keel::i32 max_line
) noexcept {
    if (block == nullptr || chain.size() < 2u) {
        return {};
    }
    const keel::StringRef tail_field = chain[chain.size() - 1u].as_ref();
    auto visitStmt = [&](auto& self, const m_lang::ASTNode* node, keel::i32 lim) noexcept -> LineCol {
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
                if (const m_lang::ASTNode* fn = matchDottedFieldLhs(node->children[0u].get(), chain)) {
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
                if (const m_lang::ASTNode* fn = matchDottedFieldLhs(node->lhsTargets[i].get(), chain)) {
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
    const m_lang::ASTNode* block,
    keel::ArrayRef<m_lang::Token> tokens,
    keel::StringRef sym,
    keel::i32 max_line
) noexcept {
    if (block == nullptr || sym.empty()) {
        return {};
    }

    auto visitStmt = [&](auto& self, const m_lang::ASTNode* node, keel::i32 lim) noexcept -> LineCol {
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
                if (const m_lang::ASTNode* root_id = extractRootIdentNode(node->children[0u].get())) {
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
                    if (const m_lang::ASTNode* root_id = extractRootIdentNode(node->lhsTargets[i].get())) {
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
                        tokens[i].type == m_lang::TokenType::KW_CATCH) {
                        for (keel::usize k = i + 1u; k < tokens.size() && tokens[k].line <= end_l; ++k) {
                            if (tokens[k].type == m_lang::TokenType::NEWLINE) {
                                break;
                            }
                            if (tokens[k].type == m_lang::TokenType::IDENTIFIER && tokens[k].value.as_ref() == sym) {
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


} // namespace numkit::ide::symdef_detail
