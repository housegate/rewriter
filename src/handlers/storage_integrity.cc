// src/handlers/storage_integrity.cc — housegate Spec G policy helpers.
#include "handlers/storage_integrity.h"
#include "handlers/system_tables.h"

#include <Parsers/ASTBackupQuery.h>
#include <Parsers/ASTColumnsTransformers.h>
#include <Parsers/ASTCreateQuery.h>
#include <Parsers/ASTDictionary.h>
#include <Parsers/ASTDropQuery.h>
#include <Parsers/ASTInsertQuery.h>
#include <Parsers/ASTQueryWithTableAndOutput.h>
#include <Parsers/ASTRenameQuery.h>
#include <Parsers/ASTExpressionList.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/ASTFunctionWithKeyValueArguments.h>
#include <Parsers/ASTIdentifier.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/ASTSelectIntersectExceptQuery.h>
#include <Parsers/ASTSelectQuery.h>
#include <Parsers/ASTSelectWithUnionQuery.h>
#include <Parsers/ASTShowColumnsQuery.h>
#include <Parsers/ASTShowIndexesQuery.h>
#include <Parsers/ASTShowTablesQuery.h>
#include <Parsers/ASTSubquery.h>
#include <Parsers/ASTSystemQuery.h>
#include <Parsers/ASTViewTargets.h>
#include <Parsers/ASTTablesInSelectQuery.h>
#include <Parsers/ASTWithElement.h>
#include <Parsers/ParserSelectWithUnionQuery.h>
#include <Parsers/Lexer.h>
#include <Parsers/parseQuery.h>

#include <algorithm>
#include <iostream>
#include <cctype>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "ASTTransformers.h"
#include "handlers/common.h"
#include "handlers/cte_scope.h"
#include "handlers/name_rewrite.h"
#include "handlers/table_reference.h"

namespace rewriter_handlers {

namespace {

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

bool simpleIdentifier(const std::string &value) {
  if (value.empty()) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    const bool alpha = std::isalpha(c) != 0 || c == '_';
    const bool digit = std::isdigit(c) != 0;
    if (!alpha && !(i > 0 && digit)) return false;
  }
  return true;
}

bool splitExactQualified(const std::string &value, std::string *database, std::string *table) {
  const auto dot = value.find('.');
  if (dot == std::string::npos || value.find('.', dot + 1) != std::string::npos) return false;
  const std::string db = value.substr(0, dot);
  const std::string tbl = value.substr(dot + 1);
  if (!simpleIdentifier(db) || !simpleIdentifier(tbl)) return false;
  if (database) *database = db;
  if (table) *table = tbl;
  return true;
}

std::pair<std::string, std::string> splitPhysical(const std::string &value) {
  const auto dot = value.find('.');
  if (dot == std::string::npos) return {"", value};
  return {value.substr(0, dot), value.substr(dot + 1)};
}

bool needsQuoting(const std::string &value) {
  return !simpleIdentifier(value);
}

std::string quoteIdent(const std::string &value) {
  if (!needsQuoting(value)) return value;
  std::string out = "`";
  for (char c : value) {
    if (c == '`')
      out += "``";
    else
      out += c;
  }
  out += '`';
  return out;
}

std::string quotePhysical(const std::string &value) {
  const auto [database, table] = splitPhysical(value);
  return database.empty() ? quoteIdent(table) : quoteIdent(database) + "." + quoteIdent(table);
}

std::optional<std::string> staticNamespaceArg(const DB::ASTPtr &arg) {
  if (!arg) return std::nullopt;
  if (const auto *literal = arg->as<DB::ASTLiteral>()) {
    if (literal->value.getType() == DB::Field::Types::String)
      return literal->value.safeGet<String>();
    return std::nullopt;
  }
  if (const auto *identifier = arg->as<DB::ASTIdentifier>()) return identifier->name();
  return std::nullopt;
}

bool isCurrentDatabaseArg(const DB::ASTPtr &arg) {
  const auto *fn = arg ? arg->as<DB::ASTFunction>() : nullptr;
  return fn && lower(fn->name) == "currentdatabase";
}

const DB::ASTs &functionArgs(const DB::ASTFunction &fn) {
  static const DB::ASTs empty;
  if (!fn.arguments) return empty;
  return fn.arguments->children;
}

NamespaceRef decodeSingle(
  NamespaceRefSource source, const std::string &name, const DB::ASTPtr &arg) {
  NamespaceRef ref{source, name};
  ref.uses_current_database = true;
  if (isCurrentDatabaseArg(arg)) return ref;
  const auto value = staticNamespaceArg(arg);
  if (!value) return ref;
  std::string database, table;
  if (splitExactQualified(*value, &database, &table)) {
    ref.database = database;
    ref.table = table;
    ref.resolved = true;
    ref.uses_current_database = false;
    return ref;
  }
  ref.table = *value;
  return ref;
}

NamespaceRef decodePair(
  NamespaceRefSource source, const std::string &name, const DB::ASTs &args, size_t first) {
  NamespaceRef ref{source, name};
  if (first >= args.size()) return ref;
  if (isCurrentDatabaseArg(args[first])) {
    ref.uses_current_database = true;
    if (first + 1 < args.size()) {
      if (const auto table = staticNamespaceArg(args[first + 1])) ref.table = *table;
    }
    return ref;
  }
  const auto first_arg = staticNamespaceArg(args[first]);
  if (first_arg) {
    std::string database, table;
    if (splitExactQualified(*first_arg, &database, &table)) {
      ref.database = database;
      ref.table = table;
      ref.resolved = true;
      return ref;
    }
    ref.database = *first_arg;
  }
  if (first + 1 >= args.size()) return ref;
  const auto second_arg = staticNamespaceArg(args[first + 1]);
  if (second_arg) ref.table = *second_arg;
  ref.resolved =
    first_arg.has_value() && second_arg.has_value() && !first_arg->empty() && !second_arg->empty();
  return ref;
}

// argAt returns the argument at `index`, or a null ASTPtr when the call is
// shorter. decodeSingle treats a null argument as neither a current-database
// marker nor a resolvable value — the unresolved path — so a short call is
// refused rather than indexed out of range.
DB::ASTPtr argAt(const DB::ASTs &args, size_t index) {
  return index < args.size() ? args[index] : DB::ASTPtr{};
}

std::optional<NamespaceRef> decodeNamespaceFunction(
  const DB::ASTFunction &fn, NamespaceRefSource source) {
  const std::string name = fn.name;
  const std::string lname = lower(name);
  const auto &args = functionArgs(fn);
  if (lname == "remote" || lname == "remotesecure" || lname == "cluster" ||
      lname == "clusterallreplicas")
    return decodePair(source, name, args, 1);
  if (lname == "merge") {
    if (args.size() == 1) return decodeSingle(source, name, args[0]);
    return decodePair(source, name, args, 0);
  }
  if (lname == "loop" || lname == "dictionary" || lname == "timeseriesdata" ||
      lname == "timeseriestags" || lname == "timeseriesmetrics") {
    if (args.size() == 1) return decodeSingle(source, name, args[0]);
    return decodePair(source, name, args, 0);
  }
  if (lname == "timeseriesselector") {
    if (args.size() == 4 && !args.empty()) return decodeSingle(source, name, args[0]);
    return decodePair(source, name, args, 0);
  }
  if (lname == "prometheusquery") {
    if (args.size() == 3 && !args.empty()) return decodeSingle(source, name, args[0]);
    return decodePair(source, name, args, 0);
  }
  if (lname == "prometheusqueryrange") {
    if (args.size() == 5 && !args.empty()) return decodeSingle(source, name, args[0]);
    return decodePair(source, name, args, 0);
  }
  if (lname != "mergetree" && lname.starts_with("mergetree"))
    return decodePair(source, name, args, 0);
  // Foreign-connector table functions whose signature carries a
  // (database|schema, table) pair reachable by a ClickHouse loopback:
  // ClickHouse ships its own MySQL (9004) and PostgreSQL (9005) wire listeners,
  // and a JDBC/ODBC datasource can point back at ClickHouse itself (Spec N D4).
  // Signatures read from the ClickHouse documentation on 2026-08-25; the decode
  // is by ARITY because several have a short form whose index 1 is the table
  // rather than the database, and all five also accept a named-collection form
  // that names nothing statically and therefore resolves as unresolved.
  //
  // sqlite() and redis() are deliberately absent: sqlite's second argument is a
  // table inside a SQLite FILE and redis's is a COLUMN name, so neither names a
  // ClickHouse namespace and gating them would only manufacture false positives
  // (plan deviation D-2). Object-storage and file connectors (s3, url, hdfs,
  // azureBlobStorage, file, iceberg, deltaLake) address paths, not
  // (database, table) pairs, and are out of scope for the same reason.
  if (lname == "mysql" || lname == "postgresql") {
    // mysql(host:port, database, table, user, password[, ...])
    // postgresql(host:port, database, table, user, password[, schema[, on_conflict]])
    return decodePair(source, name, args, 1);
  }
  if (lname == "mongodb") {
    // mongodb(host:port, database, collection, user, password, structure[,
    // options[, oid_columns]]) versus the URI form
    // mongodb(uri, collection, structure[, oid_columns]), which carries its
    // database inside the connection string and so names no ClickHouse
    // namespace at index 1.
    if (args.size() >= 6) return decodePair(source, name, args, 1);
    return decodeSingle(source, name, argAt(args, 1));
  }
  if (lname == "jdbc" || lname == "odbc") {
    // f(datasource, external_database, external_table) versus the short
    // f(datasource, external_table).
    if (args.size() == 3) return decodePair(source, name, args, 1);
    return decodeSingle(source, name, argAt(args, 1));
  }
  return std::nullopt;
}

// `select_rewrites`: the caller is the SELECT handler, which rewrites an IN
// operand itself (an Active table becomes the derived safe read, any other name
// a table of the current database), so a one-part operand is decoded as the
// whole name against the current database and exempt from the exact-key
// check. Every other caller keeps the conservative decode: a dotted one-part
// name is split, and an Active table is refused (InOperandReading::
// SplitAndWhole adds the whole-name reading in collectReadRefs).
std::optional<NamespaceRef> decodeInFunction(const DB::ASTFunction &fn, bool select_rewrites) {
  std::string lname = lower(fn.name);
  // ClickHouse registers the IgnoreSet implementations as callable aliases of
  // the same IN family. Normalize the implementation suffix so every alias is
  // classified by this single namespace-target policy.
  constexpr std::string_view ignore_set_suffix = "ignoreset";
  if (lname.ends_with(ignore_set_suffix))
    lname.resize(lname.size() - ignore_set_suffix.size());
  std::string display;
  if (lname == "in")
    display = "IN";
  else if (lname == "nullin")
    display = "NULL IN";
  else if (lname == "globalin")
    display = "GLOBAL IN";
  else if (lname == "globalnullin")
    display = "GLOBAL NULL IN";
  else if (lname == "notin")
    display = "NOT IN";
  else if (lname == "notnullin")
    display = "NOT NULL IN";
  else if (lname == "globalnotin")
    display = "GLOBAL NOT IN";
  else if (lname == "globalnotnullin")
    display = "GLOBAL NOT NULL IN";
  else
    return std::nullopt;
  const auto &args = functionArgs(fn);
  if (args.size() != 2 || !args[1]->as<DB::ASTIdentifier>()) return std::nullopt;
  if (const auto &parts = args[1]->as<DB::ASTIdentifier>()->name_parts; parts.size() >= 2) {
    NamespaceRef ref{NamespaceRefSource::InTable, display};
    ref.database = parts[0];
    ref.table = parts[1];
    for (size_t i = 2; i < parts.size(); ++i) ref.table += "." + parts[i];
    ref.resolved = true;
    ref.rewritten_read = select_rewrites;
    return ref;
  }
  if (!select_rewrites) {
    NamespaceRef ref = decodeSingle(NamespaceRefSource::InTable, display, args[1]);
    if (ref.table.empty() && !ref.resolved) return std::nullopt;
    return ref;
  }
  // A one-part operand is one table of the current database, whatever dots
  // its quoted name holds (rewriter-go decodeInOperand): never split it.
  const auto *operand = args[1]->as<DB::ASTIdentifier>();
  if (operand->isParam() || operand->name_parts.empty() || operand->name_parts.front().empty())
    return std::nullopt;
  NamespaceRef ref{NamespaceRefSource::InTable, display};
  ref.uses_current_database = true;
  ref.rewritten_read = true;
  ref.table = operand->name_parts.front();
  return ref;
}

std::optional<DB::ASTPtr> ownedChild(const DB::IAST &parent, const DB::IAST *child) {
  if (!child) return std::nullopt;
  for (const auto &candidate : parent.children)
    if (candidate.get() == child) return candidate;
  return std::nullopt;
}

struct SQLToken {
  enum class Kind { Word, Identifier, String, Symbol } kind;
  std::string text;
  // The keyword spelling: the upper-cased text of a bare word, empty for every
  // other token. Only a bare word can be a keyword; ClickHouse reads a quoted
  // or escaped name (`from`, "JOIN", `fr\x6fm`) as an identifier wherever it
  // stands, so comparing `upper` with a keyword never matches one.
  std::string upper;
  size_t begin = 0;
  size_t end = 0;
  int depth = 0;
};

std::string upper(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::toupper(c));
  });
  return value;
}

// The SI compatibility scan reads table names from the statement text before
// ClickHouse's parser runs, so it tokenizes with ClickHouse's own Lexer and
// decodes a quoted name exactly as ClickHouse's ParserIdentifier does
// (decodeIdentifierToken): `\N` decodes to nothing, `\xHH` to one byte,
// Unicode “…” quotes delimit a name, and `#`, `--` and nested `/* */`
// comments and heredocs are what ClickHouse reads them as. A hand-made
// decoder here once read `db\N1`.t as a table other than db1.t, so the scan
// took an Active table's wrapper for an ordinary one's. Depth counts round
// brackets only; a Lexer error ends the scan (ClickHouse's parser refuses the
// same text) and, when `lexer_error` is given, sets it.
std::vector<SQLToken> tokenizeSQL(const std::string &sql, bool *lexer_error = nullptr) {
  std::vector<SQLToken> out;
  int depth = 0;
  if (lexer_error) *lexer_error = false;
  DB::Lexer lexer(sql.data(), sql.data() + sql.size());
  for (;;) {
    const DB::Token token = lexer.nextToken();
    if (token.isError() && lexer_error) *lexer_error = true;
    if (token.isEnd() || token.isError()) break;
    if (!token.isSignificant()) continue;
    const size_t begin = static_cast<size_t>(token.begin - sql.data());
    const size_t end = static_cast<size_t>(token.end - sql.data());
    const std::string raw(token.begin, token.end);
    switch (token.type) {
    case DB::TokenType::BareWord:
      out.push_back({SQLToken::Kind::Word, raw, upper(raw), begin, end, depth});
      break;
    case DB::TokenType::QuotedIdentifier: {
      const std::string value = decodeIdentifierToken(token).value_or(raw);
      out.push_back({SQLToken::Kind::Identifier, value, std::string(), begin, end, depth});
      break;
    }
    case DB::TokenType::StringLiteral:
    case DB::TokenType::HereDoc:
      out.push_back({SQLToken::Kind::String, raw, std::string(), begin, end, depth});
      break;
    case DB::TokenType::ClosingRoundBracket:
      depth = std::max(0, depth - 1);
      out.push_back({SQLToken::Kind::Symbol, raw, "", begin, end, depth});
      break;
    case DB::TokenType::OpeningRoundBracket:
      out.push_back({SQLToken::Kind::Symbol, raw, "", begin, end, depth});
      ++depth;
      break;
    default:
      out.push_back({SQLToken::Kind::Symbol, raw, "", begin, end, depth});
      break;
    }
  }
  return out;
}

bool identifierToken(const SQLToken &token) {
  return token.kind == SQLToken::Kind::Word || token.kind == SQLToken::Kind::Identifier;
}

// Whether `token` is the punctuation `symbol`. A quoted name's decoded text can
// spell punctuation (`,`, `(`), so a symbol test must check the kind as well.
bool symbolIs(const SQLToken &token, std::string_view symbol) {
  return token.kind == SQLToken::Kind::Symbol && token.text == symbol;
}

// Whether only whitespace separates tokens[first..last] in `sql`. The SI
// compatibility shim copies such a run of source text verbatim into the
// rewritten statement after every policy check has passed, so the run must
// be exactly the tokens it was validated as: a comment between them (`--`
// or `#` would swallow the rest of the rewritten line, `/* … */` could hide
// a quote) never qualifies.
bool tokensJoinedByWhitespace(
  const std::string &sql, const std::vector<SQLToken> &tokens, size_t first, size_t last) {
  for (size_t k = first; k < last; ++k) {
    for (size_t c = tokens[k].end; c < tokens[k + 1].begin; ++c) {
      if (!std::isspace(static_cast<unsigned char>(sql[c]))) return false;
    }
  }
  return true;
}

// Bare words the SI compatibility shim never reads as a name it may strip and
// put back. Restoring one would let the client place a keyword (a set
// operation, a clause) in the rewritten statement after the policy checks;
// a client that needs such a name quotes it.
bool shimRefusedBareName(const SQLToken &token) {
  static const std::set<std::string> refused = {"SELECT", "WITH", "AS", "TABLE", "EXPLAIN",
    "VALUES", "FROM", "WHERE", "PREWHERE", "GROUP", "HAVING", "ORDER", "LIMIT", "OFFSET",
    "SETTINGS", "UNION", "INTERSECT", "EXCEPT", "USING", "ON", "FORMAT", "WINDOW", "QUALIFY",
    "INTO", "FETCH", "ARRAY", "LEFT", "RIGHT", "INNER", "FULL", "CROSS", "GLOBAL", "ANY",
    "ALL", "ASOF", "SEMI", "ANTI", "ONLY", "PASTE", "JOIN", "FINAL", "SAMPLE", "LIKE",
    "ILIKE", "NOT", "IN", "NATURAL", "LOCAL", "OUTER", "STREAM"};
  return token.kind == SQLToken::Kind::Word && refused.count(token.upper) > 0;
}

// Inserts `fragment` into `sql` at byte offset `pos` only when the result
// lexes as exactly the tokens of `sql` with the tokens of `fragment` spliced
// in at `pos`: `pos` must fall between two tokens (never inside a string
// literal, quoted identifier or comment), and the fragment must neither open
// nor close a literal or comment nor merge with a neighbouring token. This is
// the last check before text the client wrote reaches the rewritten
// statement, so any doubt answers false and the caller fails closed.
bool spliceAtTokenBoundary(std::string &sql, size_t pos, const std::string &fragment) {
  if (pos > sql.size()) return false;
  bool error = false;
  const auto before = tokenizeSQL(sql, &error);
  if (error) return false;
  const auto inserted = tokenizeSQL(fragment, &error);
  if (error || inserted.empty()) return false;
  size_t k = 0;
  while (k < before.size() && before[k].end <= pos) ++k;
  if (k < before.size() && before[k].begin < pos) return false;
  std::string candidate;
  candidate.reserve(sql.size() + fragment.size());
  candidate.append(sql, 0, pos).append(fragment).append(sql, pos, std::string::npos);
  const auto after = tokenizeSQL(candidate, &error);
  if (error || after.size() != before.size() + inserted.size()) return false;
  auto same = [](const SQLToken &left, const SQLToken &right) {
    return left.kind == right.kind && left.text == right.text;
  };
  for (size_t i = 0; i < after.size(); ++i) {
    const SQLToken &want = i < k                     ? before[i]
                           : i < k + inserted.size() ? inserted[i - k]
                                                     : before[i - inserted.size()];
    if (!same(after[i], want)) return false;
  }
  sql = std::move(candidate);
  return true;
}

struct LexicalTarget {
  std::string database;
  std::string table;
  size_t next = 0;
};

std::optional<LexicalTarget> targetAt(const std::vector<SQLToken> &tokens, size_t index) {
  if (index >= tokens.size() || !identifierToken(tokens[index])) return std::nullopt;
  if (index + 1 < tokens.size() && symbolIs(tokens[index + 1], "(")) return std::nullopt;
  LexicalTarget out;
  out.table = tokens[index].text;
  out.next = index + 1;
  if (index + 2 < tokens.size() && symbolIs(tokens[index + 1], ".") &&
      (identifierToken(tokens[index + 2]) || symbolIs(tokens[index + 2], "*"))) {
    out.database = out.table;
    out.table = tokens[index + 2].text;
    out.next = index + 3;
  }
  return out;
}

std::string lexicalKey(const LexicalTarget &target) {
  return target.database.empty() ? target.table : target.database + "." + target.table;
}

std::vector<LexicalTarget> collectLexicalSelectTargets(const std::vector<SQLToken> &tokens) {
  std::vector<LexicalTarget> targets;
  std::map<int, bool> in_from;
  const std::set<std::string> ends = {"WHERE",
    "PREWHERE",
    "GROUP",
    "HAVING",
    "WINDOW",
    "QUALIFY",
    "ORDER",
    "LIMIT",
    "SETTINGS",
    "UNION",
    "INTERSECT",
    "EXCEPT"};
  auto append = [&](const std::optional<LexicalTarget> &target) {
    if (!target) return;
    for (const auto &existing : targets)
      if (existing.database == target->database && existing.table == target->table) return;
    targets.push_back(*target);
  };
  for (size_t i = 0; i < tokens.size(); ++i) {
    const auto &token = tokens[i];
    if (ends.count(token.upper)) in_from[token.depth] = false;
    if (token.upper == "FROM" || token.upper == "JOIN") {
      in_from[token.depth] = true;
      append(targetAt(tokens, i + 1));
    } else if (symbolIs(token, ",") && in_from[token.depth]) {
      append(targetAt(tokens, i + 1));
    }
  }
  return targets;
}

bool targetTouchesStorageIntegrity(
  const LexicalTarget &target, const rewriter::RewriteTableDynamicArgs &args) {
  if (lookupStorageIntegrity(target.database, target.table, args)) return true;
  const std::string physical =
    target.database.empty() ? storageIntegrityExecutionDatabase(args) : target.database;
  return isStorageIntegrityPhysicalDatabase(physical, args);
}

TableRewriteSelection dynamicSelection(const rewriter::RewriteTableDynamicArgs &args) {
  TableRewriteSelection selection;
  selection.mode = TableRewriteMode::Dynamic;
  selection.dynamic_args = &args;
  return selection;
}

void recordLexicalTargets(rewriter::RewriteSQLResponse *response,
  const std::vector<LexicalTarget> &targets,
  const rewriter::RewriteTableDynamicArgs &args) {
  const auto selection = dynamicSelection(args);
  // Spec 2026-09-26 §5 "What the engines report": key-sorted by the name as
  // written, the order the SELECT collector produces.
  std::vector<LexicalTarget> sorted = targets;
  std::stable_sort(sorted.begin(), sorted.end(), [](const LexicalTarget &l, const LexicalTarget &r) {
    return lexicalKey(l) < lexicalKey(r);
  });
  for (const auto &target : sorted) {
    bool exists = false;
    for (const auto &entry : response->original_accessed_tables()) {
      if (entry.original_database() == target.database && entry.original_table() == target.table) {
        exists = true;
        break;
      }
    }
    if (!exists) recordAccessedTable(response, target.database, target.table, selection);
  }
}

bool rejectLexicalStorageIntegrityTarget(rewriter::RewriteSQLResponse *response,
  const LexicalTarget &target,
  const rewriter::RewriteTableDynamicArgs &args,
  rewriter::RewriteCode code) {
  const auto selection = dynamicSelection(args);
  if (target.table == "*" || target.table.empty()) {
    const std::string database =
      target.database.empty() ? args.upstream_logical_database_in_context() : target.database;
    if (!isStorageIntegrityPhysicalDatabase(database, args)) return false;
    recordPhysicalStorageIntegrityAccess(response, database, "", database);
    response->set_code(code);
    response->set_message(storageIntegrityPhysicalDatabaseRejectMessage(database));
    return true;
  }
  if (auto hit = lookupStorageIntegrity(target.database, target.table, args)) {
    recordAccessedTable(response, target.database, target.table, selection);
    std::string logical;
    if (!authorizeStorageIntegrityLogical(target.database, args, &logical)) {
      response->set_code(rewriter::RewriteCode::InvalidRewriteRequest);
      response->set_message(storageIntegrityUnauthorizedMessage(logical));
    } else {
      response->set_code(code);
      response->set_message(storageIntegrityAppendOnlyMessage(hit->logical_key, args));
    }
    return true;
  }
  const std::string physical =
    target.database.empty() ? storageIntegrityExecutionDatabase(args) : target.database;
  if (!isStorageIntegrityPhysicalDatabase(physical, args)) return false;
  recordAccessedTable(response, target.database, target.table, selection);
  response->set_code(code);
  response->set_message(storageIntegrityPhysicalRejectMessage(physical + "." + target.table));
  return true;
}

std::string trimCopy(std::string value) {
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
    value.erase(value.begin());
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.pop_back();
  return value;
}

std::string formatMappedTarget(const std::string &mapped) {
  const auto dot = mapped.find('.');
  if (dot == std::string::npos) return quoteIdent(mapped);
  return quoteIdent(mapped.substr(0, dot)) + "." + quoteIdent(mapped.substr(dot + 1));
}

std::optional<NamespaceRef> decodeDictionarySource(const DB::ASTCreateQuery &create) {
  if (!create.is_dictionary || !create.dictionary || !create.dictionary->source)
    return std::nullopt;
  const auto &source = *create.dictionary->source;
  if (lower(source.name) != "clickhouse") return std::nullopt;
  NamespaceRef ref{NamespaceRefSource::DictionarySource, "CLICKHOUSE"};
  const auto *elements = source.elements ? source.elements->as<DB::ASTExpressionList>() : nullptr;
  if (!elements) return ref;
  DB::ASTPtr database_arg;
  DB::ASTPtr table_arg;
  bool has_opaque_setting = false;
  for (const auto &raw : elements->children) {
    const auto *pair = raw->as<DB::ASTPair>();
    if (!pair) continue;
    const auto value = ownedChild(*pair, pair->second);
    const std::string key = lower(pair->first);
    if (key == "db" || key == "database")
      database_arg = value.value_or(nullptr);
    else if (key == "table")
      table_arg = value.value_or(nullptr);
    else if (key == "query" || key == "where" || key == "invalidate_query" || key == "name")
      // SQL-bearing filters/probes and named collections can override or
      // extend DB/TABLE. Constant DB/TABLE values therefore do not prove the
      // final execution namespace and SI policy must fail closed.
      has_opaque_setting = true;
  }
  if (has_opaque_setting) {
    if (database_arg) {
      const DB::ASTs args{database_arg, table_arg};
      ref = decodePair(NamespaceRefSource::DictionarySource, "CLICKHOUSE", args, 0);
      ref.resolved = false;
      ref.uses_current_database = false;
      return ref;
    }
    if (table_arg) {
      if (const auto table = staticNamespaceArg(table_arg)) ref.table = *table;
    }
    return ref;
  }
  if (!database_arg && !table_arg) return ref;
  if (!database_arg) {
    ref = decodeSingle(NamespaceRefSource::DictionarySource, "CLICKHOUSE", table_arg);
    ref.uses_current_database = true;
    return ref;
  }
  const DB::ASTs args{database_arg, table_arg};
  return decodePair(NamespaceRefSource::DictionarySource, "CLICKHOUSE", args, 0);
}

std::optional<NamespaceRef> decodeEngine(const DB::ASTFunction &engine) {
  const std::string lname = lower(engine.name);
  const auto &args = functionArgs(engine);
  if (lname == "remote" || lname == "distributed")
    return decodePair(NamespaceRefSource::TableEngine, engine.name, args, 1);
  if (lname == "merge" || lname == "buffer")
    return decodePair(NamespaceRefSource::TableEngine, engine.name, args, 0);
  return std::nullopt;
}

// Split a table identifier's "db.table" (or bare "table") at the first dot,
// the same split collectAccessedTablePairsFromAST uses.
std::pair<std::string, std::string> splitTableIdentifier(const std::string &full) {
  if (const auto dot = full.find('.'); dot != std::string::npos)
    return {full.substr(0, dot), full.substr(dot + 1)};
  return {std::string(), full};
}

// The identifier operand of an IN-family call, or nullptr.
const DB::ASTIdentifier *inFamilyOperandIdentifier(const DB::ASTFunction &fn) {
  const auto &args = functionArgs(fn);
  return args.size() == 2 ? args[1]->as<DB::ASTIdentifier>() : nullptr;
}

void collectReadRefs(const DB::ASTPtr &ast, std::vector<StorageIntegrityReadRef> &out,
  const CTEAliasScope &cte_scope, InOperandReading reading,
  bool inside_non_view_table_function) {
  if (!ast) return;

  if (const auto *expression = ast->as<DB::ASTTableExpression>()) {
    const auto *identifier = expression->database_and_table_name
      ? expression->database_and_table_name->as<DB::ASTTableIdentifier>()
      : nullptr;
    if (identifier) {
      const auto [database, table] = splitTableIdentifier(identifier->name());
      const bool is_cte_ref = database.empty() && cte_scope.bindsTable(table);
      if (!table.empty() && !is_cte_ref) {
        StorageIntegrityReadRef event;
        event.kind = StorageIntegrityReadRef::Kind::Table;
        event.database = database;
        event.table = table;
        event.split_one_part = !database.empty() && identifier->name_parts.size() == 1;
        event.inside_non_view_table_function = inside_non_view_table_function;
        out.push_back(std::move(event));
      }
    }
  }
  if (const auto *create = ast->as<DB::ASTCreateQuery>()) {
    if (create->storage && create->storage->engine) {
      if (auto ref = decodeEngine(*create->storage->engine)) {
        StorageIntegrityReadRef event;
        event.kind = StorageIntegrityReadRef::Kind::Namespace;
        event.namespace_ref = std::move(*ref);
        out.push_back(std::move(event));
      }
    }
    // A MATERIALIZED VIEW keeps its ENGINE in the view targets, not in
    // `storage`; its Merge / Buffer / Distributed arguments are the same
    // namespace carriers.
    if (create->targets) {
      for (const auto *inner : create->targets->getInnerEngines()) {
        if (!inner || !inner->engine) continue;
        if (auto ref = decodeEngine(*inner->engine)) {
          StorageIntegrityReadRef event;
          event.kind = StorageIntegrityReadRef::Kind::Namespace;
          event.namespace_ref = std::move(*ref);
          out.push_back(std::move(event));
        }
      }
    }
    if (auto ref = decodeDictionarySource(*create)) {
      StorageIntegrityReadRef event;
      event.kind = StorageIntegrityReadRef::Kind::Namespace;
      event.namespace_ref = std::move(*ref);
      out.push_back(std::move(event));
    }
  }
  if (const auto *fn = ast->as<DB::ASTFunction>()) {
    // Namespace-bearing functions also occur outside ASTTableExpression
    // wrappers (notably INSERT INTO FUNCTION and CREATE ... AS function).
    // Decode the function node itself so every read/write surface shares the
    // same policy. Ordinary scalar functions are ignored by the decoder.
    if (auto ref = decodeNamespaceFunction(*fn, NamespaceRefSource::TableFunction)) {
      StorageIntegrityReadRef event;
      event.kind = StorageIntegrityReadRef::Kind::Namespace;
      event.namespace_ref = std::move(*ref);
      out.push_back(std::move(event));
    }
    const bool select_rewrites = reading == InOperandReading::SelectRewrite;
    const auto *operand = inFamilyOperandIdentifier(*fn);
    // A one-part operand an in-scope name binds (a CTE, a qualifying WITH
    // alias or projection alias; cte_scope.h) is that name, not a table, in
    // every reading: `WITH 1 AS "db1.t" … a IN "db1.t"` reads no table.
    // Qualified `db.alias` stays a real table, exactly as
    // collectAccessedTablePairsFromAST treats it.
    const bool bound = operand && !operand->isParam() && operand->name_parts.size() == 1
      && cte_scope.bindsInOperand(operand->name_parts.front());
    // A rewritten write body (INSERT … SELECT, CTAS, a view body) outside an
    // R2 position (which is unbound) rewrites a one-part operand exactly as
    // the SELECT handler does: the whole name is one table of the current
    // database (`db1.t` quoted is the tenant's table "db1.t", never the SI
    // table db1.t) and an Active table becomes the derived read (spec
    // 2026-09-26 T4). So it gets the SELECT handler's reading. rewriter-go
    // admits `INSERT … SELECT … WHERE a IN t` for Active `t` and `… IN
    // "db1.t"` the same way; a view body that reads the Active table is then
    // refused with the SI write message, and an INSERT into an SI target
    // keeps the key refusal (rejectEmbeddedStorageIntegrityRead).
    const bool whole_only = reading == InOperandReading::SplitAndWhole && !cte_scope.unbound
      && operand && !operand->isParam() && operand->name_parts.size() == 1;
    if (auto ref = decodeInFunction(*fn, select_rewrites || whole_only); ref && !bound) {
      const std::string surface = ref->name;
      StorageIntegrityReadRef event;
      event.kind = StorageIntegrityReadRef::Kind::Namespace;
      event.namespace_ref = std::move(*ref);
      out.push_back(std::move(event));
      // A rewritten write body reads a dotted one-part operand (`db2.x`) as
      // one table of the current database, as the SELECT handler does; check
      // that reading too, after the split one (its SI refusal stays).
      if (reading == InOperandReading::SplitAndWhole && !whole_only && operand && !operand->isParam()
          && operand->name_parts.size() == 1 && !operand->name_parts.front().empty()
          && operand->name_parts.front().find('.') != std::string::npos) {
        StorageIntegrityReadRef event;
        event.kind = StorageIntegrityReadRef::Kind::Namespace;
        event.namespace_ref = NamespaceRef{NamespaceRefSource::InTable, surface};
        event.namespace_ref.uses_current_database = true;
        event.namespace_ref.table = operand->name_parts.front();
        out.push_back(std::move(event));
      }
    }
  }
  const auto *table_expression = ast->as<DB::ASTTableExpression>();
  const auto *table_function = table_expression && table_expression->table_function
    ? table_expression->table_function->as<DB::ASTFunction>() : nullptr;
  const auto visit = [&](const DB::ASTPtr &child, const CTEAliasScope &child_scope) {
    const bool enters_non_view = table_function && child.get() == table_function
      && !isViewTableFunction(table_function->name);
    collectReadRefs(child, out, child_scope, reading,
                    inside_non_view_table_function || enters_non_view);
  };
  visitChildrenWithCTEVisibility(*ast, cte_scope, visit);
}

void collectReadRefs(const DB::ASTPtr &ast, std::vector<StorageIntegrityReadRef> &out,
  InOperandReading reading = InOperandReading::Split) {
  collectReadRefs(ast, out, CTEAliasScope{}, reading, false);
}

void collectNamespaceRefs(const DB::ASTPtr &ast, std::vector<NamespaceRef> &out,
  InOperandReading reading) {
  std::vector<StorageIntegrityReadRef> events;
  collectReadRefs(ast, events, reading);
  for (auto &event : events) {
    if (event.kind == StorageIntegrityReadRef::Kind::Namespace)
      out.push_back(std::move(event.namespace_ref));
  }
}

std::string namespaceSurface(const NamespaceRef &ref) {
  switch (ref.source) {
  case NamespaceRefSource::InTable: return ref.name + " table target";
  case NamespaceRefSource::TableEngine: return ref.name + " table engine";
  case NamespaceRefSource::DictionarySource: return ref.name + " dictionary source";
  case NamespaceRefSource::TableFunction:
    return ref.name.empty() ? "table function" : ref.name + " table function";
  }
  return "namespace";
}

std::string logicalRejectMessage(const NamespaceRef &ref, const std::string &key) {
  if (ref.source == NamespaceRefSource::TableEngine) return storageIntegrityReferenceRejectMessage(key);
  return "storage-integrity table " + key + " is not directly addressable through " +
         namespaceSurface(ref);
}

std::string logicalDatabaseRejectMessage(const NamespaceRef &ref, const std::string &database) {
  return "storage-integrity logical database " + database +
         " is not directly addressable through " + namespaceSurface(ref);
}

std::string databaseRejectMessage(const NamespaceRef &ref, const std::string &database) {
  if (ref.source == NamespaceRefSource::TableFunction)
    return "storage-integrity table function namespace " + database +
           " is not directly addressable";
  return "storage-integrity " + namespaceSurface(ref) + " namespace " + database +
         " is not directly addressable";
}

std::string unresolvedRejectMessage(const NamespaceRef &ref) {
  if (ref.source == NamespaceRefSource::TableFunction)
    return "storage-integrity table function namespace is not statically resolvable";
  return "storage-integrity " + namespaceSurface(ref) + " namespace is not statically resolvable";
}

void setNamespaceReject(
  rewriter::RewriteSQLResponse *response, rewriter::RewriteCode code, const std::string &message) {
  response->set_code(code);
  response->set_message(message);
}

using StorageIntegrityBindings = std::map<std::string, bool>;

// Collect one select block's own table bindings (alias, else table name) and
// report whether the block reads a storage-integrity table. Nested blocks own
// their own scope and are not descended into.
bool storageIntegrityBlockScope(const DB::ASTSelectQuery &select,
  const rewriter::RewriteTableDynamicArgs &args,
  StorageIntegrityBindings &bindings) {
  bool block_protected = false;
  const auto tables = const_cast<DB::ASTSelectQuery &>(select).tables();
  const auto *list = tables ? tables->as<DB::ASTTablesInSelectQuery>() : nullptr;
  if (!list) return false;
  for (const auto &child : list->children) {
    const auto *element = child->as<DB::ASTTablesInSelectQueryElement>();
    if (!element || !element->table_expression) continue;
    const auto *expr = element->table_expression->as<DB::ASTTableExpression>();
    if (!expr || !expr->database_and_table_name) continue;
    const auto *id = expr->database_and_table_name->as<DB::ASTTableIdentifier>();
    if (!id) continue;
    const auto [database, table] = splitTableIdentifier(id->name());
    const bool si = lookupStorageIntegrity(database, table, args).has_value();
    block_protected = block_protected || si;
    std::string key = expr->database_and_table_name->tryGetAlias();
    if (key.empty()) key = table;
    if (!key.empty()) bindings[key] = si;
  }
  return block_protected;
}

bool referencesIdentifierInScope(const DB::ASTPtr &ast,
  const std::string &name,
  const rewriter::RewriteTableDynamicArgs &args,
  StorageIntegrityBindings bindings,
  bool block_protected) {
  if (!ast) return false;
  if (const auto *select = ast->as<DB::ASTSelectQuery>()) {
    StorageIntegrityBindings next = bindings;
    const bool next_protected = storageIntegrityBlockScope(*select, args, next);
    for (const auto &child : select->children)
      if (referencesIdentifierInScope(child, name, args, next, next_protected)) return true;
    return false;
  }
  if (const auto *identifier = ast->as<DB::ASTIdentifier>();
      identifier && !ast->as<DB::ASTTableIdentifier>() && identifier->shortName() == name) {
    // A compound reference (`alias.col`, `db.table.col`) is decided by its
    // qualifier when that qualifier is bound in scope; otherwise it falls back
    // to the owning block.
    const auto &parts = identifier->name_parts;
    if (parts.size() >= 2) {
      const auto it = bindings.find(parts[parts.size() - 2]);
      if (it != bindings.end()) return it->second;
    }
    return block_protected;
  }
  if (const auto *replacement = ast->as<DB::ASTColumnsReplaceTransformer::Replacement>();
      replacement && replacement->name == name)
    return block_protected;
  if (!ast->tryGetAlias().empty() && ast->tryGetAlias() == name) return block_protected;
  for (const auto &child : ast->children)
    if (referencesIdentifierInScope(child, name, args, bindings, block_protected)) return true;
  return false;
}

} // namespace

bool storageIntegritySurfaceActive(const rewriter::RewriteTableDynamicArgs &args) {
  if (!args.has_storage_integrity()) return false;
  const auto &si = args.storage_integrity();
  return si.contract_version() == rewriter::STORAGE_INTEGRITY_CONTRACT_V2
    || !si.tables().empty();
}

bool storageIntegrityDropContract(const rewriter::RewriteTableDynamicArgs &args) {
  return args.has_storage_integrity()
    && args.storage_integrity().contract_version()
         == rewriter::STORAGE_INTEGRITY_CONTRACT_V2;
}

bool validateStorageIntegrity(const rewriter::RewriteTableDynamicArgs &args, std::string *error) {
  if (!args.has_storage_integrity()) return true;
  const auto &si = args.storage_integrity();
  const std::string rid = si.reserved_row_id_column();
  if (!rid.empty() && !simpleIdentifier(rid)) {
    if (error) *error = "storage-integrity reserved_row_id_column must be a simple identifier";
    return false;
  }
  switch (si.read_mode()) {
  case rewriter::StorageIntegrityArgs::READ_MODE_UNSPECIFIED:
  case rewriter::StorageIntegrityArgs::READ_MODE_SAFE:
  case rewriter::StorageIntegrityArgs::READ_MODE_UNSAFE_LATEST: break;
  default:
    if (error)
      *error = "storage-integrity read_mode " + std::to_string(static_cast<int>(si.read_mode())) +
               " is not supported";
    return false;
  }
  std::vector<std::string> keys;
  keys.reserve(static_cast<size_t>(si.tables().size()));
  for (const auto &[key, _] : si.tables()) keys.push_back(key);
  std::sort(keys.begin(), keys.end());
  for (const auto &key : keys) {
    std::string ignored_db, ignored_table;
    if (!splitExactQualified(key, &ignored_db, &ignored_table)) {
      if (error)
        *error = "storage-integrity logical table key " + key +
                 " must have exact <database>.<table> shape";
      return false;
    }
    const auto &table = si.tables().at(key);
    if (table.safe_table().empty() || table.unsafe_table().empty()) {
      if (error)
        *error =
          "storage-integrity table " + key + " requires non-empty safe_table and unsafe_table";
      return false;
    }
    if (!splitExactQualified(table.safe_table(), &ignored_db, &ignored_table)) {
      if (error)
        *error = "storage-integrity table " + key + " safe_table " + table.safe_table() +
                 " must have exact <database>.<table> shape";
      return false;
    }
    if (!splitExactQualified(table.unsafe_table(), &ignored_db, &ignored_table)) {
      if (error)
        *error = "storage-integrity table " + key + " unsafe_table " + table.unsafe_table() +
                 " must have exact <database>.<table> shape";
      return false;
    }
  }
  if (si.contract_version() == rewriter::STORAGE_INTEGRITY_CONTRACT_V2) {
    for (const auto &database : si.reserved_databases()) {
      if (!simpleIdentifier(database)) {
        if (error)
          *error = "storage-integrity reserved_databases entry \"" + database +
                   "\" must be a simple identifier";
        return false;
      }
    }
  }
  return true;
}

std::optional<StorageIntegrityHit> lookupStorageIntegrity(const std::string &origin_db,
  const std::string &origin_table,
  const rewriter::RewriteTableDynamicArgs &args) {
  if (!args.has_storage_integrity() || args.storage_integrity().tables().empty() ||
      origin_table.empty())
    return std::nullopt;
  const std::string logical =
    origin_db.empty() ? args.upstream_logical_database_in_context() : origin_db;
  if (logical.empty()) return std::nullopt;
  const std::string key = logical + "." + origin_table;
  const auto it = args.storage_integrity().tables().find(key);
  if (it == args.storage_integrity().tables().end()) return std::nullopt;
  return StorageIntegrityHit{&it->second, key, logical};
}

// Contract V2 only: V1 ignores reserved_databases, so its protected namespace
// stays the databases derived from the table map, byte-for-byte. Mirrors
// rewriter-go's nameresolve.storageIntegrityReservedDatabase.
static bool storageIntegrityReservedDatabase(
  const std::string &database, const rewriter::RewriteTableDynamicArgs &args) {
  if (database.empty() || !args.has_storage_integrity()
      || args.storage_integrity().contract_version()
           != rewriter::STORAGE_INTEGRITY_CONTRACT_V2)
    return false;
  for (const auto &reserved : args.storage_integrity().reserved_databases())
    if (reserved == database) return true;
  return false;
}

bool isStorageIntegrityPhysicalDatabase(
  const std::string &database, const rewriter::RewriteTableDynamicArgs &args) {
  if (database.empty() || !args.has_storage_integrity()) return false;
  for (const auto &[_, table] : args.storage_integrity().tables()) {
    for (const auto *value : {&table.safe_table(), &table.unsafe_table()}) {
      std::string physical_db, ignored;
      if (splitExactQualified(*value, &physical_db, &ignored) && physical_db == database)
        return true;
    }
  }
  return storageIntegrityReservedDatabase(database, args);
}

bool isStorageIntegrityLogicalDatabase(
  const std::string &database, const rewriter::RewriteTableDynamicArgs &args) {
  if (database.empty() || !args.has_storage_integrity()) return false;
  for (const auto &[key, _] : args.storage_integrity().tables()) {
    std::string logical, ignored;
    if (splitExactQualified(key, &logical, &ignored) && logical == database) return true;
  }
  return false;
}

std::vector<std::string> storageIntegrityPhysicalDatabases(
  const rewriter::RewriteTableDynamicArgs &args) {
  std::set<std::string> databases;
  if (args.has_storage_integrity()) {
    for (const auto &[_, table] : args.storage_integrity().tables()) {
      for (const auto *value : {&table.safe_table(), &table.unsafe_table()}) {
        std::string database, ignored;
        if (splitExactQualified(*value, &database, &ignored)) databases.insert(database);
      }
    }
    for (const auto &reserved : args.storage_integrity().reserved_databases())
      if (storageIntegrityReservedDatabase(reserved, args)) databases.insert(reserved);
  }
  return {databases.begin(), databases.end()};
}

std::string storageIntegrityExecutionDatabase(const rewriter::RewriteTableDynamicArgs &args) {
  if (args.has_upstream_physical_database_in_context() &&
      !args.upstream_physical_database_in_context().empty())
    return args.upstream_physical_database_in_context();
  const std::string logical = args.upstream_logical_database_in_context();
  if (isStorageIntegrityPhysicalDatabase(logical, args)) return logical;
  if (auto physical = resolvePhysicalDatabase(logical, args)) return *physical;
  return "";
}

bool authorizeStorageIntegrityLogical(const std::string &origin_db,
  const rewriter::RewriteTableDynamicArgs &args,
  std::string *logical_database) {
  const std::string logical =
    origin_db.empty() ? args.upstream_logical_database_in_context() : origin_db;
  if (logical_database) *logical_database = logical;
  return !logical.empty() && args.database_map().count(logical) > 0;
}

std::string reservedRowIdColumn(const rewriter::RewriteTableDynamicArgs &args) {
  if (args.has_storage_integrity() && !args.storage_integrity().reserved_row_id_column().empty())
    return args.storage_integrity().reserved_row_id_column();
  return std::string(kDefaultReservedRowIdColumn);
}

std::string storageIntegrityAppendOnlyMessage(const std::string &logical_key,
  const rewriter::RewriteTableDynamicArgs &args) {
  std::string message = "storage-integrity table " + logical_key +
    " is append-only: only INSERT and SELECT are accepted, and UPDATE, DELETE, ALTER, TRUNCATE"
    " and other statements on it are refused";
  if (storageIntegrityDropContract(args))
    message += "; to change its schema, use a plain DROP TABLE and CREATE it again";
  return message;
}

std::string storageIntegrityReferenceRejectMessage(const std::string &logical_key) {
  return "storage-integrity table " + logical_key +
    " can be read only by SELECT, or by INSERT ... SELECT or CREATE TABLE ... AS SELECT into an"
    " ordinary table; views, table engines, ALTER, UPDATE, DELETE and writes into a"
    " storage-integrity table cannot reference it";
}

std::string storageIntegrityUnauthorizedMessage(const std::string &logical_database) {
  return "storage-integrity logical database " + logical_database +
         " is not authorized by database_map";
}

std::string storageIntegrityPhysicalRejectMessage(const std::string &physical_name) {
  return "storage-integrity physical table " + physical_name + " is not directly addressable";
}

std::string storageIntegrityPhysicalDatabaseRejectMessage(const std::string &physical_database) {
  return "storage-integrity physical database " + physical_database +
         " is not directly addressable";
}

std::string storageIntegritySurfaceSQL(
  const rewriter::StorageIntegrityArgs::Table &table, const rewriter::StorageIntegrityArgs &args) {
  const std::string rid = args.reserved_row_id_column().empty()
                            ? std::string(kDefaultReservedRowIdColumn)
                            : args.reserved_row_id_column();
  // Quote the reserved identifier unconditionally; ClickHouse's formatter
  // drops unnecessary quotes but retains them for keywords such as `from`.
  const std::string project = "SELECT * EXCEPT (`" + rid + "`) FROM ";
  std::string out = project + quotePhysical(table.safe_table());
  if (args.read_mode() != rewriter::StorageIntegrityArgs::READ_MODE_UNSAFE_LATEST) return out;
  out += " UNION ALL " + project + quotePhysical(table.unsafe_table());
  if (table.excluded_unsafe_parts_size() > 0) {
    out += " WHERE _part NOT IN (";
    for (int i = 0; i < table.excluded_unsafe_parts_size(); ++i) {
      if (i) out += ", ";
      out += "'" + escapeSqlLiteral(table.excluded_unsafe_parts(i)) + "'";
    }
    out += ")";
  }
  return out;
}

DB::ASTPtr buildStorageIntegrityDerivedTable(
  const rewriter::StorageIntegrityArgs::Table &table, const rewriter::StorageIntegrityArgs &args) {
  const std::string sql = storageIntegritySurfaceSQL(table, args);
  DB::ParserSelectWithUnionQuery parser;
  DB::ASTPtr select =
    parseBounded(parser, sql.data(), sql.data() + sql.size());
  return DB::makeRewriterAST<DB::ASTSubquery>(select);
}

std::string restoreStorageIntegrityProjectionSyntax(
  std::string sql, const std::string &reserved_column) {
  // The pinned ClickHouse formatter erases the parentheses around a single
  // star-EXCEPT identifier; up to 26.3 it also forgot quoting for
  // keyword-shaped names such as `from`, which 26.8 quotes. The generated SI
  // surface is trusted, so restore the canonical cross-engine spelling after
  // formatting, from either spelling.
  static const std::set<std::string> keywords = {"as",
    "by",
    "except",
    "final",
    "from",
    "global",
    "group",
    "having",
    "in",
    "intersect",
    "join",
    "limit",
    "offset",
    "on",
    "order",
    "sample",
    "select",
    "union",
    "using",
    "where",
    "with"};
  const std::string rendered =
    keywords.count(lower(reserved_column)) ? "`" + reserved_column + "`" : reserved_column;
  const std::string needle = "EXCEPT " + reserved_column;
  const std::string quoted_needle = "EXCEPT `" + reserved_column + "`";
  const std::string replacement = "EXCEPT (" + rendered + ")";
  std::string out;
  out.reserve(sql.size());
  size_t i = 0;
  while (i < sql.size()) {
    const char c = sql[i];
    // Copy a quoted run (string literal or quoted identifier) verbatim: the
    // textual fixup must never reach inside caller data (Spec I D7d).
    if (c == '\'' || c == '`' || c == '"') {
      const char quote = c;
      out += sql[i++];
      while (i < sql.size()) {
        if (sql[i] == '\\' && i + 1 < sql.size()) {
          out += sql[i];
          out += sql[i + 1];
          i += 2;
          continue;
        }
        if (sql[i] == quote) {
          out += sql[i++];
          if (i < sql.size() && sql[i] == quote) {  // '' / `` / "" escape
            out += sql[i++];
            continue;
          }
          break;
        }
        out += sql[i++];
      }
      continue;
    }
    if (sql.compare(i, quoted_needle.size(), quoted_needle) == 0) {
      out += replacement;
      i += quoted_needle.size();
      continue;
    }
    if (sql.compare(i, needle.size(), needle) == 0) {
      const size_t after = i + needle.size();
      if (after == sql.size()
          || !(std::isalnum(static_cast<unsigned char>(sql[after])) || sql[after] == '_')) {
        out += replacement;
        i = after;
        continue;
      }
    }
    out += sql[i++];
  }
  return out;
}

bool prepareStorageIntegritySQL(const std::string &sql,
  const rewriter::RewriteTableDynamicArgs &args,
  rewriter::RewriteSQLResponse *response,
  StorageIntegritySQLCompatibility *compatibility) {
  if (!compatibility) return false;
  compatibility->original_sql = sql;
  compatibility->parse_sql = sql;
  compatibility->restores.clear();

  const auto tokens = tokenizeSQL(sql);
  if (tokens.empty()) return false;

  const auto select_targets = collectLexicalSelectTargets(tokens);
  auto reject_select_surface = [&](const LexicalTarget &bound, const std::string &message) {
    recordLexicalTargets(response, select_targets, args);
    if (auto hit = lookupStorageIntegrity(bound.database, bound.table, args)) {
      std::string logical;
      if (!authorizeStorageIntegrityLogical(bound.database, args, &logical)) {
        response->set_code(rewriter::RewriteCode::InvalidRewriteRequest);
        response->set_message(storageIntegrityUnauthorizedMessage(logical));
      } else {
        response->set_code(rewriter::RewriteCode::RewriteError);
        response->set_message(message);
      }
      return true;
    }
    const std::string physical =
      bound.database.empty() ? storageIntegrityExecutionDatabase(args) : bound.database;
    if (!isStorageIntegrityPhysicalDatabase(physical, args)) return false;
    response->set_code(rewriter::RewriteCode::RewriteError);
    response->set_message(storageIntegrityPhysicalRejectMessage(physical + "." + bound.table));
    return true;
  };

  // The pinned ClickHouse parser does not understand ATTACH GRANT nor an
  // ATTACH DATABASE ... FROM form. Classify their security target before
  // parsing so an unsupported grammar cannot erase the SI marker.
  if (tokens.size() >= 2 && tokens[0].upper == "ATTACH") {
    if (tokens[1].upper == "GRANT" || tokens[1].upper == "REVOKE") {
      for (size_t i = 2; i < tokens.size(); ++i) {
        if (tokens[i].upper != "ON" || tokens[i].depth != 0) continue;
        if (i + 1 < tokens.size() && symbolIs(tokens[i + 1], "*")) {
          LexicalTarget target;
          target.database = args.upstream_logical_database_in_context();
          target.table = "*";
          if (rejectLexicalStorageIntegrityTarget(
                response, target, args, rewriter::RewriteCode::UnsupportedStatement))
            return true;
        } else if (auto target = targetAt(tokens, i + 1)) {
          if (rejectLexicalStorageIntegrityTarget(
                response, *target, args, rewriter::RewriteCode::UnsupportedStatement))
            return true;
        }
        break;
      }
    } else if (tokens[1].upper == "DATABASE" && tokens.size() >= 3 && identifierToken(tokens[2])) {
      const std::string database = tokens[2].text;
      if (isStorageIntegrityPhysicalDatabase(database, args)) {
        recordPhysicalStorageIntegrityAccess(response, database, "", database);
        response->set_code(rewriter::RewriteCode::UnsupportedStatement);
        response->set_message(storageIntegrityPhysicalDatabaseRejectMessage(database));
        return true;
      }
      if (isStorageIntegrityLogicalDatabase(database, args)) {
        std::string physical;
        if (auto mapped = resolvePhysicalDatabase(database, args)) physical = *mapped;
        recordStorageIntegrityAccess(response, database, "", database, physical);
        std::string logical;
        if (!authorizeStorageIntegrityLogical(database, args, &logical)) {
          response->set_code(rewriter::RewriteCode::InvalidRewriteRequest);
          response->set_message(storageIntegrityUnauthorizedMessage(logical));
        } else {
          response->set_code(rewriter::RewriteCode::UnsupportedStatement);
          response->set_message(
            "storage-integrity logical database " + database + " is not directly addressable");
        }
        return true;
      }
    }
  }

  // Star RENAME is newer than the pinned parser. Detect both source and
  // destination identifiers from real tokens (never strings/comments) and
  // reject only when the SELECT actually touches an SI target.
  const std::string rid = reservedRowIdColumn(args);
  for (size_t i = 0; i + 1 < tokens.size(); ++i) {
    if (tokens[i].upper != "RENAME" || !symbolIs(tokens[i + 1], "(")) continue;
    bool star_transformer = false;
    for (size_t j = i; j > 0; --j) {
      const auto &candidate = tokens[j - 1];
      if (candidate.depth != tokens[i].depth) continue;
      if (symbolIs(candidate, "*")) star_transformer = true;
      if (candidate.upper == "SELECT" || candidate.upper == "FROM") break;
    }
    if (!star_transformer) continue;
    const int depth = tokens[i + 1].depth;
    bool reserved = false;
    for (size_t j = i + 2; j < tokens.size(); ++j) {
      if (symbolIs(tokens[j], ")") && tokens[j].depth == depth) break;
      if (identifierToken(tokens[j]) && tokens[j].text == rid) {
        reserved = true;
        break;
      }
    }
    if (!reserved) continue;
    for (const auto &target : select_targets) {
      if (!targetTouchesStorageIntegrity(target, args)) continue;
      return reject_select_surface(target, "reserved column " + rid + " is not addressable");
    }
  }

  struct Edit {
    size_t begin;
    size_t end;
  };
  std::vector<Edit> edits;

  // Bind WITH OFFSET to the immediately preceding table expression. This is
  // deliberately token-based: whitespace variants are equivalent and a
  // string literal containing the words is not a modifier.
  const std::set<std::string> wrapper_boundaries = {"WHERE",
    "PREWHERE",
    "GROUP",
    "HAVING",
    "ORDER",
    "LIMIT",
    "SETTINGS",
    "UNION",
    "INTERSECT",
    "EXCEPT",
    "ON",
    "USING"};
  for (size_t i = 0; i + 1 < tokens.size(); ++i) {
    if (tokens[i].upper != "WITH" || tokens[i + 1].upper != "OFFSET" ||
        tokens[i].depth != tokens[i + 1].depth)
      continue;
    std::optional<LexicalTarget> bound;
    for (size_t j = i; j > 0; --j) {
      const auto &candidate = tokens[j - 1];
      if (candidate.depth != tokens[i].depth) continue;
      if (wrapper_boundaries.count(candidate.upper)) break;
      if (candidate.upper == "FROM" || candidate.upper == "JOIN" || symbolIs(candidate, ",")) {
        bound = targetAt(tokens, j);
        break;
      }
    }
    if (!bound) continue;
    if (targetTouchesStorageIntegrity(*bound, args)) {
      return reject_select_surface(*bound, std::string(kStorageIntegrityWrapperMessage));
    }

    size_t end_index = i + 1;
    if (end_index + 2 < tokens.size() && tokens[end_index + 1].upper == "AS" &&
        identifierToken(tokens[end_index + 2])) {
      // `WITH OFFSET AS <keyword>` is not a form the shim puts back: leave it
      // to the parser, which refuses it. Nor is the reserved row-id column,
      // which the SI checks must see (F-ea0672bd05).
      if (shimRefusedBareName(tokens[end_index + 2]) || tokens[end_index + 2].text == rid) continue;
      end_index += 2;
    } else if (end_index + 1 < tokens.size() && identifierToken(tokens[end_index + 1]) &&
               !shimRefusedBareName(tokens[end_index + 1])) {
      if (tokens[end_index + 1].text == rid) continue;
      ++end_index;
    }
    // The stripped text is restored verbatim after the policy checks: it must
    // be exactly the validated tokens (F-ea0672bd05).
    if (!tokensJoinedByWhitespace(sql, tokens, i, end_index)) continue;
    StorageIntegritySQLCompatibility::Restore restore;
    restore.kind = StorageIntegritySQLCompatibility::Restore::Kind::WithOffset;
    restore.database = bound->database;
    restore.table = bound->table;
    // The table's own alias, when it has one, picks the right occurrence of
    // a table read more than once (a self join).
    if (bound->next + 1 < i && tokens[bound->next].upper == "AS" && identifierToken(tokens[bound->next + 1]))
      restore.alias = tokens[bound->next + 1].text;
    else if (bound->next < i && identifierToken(tokens[bound->next]) && !shimRefusedBareName(tokens[bound->next]))
      restore.alias = tokens[bound->next].text;
    restore.suffix =
      " " + trimCopy(sql.substr(tokens[i].begin, tokens[end_index].end - tokens[i].begin));
    compatibility->restores.push_back(std::move(restore));
    edits.push_back({tokens[i].begin, tokens[end_index].end});
  }

  // PREWHERE is a query-level clause evaluated against the FROM clause's main
  // table, so bind it to the first target after the nearest preceding FROM at
  // the same depth (Spec I D7c). Rejecting here keeps the physical names and
  // the reserved column out of the raw ClickHouse error the client would
  // otherwise receive. Token-based, so a string literal cannot trigger it.
  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].kind != SQLToken::Kind::Word || tokens[i].upper != "PREWHERE") continue;
    std::optional<LexicalTarget> bound;
    for (size_t j = i; j > 0; --j) {
      const auto &candidate = tokens[j - 1];
      if (candidate.depth != tokens[i].depth) continue;
      if (candidate.kind == SQLToken::Kind::Word && candidate.upper == "FROM") {
        bound = targetAt(tokens, j);
        break;
      }
    }
    if (!bound) continue;
    if (targetTouchesStorageIntegrity(*bound, args)) {
      return reject_select_surface(*bound, std::string(kStorageIntegrityWrapperMessage));
    }
  }

  // Likewise, strip an ordinary table's alias column list long enough for
  // the pinned parser to build the AST. SI-bound lists are rejected because
  // substituting the table with a derived query would change their meaning.
  // A clause keyword followed by "(" is not an implicit alias with a column
  // list: `FROM o WHERE (a, b) IN x`, `FROM o LIMIT (SELECT …)`,
  // `JOIN b USING (k)`, `FROM o JOIN (SELECT …)` (spec 2026-09-26 inventory
  // §6, the V2-only parse failures). Audited against ClickHouse's
  // ParserAlias::restricted_keywords and ParserTablesInSelectQuery /
  // ParserSelectQuery: every restricted keyword that may follow a table
  // expression. LOCAL and OUTER are not restricted (they are valid aliases),
  // and a quoted token is never a keyword: ClickHouse exempts quoted aliases.
  static const std::set<std::string> implicitAliasKeywords = {"WHERE", "PREWHERE", "GROUP",
    "HAVING", "ORDER", "LIMIT", "OFFSET", "SETTINGS", "UNION", "INTERSECT", "EXCEPT", "USING",
    "ON", "FORMAT", "WINDOW", "QUALIFY", "INTO", "FETCH", "ARRAY", "LEFT", "RIGHT", "INNER",
    "FULL", "CROSS", "GLOBAL", "ANY", "ALL", "ASOF", "SEMI", "ANTI", "ONLY", "PASTE", "JOIN",
    "FINAL", "SAMPLE", "LIKE", "ILIKE", "NOT", "FROM", "IN"};
  std::map<int, bool> in_from;
  // WINDOW / QUALIFY end the FROM list too: `WINDOW w AS (…), w2 AS (…)` is
  // not a table followed by an alias column list.
  const std::set<std::string> from_ends = {"WHERE",
    "PREWHERE",
    "GROUP",
    "HAVING",
    "WINDOW",
    "QUALIFY",
    "ORDER",
    "LIMIT",
    "SETTINGS",
    "UNION",
    "INTERSECT",
    "EXCEPT"};
  for (size_t i = 0; i < tokens.size(); ++i) {
    const auto &token = tokens[i];
    if (from_ends.count(token.upper)) in_from[token.depth] = false;
    const bool boundary =
      token.upper == "FROM" || token.upper == "JOIN" || (symbolIs(token, ",") && in_from[token.depth]);
    if (token.upper == "FROM" || token.upper == "JOIN") in_from[token.depth] = true;
    if (!boundary) continue;
    auto target = targetAt(tokens, i + 1);
    if (!target) continue;
    size_t cursor = target->next;
    std::string alias;
    if (cursor + 1 < tokens.size() && tokens[cursor].upper == "AS" &&
        identifierToken(tokens[cursor + 1])) {
      alias = tokens[cursor + 1].text;
      cursor += 2;
    } else if (cursor < tokens.size() && identifierToken(tokens[cursor]) &&
               (tokens[cursor].kind != SQLToken::Kind::Word ||
                !implicitAliasKeywords.count(tokens[cursor].upper)) &&
               cursor + 1 < tokens.size() && symbolIs(tokens[cursor + 1], "(")) {
      alias = tokens[cursor].text;
      ++cursor;
    }
    if (alias.empty() || cursor >= tokens.size() || !symbolIs(tokens[cursor], "(")) continue;
    size_t close = cursor + 1;
    for (; close < tokens.size(); ++close)
      if (symbolIs(tokens[close], ")") && tokens[close].depth == tokens[cursor].depth) break;
    if (close >= tokens.size()) continue;
    if (targetTouchesStorageIntegrity(*target, args)) {
      return reject_select_surface(*target, std::string(kStorageIntegrityWrapperMessage));
    }
    // A tenant-filtered system table's list is left for the parser, so the
    // AST check refuses it as an unsupported wrapper (T7) rather than the
    // restore failing on the derived table that replaces the read.
    if (systemTenantTable(target->database, target->table)) continue;
    // Only a plain column-name list `(name[, name]...)` is stripped and put
    // back after the policy checks (F-ea0672bd05). Anything else (a string
    // literal, a comment, an expression, a nested bracket, a keyword) stays
    // in the text the parser and every policy check read, so the parser
    // refuses it or the checks judge it.
    bool plain_names = close > cursor + 1 && tokensJoinedByWhitespace(sql, tokens, cursor, close);
    for (size_t k = cursor + 1; plain_names && k < close; ++k) {
      const bool name_slot = (k - cursor) % 2 == 1;
      plain_names = name_slot ? identifierToken(tokens[k]) && !shimRefusedBareName(tokens[k]) &&
                                  tokens[k].text != rid
                              : symbolIs(tokens[k], ",");
    }
    if (plain_names) plain_names = (close - cursor) % 2 == 0;  // ends on a name
    if (!plain_names) continue;
    StorageIntegritySQLCompatibility::Restore restore;
    restore.kind = StorageIntegritySQLCompatibility::Restore::Kind::AliasColumns;
    restore.database = target->database;
    restore.table = target->table;
    restore.alias = alias;
    restore.suffix = sql.substr(tokens[cursor].begin, tokens[close].end - tokens[cursor].begin);
    compatibility->restores.push_back(std::move(restore));
    edits.push_back({tokens[cursor].begin, tokens[close].end});
  }

  // One forward pass. A space keeps the neighbours apart: `AS x(c1)WHERE`
  // must not read as `AS xWHERE`.
  std::sort(edits.begin(), edits.end(), [](const Edit &left, const Edit &right) {
    return left.begin < right.begin;
  });
  std::string parse_sql;
  parse_sql.reserve(sql.size());
  size_t copied = 0;
  for (const auto &edit : edits) {
    if (edit.begin < copied || edit.begin > edit.end || edit.end > sql.size()) continue;
    parse_sql.append(sql, copied, edit.begin - copied).push_back(' ');
    copied = edit.end;
  }
  parse_sql.append(sql, copied, std::string::npos);
  compatibility->parse_sql = std::move(parse_sql);
  return false;
}

void restoreStorageIntegritySQL(
  rewriter::RewriteSQLResponse *response, const StorageIntegritySQLCompatibility &compatibility) {
  if (!response || response->code() != rewriter::RewriteCode::Success ||
      compatibility.restores.empty())
    return;
  std::string sql = response->sql_after_rewrite();
  // Each restore re-lexes the statement; bound the work. No real statement
  // carries this many alias column lists or WITH OFFSET modifiers.
  constexpr size_t kMaxRestores = 64;
  bool failed = compatibility.restores.size() > kMaxRestores;
  // Every position is located on the tokens of the rewritten statement, never
  // by a bare substring search: the statement carries the client's string
  // literals and quoted names, and a match inside one would put the restored
  // text inside caller data (F-ea0672bd05). A restore goes back right after
  // the table it was stripped from: its rewritten name, on token edges, then
  // `AS <alias>`. spliceAtTokenBoundary then proves the result lexes as
  // intended. Anything else fails closed.
  // Clause words that end a table expression at its own bracket depth.
  static const std::set<std::string> table_expression_ends = {"ON", "USING", "JOIN", "INNER", "LEFT",
    "RIGHT", "FULL", "CROSS", "ANY", "ALL", "ASOF", "SEMI", "ANTI", "GLOBAL", "ARRAY", "PASTE", "LOCAL",
    "NATURAL", "OUTER", "WHERE", "PREWHERE", "GROUP", "ORDER", "HAVING", "LIMIT", "SETTINGS", "UNION",
    "INTERSECT", "EXCEPT", "WINDOW", "QUALIFY", "FORMAT", "INTO", "FETCH", "WITH"};
  for (auto it = compatibility.restores.rbegin(); !failed && it != compatibility.restores.rend(); ++it) {
    const auto &restore = *it;
    bool error = false;
    const auto tokens = tokenizeSQL(sql, &error);
    if (error || tokens.empty()) {
      failed = true;
      break;
    }
    std::map<size_t, size_t> token_at_begin;  // byte offset -> token index
    std::map<size_t, size_t> token_at_end;
    for (size_t k = 0; k < tokens.size(); ++k) {
      token_at_begin[tokens[k].begin] = k;
      token_at_end[tokens[k].end] = k;
    }

    const std::string key =
      restore.database.empty() ? restore.table : restore.database + "." + restore.table;
    std::vector<std::string> candidates;
    if (const auto mapped = response->table_rewrites().find(key);
      mapped != response->table_rewrites().end()) {
      candidates.push_back(formatMappedTarget(mapped->second));
      candidates.push_back(mapped->second);
      candidates.push_back(quotePhysical(mapped->second));
    } else {
      candidates.push_back(formatMappedTarget(key));
      candidates.push_back(key);
      candidates.push_back(quotePhysical(key));
    }
    // Which tokens a table may directly follow: a clause FROM, a table JOIN
    // and a FROM-list comma. Nothing else does: not a select-list or
    // function-argument comma, not an ARRAY JOIN expression list, not the
    // FROM of `IS [NOT] DISTINCT FROM` or `WITH FILL FROM`.
    std::vector<bool> table_starter(tokens.size(), false);
    {
      static const std::set<std::string> from_list_ends = {"WHERE", "PREWHERE", "GROUP", "HAVING", "WINDOW",
        "QUALIFY", "ORDER", "LIMIT", "SETTINGS", "UNION", "INTERSECT", "EXCEPT", "SELECT", "FORMAT"};
      // Nesting over every bracket kind: the lexer's depth counts only
      // round brackets, and an array or map literal holds commas too.
      int depth = 0;
      std::map<int, bool> in_from;
      // A word right after the keyword AS is an alias, not a clause: the
      // formatter writes a keyword-spelled alias (`AS settings`, `AS group`,
      // even `AS as`) bare. Stateful, so the alias `as` is not itself read
      // as the keyword. FROM and SELECT are never one (the formatter quotes
      // them), so `AS FROM` / `AS SELECT` stay clauses.
      bool after_as = false;
      // An ARRAY JOIN expression list is not a FROM list, and its JOIN
      // starts no table; a later JOIN starts one again.
      bool after_array = false;
      for (size_t k = 0; k < tokens.size(); ++k) {
        const auto &token = tokens[k];
        if (token.kind == SQLToken::Kind::Symbol &&
            (token.text == ")" || token.text == "]" || token.text == "}")) {
          in_from.erase(depth);
          depth = std::max(0, depth - 1);
        }
        const bool word = token.kind == SQLToken::Kind::Word;
        const bool alias_word = after_as && word && token.upper != "FROM" && token.upper != "SELECT";
        after_as = !alias_word && word && token.upper == "AS";
        if (word && !alias_word) {
          const std::string previous = k > 0 && tokens[k - 1].kind == SQLToken::Kind::Word ? tokens[k - 1].upper
                                                                                             : std::string();
          if (token.upper == "FROM" && previous != "DISTINCT" && previous != "FILL") {
            in_from[depth] = true;
            table_starter[k] = true;
          } else if (token.upper == "JOIN" && !after_array) {
            in_from[depth] = true;
            table_starter[k] = true;
          } else if (token.upper == "ARRAY" || from_list_ends.count(token.upper)) {
            in_from[depth] = false;
          }
          after_array = token.upper == "ARRAY";
        } else if (!word) {
          after_array = false;
        }
        if (symbolIs(token, ",") && in_from[depth]) table_starter[k] = true;
        if (token.kind == SQLToken::Kind::Symbol &&
            (token.text == "(" || token.text == "[" || token.text == "{"))
          ++depth;
      }
    }
    // Token ranges [first, last] spelling the table, latest first.
    std::vector<std::pair<size_t, size_t>> anchors;
    for (const auto &candidate : candidates) {
      if (candidate.empty()) continue;
      for (size_t from = 0; from + candidate.size() <= sql.size();) {
        const size_t pos = sql.find(candidate, from);
        if (pos == std::string::npos) break;
        const auto first = token_at_begin.find(pos);
        const auto last = token_at_end.find(pos + candidate.size());
        if (first != token_at_begin.end() && last != token_at_end.end())
          anchors.emplace_back(first->second, last->second);
        from = pos + 1;
      }
    }
    std::sort(anchors.begin(), anchors.end(), [](const auto &left, const auto &right) {
      return left.first > right.first;
    });
    anchors.erase(std::unique(anchors.begin(), anchors.end()), anchors.end());

    std::optional<size_t> insert;
    for (const auto &[first, last] : anchors) {
      // In a table position: right after a clause FROM, a table JOIN or a
      // FROM-list comma.
      if (first == 0 || !table_starter[first - 1]) continue;
      size_t next = last + 1;
      // A name followed by `.` or `(` is a qualifier or a call, not the table.
      if (next < tokens.size() && (symbolIs(tokens[next], ".") || symbolIs(tokens[next], "("))) continue;
      const bool has_alias = next + 1 < tokens.size() && tokens[next].kind == SQLToken::Kind::Word &&
                             tokens[next].upper == "AS" && identifierToken(tokens[next + 1]);
      if (restore.kind == StorageIntegritySQLCompatibility::Restore::Kind::AliasColumns) {
        // `<table> AS <alias>` not already followed by a column list.
        if (!has_alias || tokens[next + 1].text != restore.alias) continue;
        if (next + 2 < tokens.size() && symbolIs(tokens[next + 2], "(")) continue;
        insert = tokens[next + 1].end;
        break;
      }
      // WITH OFFSET: after the table expression's own modifiers (alias,
      // FINAL, SAMPLE …), before the first clause word or `,` at its depth or
      // the bracket that closes it. A table already carrying one is taken.
      const int depth = tokens[first].depth;
      if (!restore.alias.empty() && (!has_alias || tokens[next + 1].text != restore.alias)) continue;
      if (has_alias) next += 2;
      size_t k = next;
      for (; k < tokens.size(); ++k) {
        // A bracket closing the enclosing group has a smaller depth; a
        // balanced group after the table (an alias column list) is skipped.
        if (tokens[k].depth < depth) break;
        if (tokens[k].depth > depth) continue;
        if (symbolIs(tokens[k], ")")) continue;
        if (symbolIs(tokens[k], ",")) break;
        if (tokens[k].kind == SQLToken::Kind::Word && table_expression_ends.count(tokens[k].upper)) break;
      }
      if (k < tokens.size() && tokens[k].kind == SQLToken::Kind::Word && tokens[k].upper == "WITH" &&
          k + 1 < tokens.size() && tokens[k + 1].upper == "OFFSET")
        continue;
      insert = tokens[k - 1].end;
      break;
    }
    if (!insert || !spliceAtTokenBoundary(sql, *insert, restore.suffix)) {
      failed = true;
      break;
    }
  }
  if (failed) {
    // Nothing of the discarded Success survives (the maps describe a rewrite
    // that is not returned).
    response->clear_table_rewrites();
    response->clear_database_rewrites();
    response->clear_original_accessed_tables();
    response->clear_privileges_deltas();
    response->clear_failed_cte_aliases();
    response->set_sql_after_rewrite(compatibility.original_sql);
    response->set_statement_type(rewriter::STATEMENT_TYPE_UNSPECIFIED);
    response->set_code(rewriter::RewriteCode::RewriteError);
    response->set_message(std::string(kStorageIntegrityWrapperMessage));
    return;
  }
  response->set_sql_after_rewrite(std::move(sql));
}

bool astReferencesIdentifier(const DB::ASTPtr &ast, const std::string &name) {
  if (!ast) return false;
  if (const auto *replacement = ast->as<DB::ASTColumnsReplaceTransformer::Replacement>();
    replacement && replacement->name == name)
    return true;
  if (const auto *identifier = ast->as<DB::ASTIdentifier>();
    identifier && !ast->as<DB::ASTTableIdentifier>() && identifier->shortName() == name)
    return true;
  if (!ast->tryGetAlias().empty() && ast->tryGetAlias() == name) return true;
  for (const auto &child : ast->children)
    if (astReferencesIdentifier(child, name)) return true;
  return false;
}

bool astReferencesIdentifierInScope(const DB::ASTPtr &ast,
  const std::string &name,
  const rewriter::RewriteTableDynamicArgs &args) {
  return referencesIdentifierInScope(ast, name, args, StorageIntegrityBindings{}, false);
}

std::string describeMetadataSQL(const std::string &safe_table, const std::string &reserved_column) {
  const auto [database, table] = splitPhysical(safe_table);
  // system.columns exposes default_kind; alias it to native DESCRIBE's
  // default_type field. Protocol-owned SI DDL has no column CODEC or TTL, so
  // those two fields are empty (and ttl_expression is absent from
  // system.columns on ClickHouse 25.8), preserving an executable 7-field shape.
  return "SELECT name, type, default_kind AS default_type, default_expression, comment, "
         "'' AS codec_expression, '' AS ttl_expression FROM system.columns WHERE database = '" +
         escapeSqlLiteral(database) + "' AND table = '" + escapeSqlLiteral(table) +
         "' AND name != '" + escapeSqlLiteral(reserved_column) + "' ORDER BY position";
}

void recordStorageIntegrityAccess(rewriter::RewriteSQLResponse *response,
  const std::string &original_database,
  const std::string &original_table,
  const std::string &logical_database,
  const std::string &physical_database) {
  for (const auto &entry : response->original_accessed_tables()) {
    if (entry.original_database() == original_database && entry.original_table() == original_table)
      return;
  }
  auto *entry = response->add_original_accessed_tables();
  entry->set_original_database(original_database);
  entry->set_original_table(original_table);
  entry->set_logical_database(logical_database);
  entry->set_physical_database(physical_database);
  entry->set_is_storage_integrity(true);
  entry->set_is_remote(false);
}

void recordLogicalStorageIntegrityAccess(rewriter::RewriteSQLResponse *response,
  const std::string &original_database,
  const std::string &original_table,
  const rewriter::RewriteTableDynamicArgs &args) {
  const std::string logical =
    original_database.empty() ? args.upstream_logical_database_in_context() : original_database;
  std::string physical;
  if (auto resolved = resolvePhysicalDatabase(logical, args)) physical = *resolved;
  recordStorageIntegrityAccess(response, original_database, original_table, logical, physical);
}

void recordPhysicalStorageIntegrityAccess(rewriter::RewriteSQLResponse *response,
  const std::string &original_database,
  const std::string &original_table,
  const std::string &physical_database) {
  recordStorageIntegrityAccess(response, original_database, original_table, "", physical_database);
}

std::vector<NamespaceRef> collectStorageIntegrityNamespaceRefs(const DB::ASTPtr &ast,
  InOperandReading reading) {
  std::vector<NamespaceRef> refs;
  collectNamespaceRefs(ast, refs, reading);
  return refs;
}

std::optional<std::string> staticNamespaceArgValue(const DB::ASTPtr &arg) {
  return staticNamespaceArg(arg);
}

std::vector<NamespaceRef> withoutQualifiedInOperandRefs(std::vector<NamespaceRef> refs) {
  refs.erase(std::remove_if(refs.begin(), refs.end(), [](const NamespaceRef &ref) {
    return ref.source == NamespaceRefSource::InTable && !ref.uses_current_database;
  }), refs.end());
  return refs;
}

std::optional<NamespaceRef> decodeTableFunctionNamespace(const DB::ASTFunction &fn) {
  return decodeNamespaceFunction(fn, NamespaceRefSource::TableFunction);
}

std::optional<NamespaceRef> decodeTableEngineNamespace(const DB::ASTFunction &engine) {
  return decodeEngine(engine);
}

std::vector<StorageIntegrityReadRef> collectStorageIntegrityReadRefs(const DB::ASTPtr &ast,
  CTEBinding binding, InOperandReading reading) {
  std::vector<StorageIntegrityReadRef> refs;
  collectReadRefs(ast, refs, binding == CTEBinding::Unbound ? unboundScope() : CTEAliasScope{}, reading, false);
  return refs;
}

bool rejectStorageIntegrityNamespaces(rewriter::RewriteSQLResponse *response,
  const std::vector<NamespaceRef> &refs,
  const rewriter::RewriteTableDynamicArgs &args,
  rewriter::RewriteCode code) {
  if (!storageIntegritySurfaceActive(args)) return false;
  for (auto ref : refs) {
    if (ref.uses_current_database) {
      // An IN operand is exempt from the exact-key check: an Active table
      // reads through the derived safe read (T4), like the qualified form.
      // The physical-context checks below still apply to it.
      if (!ref.table.empty() && !(ref.source == NamespaceRefSource::InTable && ref.rewritten_read)) {
        if (auto hit = lookupStorageIntegrity("", ref.table, args)) {
          recordLogicalStorageIntegrityAccess(response, "", ref.table, args);
          std::string logical;
          if (!authorizeStorageIntegrityLogical("", args, &logical)) {
            setNamespaceReject(response,
              rewriter::RewriteCode::InvalidRewriteRequest,
              storageIntegrityUnauthorizedMessage(logical));
          } else {
            setNamespaceReject(response, code, logicalRejectMessage(ref, hit->logical_key));
          }
          return true;
        }
      }
      ref.database = storageIntegrityExecutionDatabase(args);
      ref.resolved = !ref.database.empty() && !ref.table.empty();
    }
    if (ref.resolved) {
      if (isStorageIntegrityPhysicalDatabase(ref.database, args)) {
        recordPhysicalStorageIntegrityAccess(response, ref.database, ref.table, ref.database);
        setNamespaceReject(
          response, code, storageIntegrityPhysicalRejectMessage(ref.database + "." + ref.table));
        return true;
      }
      if (auto hit = lookupStorageIntegrity(ref.database, ref.table, args)) {
        recordLogicalStorageIntegrityAccess(response, ref.database, ref.table, args);
        std::string logical;
        if (!authorizeStorageIntegrityLogical(ref.database, args, &logical)) {
          setNamespaceReject(response,
            rewriter::RewriteCode::InvalidRewriteRequest,
            storageIntegrityUnauthorizedMessage(logical));
        } else {
          setNamespaceReject(response, code, logicalRejectMessage(ref, hit->logical_key));
        }
        return true;
      }
      if (isStorageIntegrityLogicalDatabase(ref.database, args)) {
        const auto logical = ref.database;
        std::string physical;
        if (auto resolved = resolvePhysicalDatabase(logical, args)) physical = *resolved;
        recordStorageIntegrityAccess(response, ref.database, "", logical, physical);
        std::string authorized_logical;
        if (!authorizeStorageIntegrityLogical(ref.database, args, &authorized_logical)) {
          setNamespaceReject(response,
            rewriter::RewriteCode::InvalidRewriteRequest,
            storageIntegrityUnauthorizedMessage(authorized_logical));
        } else {
          setNamespaceReject(response, code, logicalDatabaseRejectMessage(ref, ref.database));
        }
        return true;
      }
      continue;
    }
    if (!ref.database.empty()) {
      if (isStorageIntegrityPhysicalDatabase(ref.database, args)) {
        recordPhysicalStorageIntegrityAccess(response, ref.database, "", ref.database);
        setNamespaceReject(response, code, databaseRejectMessage(ref, ref.database));
        return true;
      }
      if (isStorageIntegrityLogicalDatabase(ref.database, args)) {
        std::string physical;
        if (auto resolved = resolvePhysicalDatabase(ref.database, args)) physical = *resolved;
        recordStorageIntegrityAccess(response, ref.database, "", ref.database, physical);
        std::string logical;
        if (!authorizeStorageIntegrityLogical(ref.database, args, &logical)) {
          setNamespaceReject(response,
            rewriter::RewriteCode::InvalidRewriteRequest,
            storageIntegrityUnauthorizedMessage(logical));
        } else {
          setNamespaceReject(response, code, logicalDatabaseRejectMessage(ref, ref.database));
        }
        return true;
      }
    }
    for (const auto &physical : storageIntegrityPhysicalDatabases(args))
      recordPhysicalStorageIntegrityAccess(response, physical, "", physical);
    setNamespaceReject(response, code, unresolvedRejectMessage(ref));
    return true;
  }
  return false;
}

bool rejectUnmodelledStorageIntegrityStatement(const DB::ASTPtr &ast,
  const rewriter::RewriteTableDynamicArgs &args,
  rewriter::RewriteSQLResponse *response) {
  if (!ast || !response) return false;
  if (!storageIntegritySurfaceActive(args)) return false;
  if (ast->as<DB::ASTSelectWithUnionQuery>() || ast->as<DB::ASTSelectQuery>()
      || ast->as<DB::ASTSelectIntersectExceptQuery>())
    return false;
  response->set_code(rewriter::RewriteCode::UnsupportedStatement);
  response->set_message(std::string(kStorageIntegrityUnmodelledMessage));
  return true;
}

namespace {

// Name one proven storage-integrity object in a rejected response's message
// (Spec I D2), mirroring rewriter-go's AnnotateStorageIntegrityRejectAST:
//   - an SI physical or reserved database (hg_*) always names itself: spec
//     2026-09-26 §5 keeps the SI messages ahead of every later rule (T3 with
//     the SI messages first, then T5, T6, R5);
//   - an Active table names itself only as the target of an opaque class
//     rewriter-go's NameRefs parses (SYSTEM, CHECK TABLE, DROP DICTIONARY) or
//     of an unmodelled class refused with the SI catch-all (UNDROP, BACKUP, …,
//     which rewriter-go's SI write preflight names): an Active table is not a
//     refusal cause by itself — a read is rewritten to the derived safe read
//     and an INSERT takes the signed lane — so a T3 / T5 / T6 / R5 refusal of
//     the same statement keeps its own message;
//   - an unqualified name resolves through the logical context only, as
//     rewriter-go's NameRef does; the physical execution context names
//     nothing here.
bool annotateProvenStorageIntegrityName(
  rewriter::RewriteSQLResponse *response,
  const std::string &database,
  const std::string &table,
  const rewriter::RewriteTableDynamicArgs &args,
  bool name_active) {
  if (table.empty()) {
    // rewriter-go's NameRef names a database only when it is SI physical.
    if (!isStorageIntegrityPhysicalDatabase(database, args)) return false;
    response->set_message(storageIntegrityPhysicalDatabaseRejectMessage(database));
    return true;
  }
  const std::string effective =
    database.empty() ? args.upstream_logical_database_in_context() : database;
  if (isStorageIntegrityPhysicalDatabase(effective, args)) {
    response->set_message(storageIntegrityPhysicalRejectMessage(effective + "." + table));
    return true;
  }
  if (!name_active) return false;
  if (auto hit = lookupStorageIntegrity(database, table, args)) {
    response->set_message(storageIntegrityAppendOnlyMessage(hit->logical_key, args));
    return true;
  }
  return false;
}

// The statement classes whose embedded reads rewriter-go's CollectSelectTables
// walks (every structured node that is not a `command`), plus a SHOW body,
// whose SI reads rewriter-go's SHOW policy names (the corpus pins
// `SHOW DICTIONARIES … WHERE in(7, hg_safe.db1__t)`): EXPLAIN, EXISTS, KILL,
// … keep the caller's message whatever they read.
bool readsAreProven(const DB::IAST &ast) {
  switch (ast.getQueryKind()) {
  case DB::IAST::QueryKind::Show:
  case DB::IAST::QueryKind::Select:
  case DB::IAST::QueryKind::Insert:
  case DB::IAST::QueryKind::Delete:
  case DB::IAST::QueryKind::Update:
  case DB::IAST::QueryKind::Create:
  case DB::IAST::QueryKind::Alter:
  case DB::IAST::QueryKind::Describe:
    return true;
  default:
    return false;
  }
}

void annotateStorageIntegrityRejectUnguarded(rewriter::RewriteSQLResponse *response,
  const DB::ASTPtr &ast,
  const rewriter::RewriteTableDynamicArgs &args) {
  if (!response || response->code() == rewriter::RewriteCode::Success) return;
  // T2 (an Identifier parameter in a table position) precedes T3 (spec
  // 2026-09-26 §5): nothing below may upgrade its message.
  if (response->message() == kIdentifierParameterMessage) return;
  if (!storageIntegritySurfaceActive(args)) return;
  for (const auto &entry : response->original_accessed_tables())
    if (entry.is_storage_integrity()) return;

  // A failed parse has no proven target. Preserve ParserQuery's diagnostic;
  // lexical lookalikes in malformed SQL must never replace SyntaxError.
  if (!ast) return;
  const auto kind = ast->getQueryKind();
  const auto *drop = ast->as<DB::ASTDropQuery>();
  const bool names_active = kind == DB::IAST::QueryKind::System
    || kind == DB::IAST::QueryKind::Check || (drop && drop->is_dictionary)
    || response->message() == kStorageIntegrityUnmodelledMessage;

  // SYSTEM statements carry their object separately from ON CLUSTER and
  // other operands. Only those structured target fields participate in D2
  // attribution; cluster names and arbitrary words are not database/table
  // events.
  if (const auto *system = ast->as<DB::ASTSystemQuery>()) {
    if (annotateProvenStorageIntegrityName(
          response, system->getDatabase(), system->getTable(), args, names_active)) return;
    for (const auto &[database, table] : system->tables) {
      if (annotateProvenStorageIntegrityName(response, database, table, args, names_active)) return;
    }
    return;
  }

  // Spec 2026-09-26 parity with rewriter-go's AnnotateStorageIntegrityRejectAST:
  // only a proven name — a statement target, then a table or IN-operand read
  // the CTE-aware read walker classifies — upgrades the message. A lexical
  // lookalike (an alias-qualified column `hg_safe.x`, a CTE named like an
  // Active table, a cluster or setting name) keeps the caller's message.
  std::vector<std::pair<std::string, std::string>> targets;
  // A parameter target (table AST present, name empty) proves nothing.
  if (const auto *q = dynamic_cast<const DB::ASTQueryWithTableAndOutput *>(ast.get());
      q && (!q->table || !q->getTable().empty()))
    targets.emplace_back(q->getDatabase(), q->getTable());
  if (const auto *insert = ast->as<DB::ASTInsertQuery>())
    targets.emplace_back(insert->getDatabase(), insert->getTable());
  if (const auto *rename = ast->as<DB::ASTRenameQuery>()) {
    for (const auto &e : rename->getElements()) {
      targets.emplace_back(e.from.getDatabase(), rename->database ? "" : e.from.getTable());
      targets.emplace_back(e.to.getDatabase(), rename->database ? "" : e.to.getTable());
    }
  }
  if (drop && drop->database_and_tables) {
    for (const auto &single : drop->getRewrittenASTsOfSingleTable(ast)) {
      if (const auto *one = single->as<DB::ASTDropQuery>())
        targets.emplace_back(one->getDatabase(), one->getTable());
    }
  }
  if (const auto *backup = ast->as<DB::ASTBackupQuery>()) {
    for (const auto &e : backup->elements) {
      if (e.type == DB::ASTBackupQuery::TABLE) {
        targets.emplace_back(e.database_name, e.table_name);
        targets.emplace_back(e.new_database_name, e.new_table_name);
      } else if (e.type == DB::ASTBackupQuery::DATABASE) {
        targets.emplace_back(e.database_name, "");
        targets.emplace_back(e.new_database_name, "");
      }
    }
  }
  if (const auto *create = ast->as<DB::ASTCreateQuery>()) {
    if (!create->as_table.empty()) targets.emplace_back(create->as_database, create->as_table);
    if (create->targets && create->hasTargetTableID(DB::ViewTarget::To)) {
      const auto to = create->getTargetTableID(DB::ViewTarget::To);
      targets.emplace_back(to.database_name, to.table_name);
    }
  }
  for (const auto &[database, table] : targets) {
    if (database.empty() && table.empty()) continue;
    if (annotateProvenStorageIntegrityName(response, database, table, args, names_active)) return;
  }

  // Reads: rewriter-go's CollectSelectTables names only a qualified SI
  // physical table in a table or IN-operand position. A one-part quoted name
  // (`hg_safe.x`) is one table of the current database, and a table function's
  // namespace arguments are T5's to decide.
  if (!readsAreProven(*ast)) return;
  // A SHOW body is held outside `children`.
  std::vector<DB::ASTPtr> read_roots{ast};
  if (const auto *show = ast->as<DB::ASTShowTablesQuery>())
    read_roots = {show->where_expression, show->limit_length};
  else if (const auto *columns = ast->as<DB::ASTShowColumnsQuery>())
    read_roots = {columns->where_expression, columns->limit_length};
  else if (const auto *indexes = ast->as<DB::ASTShowIndexesQuery>())
    read_roots = {indexes->where_expression};
  std::vector<StorageIntegrityReadRef> events;
  for (const auto &root : read_roots)
    if (root) collectReadRefs(root, events, InOperandReading::SelectRewrite);
  for (const auto &event : events) {
    std::string database;
    std::string table;
    if (event.kind == StorageIntegrityReadRef::Kind::Table) {
      if (event.split_one_part) continue;
      database = event.database;
      table = event.table;
    } else if (event.namespace_ref.source == NamespaceRefSource::InTable
               && event.namespace_ref.resolved && !event.namespace_ref.uses_current_database) {
      database = event.namespace_ref.database;
      table = event.namespace_ref.table;
    }
    if (database.empty() || table.empty() || !isStorageIntegrityPhysicalDatabase(database, args))
      continue;
    response->set_message(storageIntegrityPhysicalRejectMessage(database + "." + table));
    return;
  }
}

} // namespace

void annotateStorageIntegrityReject(rewriter::RewriteSQLResponse *response,
  const DB::ASTPtr &ast,
  const rewriter::RewriteTableDynamicArgs &args) {
  if (!response) return;
  // Runs from a destructor: nothing may escape. The annotation is
  // message-only, so a failure keeps the caller's refusal exactly as it was
  // (its code is never touched, and Success never reaches this point).
  std::string original;
  bool saved = false;
  try {
    original = response->message();
    saved = true;
    annotateStorageIntegrityRejectUnguarded(response, ast, args);
  } catch (const std::exception &e) {
    if (saved) response->set_message(original);
    std::cerr << "[si-annotate] warn: annotation skipped: " << e.what() << std::endl;
  } catch (...) {
    if (saved) response->set_message(original);
    std::cerr << "[si-annotate] warn: annotation skipped: unknown exception" << std::endl;
  }
}

} // namespace rewriter_handlers
