#pragma once

#include "workspace/symbol_definition.hpp"

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/m_lang/ast.hpp>
#include <numkit/m_lang/lexer.hpp>
#include <numkit/m_lang/parser.hpp>

namespace numkit::ide::symdef_detail {

using m_lang::ASTNode;
using m_lang::ASTNodePtr;
using m_lang::Lexer;
using m_lang::NodeType;
using m_lang::Parser;
using m_lang::Token;
using m_lang::TokenType;

struct FileCandidate {
    keel::String path{};
    keel::String content{};
};

struct LineCol {
    keel::u32 line = 0u;
    keel::u32 col = 0u;
    [[nodiscard]] bool valid() const noexcept { return line > 0u && col > 0u; }
};

struct ScopeChain {
    keel::Array<const ASTNode*> functions{}; // outermost -> innermost
    const ASTNode* enclosingClass = nullptr;
    const ASTNode* enclosingAnonFunc = nullptr;
};

[[nodiscard]] bool pathEqAscii(keel::StringRef a, keel::StringRef b) noexcept;
[[nodiscard]] bool shouldSkipGenpathSubdir(keel::StringRef name) noexcept;
[[nodiscard]] keel::String stripTrailingSlashesKeepRoot(keel::StringRef norm);

[[nodiscard]] bool isBuiltinSymbol(const SymbolResolverSnapshot& snap, keel::StringRef sym) noexcept;
[[nodiscard]] bool isIdentCharAscii(char c) noexcept;
[[nodiscard]] bool isValidIdentName(keel::StringRef s) noexcept;
[[nodiscard]] bool hasDirSeparator(keel::StringRef p) noexcept;
[[nodiscard]] bool samePathNormalized(keel::StringRef a, keel::StringRef b);
[[nodiscard]] keel::String stripExtensionStem(keel::StringRef path_or_name);
[[nodiscard]] keel::Array<Token> tokenizeSafe(keel::StringRef src);
[[nodiscard]] ASTNodePtr parseTokensSafe(keel::ArrayRef<Token> raw_tokens, bool allow_prefix_recovery);
[[nodiscard]] bool findSourceFileContent(
    keel::StringRef file_path,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    keel::String& out_content,
    bool* out_from_dirty = nullptr
);

void appendUniqueRoot(keel::Array<keel::String>& roots, keel::StringRef dir);
void appendUniqueRoots(keel::Array<keel::String>& roots, keel::ArrayRef<keel::String> more);
[[nodiscard]] bool isAddpathOptionToken(keel::StringRef s) noexcept;
void appendSplitPathEntries(
    keel::StringRef raw,
    keel::StringRef base_dir,
    bool resolve_relative,
    keel::Array<keel::String>& out
);
void extractStaticAddpathDirs(
    const ASTNode* ast,
    keel::StringRef script_file,
    keel::StringRef script_dir,
    keel::StringRef fallback_cwd,
    keel::Array<keel::String>& io_dirs
);
[[nodiscard]] bool tryOpenRelPathInRoots(
    keel::ArrayRef<keel::String> roots,
    keel::StringRef rel_path,
    bool check_private_first,
    keel::StringRef stem_for_private,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    FileCandidate& out
);
[[nodiscard]] bool findExternalMFile(
    keel::StringRef stem,
    keel::ArrayRef<keel::String> roots,
    bool check_private_in_first_root,
    keel::ArrayRef<WireOpenBuffer> open_buffers,
    bool check_dirty_or_untitled_tabs,
    bool check_clean_saved_tabs,
    FileCandidate& out
);
[[nodiscard]] keel::String buildPackageRelDir(keel::ArrayRef<keel::String> pkg_segments);

[[nodiscard]] LineCol findTokenIdentInRange(
    keel::ArrayRef<Token> tokens,
    keel::StringRef name,
    keel::i32 start_line,
    keel::i32 end_line,
    keel::i32 after_line = 0,
    keel::i32 after_col = 0
) noexcept;
[[nodiscard]] LineCol findFunctionNamePosInHeader(
    keel::ArrayRef<Token> tokens,
    const ASTNode* fn
) noexcept;
[[nodiscard]] LineCol findClassNamePos(keel::ArrayRef<Token> tokens, const ASTNode* cls) noexcept;
[[nodiscard]] LineCol findFunctionParamOrReturnPos(
    keel::ArrayRef<Token> tokens,
    const ASTNode* fn,
    keel::StringRef sym
) noexcept;
[[nodiscard]] const ASTNode* extractRootIdentNode(const ASTNode* lhs) noexcept;
[[nodiscard]] const ASTNode* matchDottedFieldLhs(
    const ASTNode* lhs,
    keel::ArrayRef<keel::String> chain
) noexcept;
[[nodiscard]] LineCol findFieldTokenOnAssign(
    keel::ArrayRef<Token> tokens,
    const ASTNode* field_node,
    keel::StringRef field_name
) noexcept;
[[nodiscard]] LineCol findStructFieldAssignInBlock(
    const ASTNode* block,
    keel::ArrayRef<Token> tokens,
    keel::ArrayRef<keel::String> chain,
    keel::i32 max_line = 0
) noexcept;
[[nodiscard]] LineCol findLocalBindingInBlock(
    const ASTNode* block,
    keel::ArrayRef<Token> tokens,
    keel::StringRef sym,
    keel::i32 max_line = 0
) noexcept;

[[nodiscard]] bool nodeContainsLine(
    const ASTNode* node,
    keel::i32 line,
    keel::i32 clamped_end_line
) noexcept;
void collectEnclosingScopes(
    const ASTNode* root_block,
    keel::i32 target_line,
    keel::i32 total_lines,
    ScopeChain& out
);
[[nodiscard]] LineCol findMemberInClassNode(
    const ASTNode* cls,
    keel::ArrayRef<Token> tokens,
    keel::StringRef member
) noexcept;
[[nodiscard]] const ASTNode* findClassNodeInAst(const ASTNode* ast, keel::StringRef class_name = {}) noexcept;
[[nodiscard]] LineCol inspectMFileLanding(
    keel::StringRef content,
    keel::StringRef member_name = {}
);
[[nodiscard]] bool findClassFileByQualifiedName(
    keel::StringRef qualified_class,
    keel::ArrayRef<keel::String> roots,
    bool check_private_in_first_root,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    FileCandidate& out_file,
    keel::StringRef* out_leaf = nullptr
);
[[nodiscard]] bool findClassFileAndResolveMember(
    keel::StringRef qualified_class,
    keel::StringRef member_name,
    keel::ArrayRef<keel::String> roots,
    bool check_private_in_first_root,
    keel::ArrayRef<WireOpenBuffer> dirty_buffers,
    ResolveDefinitionResponse& out,
    keel::u32 depth = 0u
);
[[nodiscard]] bool isMethodStatic(const ASTNode* fn) noexcept;
[[nodiscard]] keel::String findFirstConstructorTypeInBlock(
    const ASTNode* block,
    keel::StringRef var_name,
    keel::i32 max_line = 0
);
[[nodiscard]] LineCol findLocalFunctionInAstOrTokens(
    const ASTNode* ast,
    keel::ArrayRef<Token> tokens,
    keel::StringRef sym
) noexcept;
[[nodiscard]] ResolveDefinitionResponse makeLocationResp(
    keel::StringRef target_file,
    LineCol lc,
    keel::StringRef disp
);

} // namespace numkit::ide::symdef_detail
