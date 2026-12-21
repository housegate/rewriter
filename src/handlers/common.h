// src/handlers/common.h
//
// Small helpers shared by every per-AST handler:
//  - `formatAst` wraps ClickHouse's verbose `formatWithPossiblyHidingSensitiveData`
//    with the quoting rule/style the downstream ClickHouse cluster expects.
//  - `setSuccessResponse` writes the Success code + message + statement_type
//    + sql_after_rewrite in one place.
//  - `escapeSqlLiteral` doubles single quotes for embedding a string inside
//    a single-quoted ClickHouse literal.
#pragma once

#include <Common/Exception.h>
#include <Core/Defines.h>
#include <Parsers/ASTAlterQuery.h>
#include <Parsers/ASTBackupQuery.h>
#include <Parsers/ASTCheckQuery.h>
#include <Parsers/ASTColumnsTransformers.h>
#include <Parsers/ASTSetQuery.h>
#include <Parsers/ASTShowColumnsQuery.h>
#include <Parsers/ASTShowIndexesQuery.h>
#include <Parsers/ASTShowTablesQuery.h>
#include <Parsers/ASTTTLElement.h>
#include <Parsers/ASTWatchQuery.h>
#include <Parsers/ASTWindowDefinition.h>
#include <Parsers/FieldFromAST.h>
#include <Parsers/Access/ASTCreateMaskingPolicyQuery.h>
#include <Parsers/Access/ASTCreateRowPolicyQuery.h>
#include <Parsers/IAST.h>
#include <Parsers/IParser.h>
#include <Parsers/IdentifierQuotingStyle.h>
#include <Parsers/parseQuery.h>
#include <algorithm>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "error_message_rewrite.h"
#include "rewriter.grpc.pb.h"

namespace DB::ErrorCodes {
extern const int TOO_DEEP_AST;
}

namespace rewriter_handlers {

constexpr DB::IdentifierQuotingRule  kQuotingRule  = DB::IdentifierQuotingRule::WhenNecessary;
constexpr DB::IdentifierQuotingStyle kQuotingStyle = DB::IdentifierQuotingStyle::Backticks;

// Secrets are shown: the output is the statement the backend runs, so a
// remote() password or an s3() key must reach it as written.
// ignore_redundant_parentheses: since ClickHouse 26.5 the AST remembers
// grouping parentheses the caller wrote, `(a = 1)`, and the formatter prints
// them. They are dropped, as 26.3 and the 25.8 / 26.3 backends did (the
// literal-fold markers and the fidelity measurements assume that output).
inline std::string formatAst(const DB::ASTPtr &ast) {
  return ast->formatWithPossiblyHidingSensitiveData(
    /*max_length=*/0, /*one_line=*/true, /*show_secrets=*/true,
    /*print_pretty_type_names=*/false, kQuotingRule, kQuotingStyle,
    /*ignore_redundant_parentheses=*/true);
}

// What one Rewrite request's table rewrites may add to the statement: a
// derived table (a storage-integrity or tenant-filtered system read), a
// remote() call or a physical name put in place of every reference. The
// input is bounded (REWRITER_MAX_SQL_BYTES) but a flat `FROM t, t, t, …`
// names a table every few bytes, and each reference used to expand without
// limit into AST nodes and output text. doRewrite installs one budget per
// request (RewriteExpansionBudgetScope); a rewrite site charges the text it is
// about to add plus kRewriteExpansionNodeBytes for every AST node it
// allocates and, once the budget is spent, leaves the node as it is, and
// doRewrite refuses the would-be Success. The cap is RewriteErrorMessage's
// output cap; at the node weight below it admits about 250,000 added nodes.
inline constexpr uint64_t kMaxRewriteExpansionBytes = rewriter_error::kMaxRewrittenErrorBytes;
inline constexpr uint64_t kRewriteExpansionNodeBytes = 128;
// remote('addr', 'db', 'table', 'user', 'password'): the call, its argument
// list and five literals.
inline constexpr uint64_t kRemoteCallNodes = 7;
inline constexpr std::string_view kRewrittenQueryTooLargeMessage = "rewritten query exceeds maximum supported size";

inline thread_local rewriter_error::WorkBudget *rewrite_expansion_budget = nullptr;

// False once the request's expansion budget is spent: the caller must not
// expand. True when no budget is installed.
inline bool chargeRewriteExpansion(uint64_t bytes) {
  return !rewrite_expansion_budget || rewrite_expansion_budget->charge(bytes);
}

class RewriteExpansionBudgetScope {
public:
  explicit RewriteExpansionBudgetScope(rewriter_error::WorkBudget *budget) : previous_(rewrite_expansion_budget) {
    rewrite_expansion_budget = budget;
  }
  ~RewriteExpansionBudgetScope() { rewrite_expansion_budget = previous_; }
  RewriteExpansionBudgetScope(const RewriteExpansionBudgetScope &) = delete;
  RewriteExpansionBudgetScope &operator=(const RewriteExpansionBudgetScope &) = delete;

private:
  rewriter_error::WorkBudget *previous_;
};

// ClickHouse's parser keeps some subtrees only in a field, outside
// `children`. Every policy walker (T2, T3, T5, T6, R2, the SI checks, the
// rewrite walk) iterates `children`, so a subquery, table operand, parameter,
// table function or lookup there went unexamined and unrewritten. The fields
// that can carry an expression in a statement the engine can answer Success
// for (the structural enumeration in the I1 report, from the ClickHouse
// headers and parsers):
//  - ASTWindowListElement::definition (a WINDOW clause; clone() adds it);
//  - ASTColumnsApplyTransformer::lambda / parameters (`APPLY(x -> …)`);
//  - ASTTTLElement::group_by_key / group_by_assignments (TTL `GROUP BY … SET
//    …`) and recompression_codec (`RECOMPRESS CODEC(…)`).
// ClickHouse 26.8 keeps ASTAlterCommand::refresh (`ALTER … MODIFY REFRESH …
// DEPENDS ON …`, adopted here up to 26.3) in `children`, and its clone()
// deep-copies it.
// registerFieldOnlyChildren adopts them as children right after parsing; the
// formatter keeps reading the fields, which hold the same nodes. Clone only an
// unregistered tree (clonePolicyAst): APPLY's clone copies `children` by
// pointer, so a registered tree's clone would share the original lambda.
//
// forEachFieldOnlyMember calls f on each such member of `node` that is set and
// not already one of its children.
template <typename F>
inline void forEachFieldOnlyMember(const DB::IAST &node, F &&f) {
  const auto visit = [&node, &f](const DB::ASTPtr &field) {
    if (field && std::find(node.children.begin(), node.children.end(), field) == node.children.end())
      f(field);
  };
  if (const auto *element = node.as<DB::ASTWindowListElement>()) {
    visit(element->definition);
  } else if (const auto *apply = node.as<DB::ASTColumnsApplyTransformer>()) {
    visit(apply->lambda);
    visit(apply->parameters);
  } else if (const auto *ttl = node.as<DB::ASTTTLElement>()) {
    for (const auto &key : ttl->group_by_key) visit(key);
    for (const auto &assignment : ttl->group_by_assignments) visit(assignment);
    visit(ttl->recompression_codec);
  }
}

// The SHOW trailing clauses ClickHouse keeps outside `children`:
// ASTShowTablesQuery / ASTShowColumnsQuery::where_expression and
// limit_length, ASTShowIndexesQuery::where_expression. They are not adopted
// as children: the table-reference policy reads them on purpose, through
// forEachChild, as clauses the SHOW handlers judge (R7), and adopting them
// would change which check answers first. Every walk that must see the whole
// tree visits them explicitly: the depth check below (a deep `SHOW TABLES
// WHERE 1+1+…` overflowed the stack of the recursive walks that follow it,
// security audit 2026-12-11 F-60f39cd4d0), the metadata-access walk and the
// deployment-identity walks.
template <typename F>
inline void forEachShowTrailingClause(const DB::IAST &node, F &&f) {
  const auto visit = [&f](const DB::ASTPtr &clause) {
    if (clause) f(clause);
  };
  if (const auto *show_tables = node.as<DB::ASTShowTablesQuery>()) {
    visit(show_tables->where_expression);
    visit(show_tables->limit_length);
  } else if (const auto *show_columns = node.as<DB::ASTShowColumnsQuery>()) {
    visit(show_columns->where_expression);
    visit(show_columns->limit_length);
  } else if (const auto *show_indexes = node.as<DB::ASTShowIndexesQuery>()) {
    visit(show_indexes->where_expression);
  }
}

// Every expression ClickHouse's parser keeps outside `children` in a
// statement no handler models: the SHOW trailing clauses above, a row
// policy's USING / WITH CHECK filters, a masking policy's UPDATE assignments
// and WHERE, CHECK TABLE's PARTITION, WATCH's LIMIT and BACKUP / RESTORE's
// partitions, SETTINGS and cluster host ids, and a setting value that holds
// an expression. None is adopted as a child (the
// table-reference policy answers these statements as wholes), but each can
// hold an arbitrarily deep expression that clone() and the formatter recurse
// into, so the depth check, the metadata-access walk and the identity walks
// visit them (security audit 2026-12-11 F-60f39cd4d0).
template <typename F>
inline void forEachUnadoptedExpression(const DB::IAST &node, F &&f) {
  const auto visit = [&f](const DB::ASTPtr &expression) {
    if (expression) f(expression);
  };
  forEachShowTrailingClause(node, visit);
  if (const auto *row_policy = node.as<DB::ASTCreateRowPolicyQuery>()) {
    for (const auto &filter : row_policy->filters) visit(filter.second);
  } else if (const auto *masking = node.as<DB::ASTCreateMaskingPolicyQuery>()) {
    visit(masking->update_assignments);
    visit(masking->where_condition);
  } else if (const auto *check = node.as<DB::ASTCheckTableQuery>()) {
    visit(check->partition);
  } else if (const auto *watch = node.as<DB::ASTWatchQuery>()) {
    visit(watch->limit_length);
  } else if (const auto *backup = node.as<DB::ASTBackupQuery>()) {
    for (const auto &element : backup->elements)
      if (element.partitions)
        for (const auto &partition : *element.partitions) visit(partition);
    visit(backup->settings);
    visit(backup->cluster_host_ids);
  } else if (const auto *set = node.as<DB::ASTSetQuery>()) {
    // A setting value that is an expression (`name = disk(…)`, in a query's
    // SETTINGS, a SET, a table's SETTINGS or MODIFY SETTING) is an AST held
    // inside the value's Field, which the formatter recurses into.
    for (const auto &change : set->changes) {
      DB::CustomType custom;
      if (!change.value.tryGet<DB::CustomType>(custom)
          || std::string_view(custom.getTypeName()) != DB::FieldFromASTImpl::name)
        continue;
      visit(dynamic_cast<const DB::FieldFromASTImpl &>(custom.getImpl()).ast);
    }
  }
}

inline void registerFieldOnlyChildren(DB::IAST &node) {
  forEachFieldOnlyMember(node, [&node](const DB::ASTPtr &field) { node.children.push_back(field); });
  for (const auto &child : node.children)
    if (child) registerFieldOnlyChildren(*child);
}

// Parse bounds for caller SQL: ClickHouse server's own defaults
// (max_parser_depth, max_parser_backtracks, max_ast_depth), so a statement
// these refuse is one the server would refuse too. Without them the parser
// recursed without limit and a `1+1+…+1` chain built a tree deep enough to
// overflow the stack of the rewriter's own recursive walks, killing the
// process.
inline constexpr size_t kMaxParserDepth = DB::DBMS_DEFAULT_MAX_PARSER_DEPTH;
inline constexpr size_t kMaxParserBacktracks = DB::DBMS_DEFAULT_MAX_PARSER_BACKTRACKS;
inline constexpr size_t kMaxAstDepth = 1000;

// IAST::checkDepth for a tree that may hold field-only members: iterative,
// and it descends into those members and the unadopted expressions
// (forEachUnadoptedExpression) as well as `children`, so the recursive
// walks that follow (clone, registerFieldOnlyChildren, the policy walkers) see
// a bounded tree whether or not it is registered yet. Throws TOO_DEEP_AST.
inline void checkPolicyAstDepth(const DB::IAST &root, size_t max_depth) {
  std::vector<std::pair<const DB::IAST *, size_t>> stack{{&root, 0}};
  while (!stack.empty()) {
    const auto [node, depth] = stack.back();
    stack.pop_back();
    if (depth >= max_depth)
      throw DB::Exception(DB::ErrorCodes::TOO_DEEP_AST, "AST is too deep. Maximum: {}", max_depth);
    for (const auto &child : node->children)
      if (child) stack.emplace_back(child.get(), depth + 1);
    forEachFieldOnlyMember(*node, [&stack, depth](const DB::ASTPtr &field) { stack.emplace_back(field.get(), depth + 1); });
    forEachUnadoptedExpression(*node, [&stack, depth, node](const DB::ASTPtr &expression) {
      if (std::find(node->children.begin(), node->children.end(), expression) == node->children.end())
        stack.emplace_back(expression.get(), depth + 1);
    });
  }
}

// DB::parseQuery over [begin, end) within the bounds above, the tree's depth
// (field-only members included) checked iteratively before anything walks it.
// Throws DB::Exception (TOO_DEEP_RECURSION, TOO_DEEP_AST, or the parser's own)
// like parseQuery. Keeps the (begin, end) overload so an INSERT's inline data
// still points into the caller's buffer.
inline DB::ASTPtr parseBounded(DB::IParser &parser, const char *begin, const char *end) {
  DB::ASTPtr ast = DB::parseQuery(parser, begin, end, /*description=*/"",
    /*max_query_size=*/0, kMaxParserDepth, kMaxParserBacktracks);
  if (ast) checkPolicyAstDepth(*ast, kMaxAstDepth);
  return ast;
}

// A deep copy of an UNREGISTERED parse (before registerFieldOnlyChildren),
// registered on its own. Every adopted field is deep-copied by its own
// node's clone(); a registered tree's clone would instead share them (APPLY's
// clone() copies `children` by pointer).
inline DB::ASTPtr clonePolicyAst(const DB::ASTPtr &unregistered) {
  DB::ASTPtr copy = unregistered->clone();
  registerFieldOnlyChildren(*copy);
  return copy;
}

inline void setSuccessResponse(rewriter::RewriteSQLResponse *response,
                               const std::string &sql,
                               rewriter::StatementType statement_type) {
  response->set_sql_after_rewrite(sql);
  response->set_statement_type(statement_type);
  response->set_message("success");
  response->set_code(rewriter::RewriteCode::Success);
}

// Escape `s` so it can be embedded inside a single-quoted ClickHouse string
// literal. ClickHouse honours BOTH '' and \' as an escaped quote, so a value
// ending in a backslash would otherwise escape the closing quote and swallow
// whatever follows. Backslashes are doubled BEFORE quotes (Spec I D4).
inline std::string escapeSqlLiteral(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '\'') out += "''";
    else out += c;
  }
  return out;
}

} // namespace rewriter_handlers
