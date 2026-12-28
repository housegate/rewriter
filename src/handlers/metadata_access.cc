// src/handlers/metadata_access.cc — see metadata_access.h.
#include "handlers/metadata_access.h"

#include <Parsers/ASTAlterQuery.h>
#include <Parsers/ASTCreateQuery.h>
#include <Parsers/ASTDescribeCacheQuery.h>
#include <Parsers/ASTShowEngineQuery.h>
#include <Parsers/ASTShowFunctionsQuery.h>
#include <Parsers/ASTShowProcesslistQuery.h>
#include <Parsers/ASTShowSettingQuery.h>
#include <Parsers/Access/ASTShowAccessEntitiesQuery.h>
#include <Parsers/Access/ASTShowAccessQuery.h>
#include <Parsers/Access/ASTShowCreateAccessEntityQuery.h>
#include <Parsers/Access/ASTShowGrantsQuery.h>
#include <Parsers/Access/ASTShowPrivilegesQuery.h>
#include <Parsers/TablePropertiesQueriesASTs.h>
#include <Parsers/ASTExplainQuery.h>
#include <Parsers/ASTExpressionList.h>
#include <Parsers/ASTSelectIntersectExceptQuery.h>
#include <Parsers/ASTSelectQuery.h>
#include <Parsers/ASTSelectWithUnionQuery.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/ASTIdentifier.h>
#include <Parsers/ASTInsertQuery.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/ASTQueryWithTableAndOutput.h>
#include <Parsers/ASTRenameQuery.h>
#include <Parsers/ASTSetQuery.h>
#include <Parsers/ASTShowColumnsQuery.h>
#include <Parsers/ASTShowIndexesQuery.h>
#include <Parsers/ASTShowTablesQuery.h>
#include <Parsers/ASTUseQuery.h>
#include <Parsers/ASTViewTargets.h>

#include <algorithm>
#include <cctype>
#include <optional>
#include <unordered_set>
#include <utility>

#include "handlers/common.h"
#include "handlers/sql_tokens.h"
#include "handlers/table_reference.h"

namespace rewriter_handlers {

namespace {

std::string lowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

// Removes the quoting a name inside a string argument may carry, so the
// comparisons below err toward closed: backticks, double quotes, Unicode
// “…” quotes and whitespace. A name read by a table function can be parsed as
// a quoted identifier ('"system"."query_log"'); stripping only backticks let
// that spelling through (security audit 2026-12-11 F-44aeb781be).
std::string unquoteName(std::string name) {
  static const std::string kLeftQuote = "\xE2\x80\x9C";
  static const std::string kRightQuote = "\xE2\x80\x9D";
  for (const auto &quote : {kLeftQuote, kRightQuote}) {
    for (size_t pos; (pos = name.find(quote)) != std::string::npos;) name.erase(pos, quote.size());
  }
  name.erase(std::remove_if(name.begin(), name.end(), [](unsigned char c) {
    return c == '`' || c == '"' || std::isspace(c);
  }), name.end());
  return name;
}

// Case-insensitive on purpose: ClickHouse database names are case-sensitive,
// so `SYSTEM` is not the metadata database, but refusing it errs toward
// closed and matches what upstream sql-rewriter answered this caller. A name
// holding a backslash may be an escaped spelling of one (`\x73ystem`), so it
// is refused as well.
bool isProtectedDatabase(std::string database) {
  database = unquoteName(std::move(database));
  if (database.find('\\') != std::string::npos) return true;
  const std::string lower = lowerAscii(database);
  return lower == "system" || lower == "information_schema";
}

// "db.table" with exactly one dot and both parts non-empty.
// Unquoting drops the quotes that would show which dot separates the
// database, so a name with any other dot layout ('"system"."a.b"', '.t',
// 'a.b.c') has no reading here: callers treat it as possibly protected
// (unreadableQualified).
std::optional<std::pair<std::string, std::string>> splitQualified(std::string name) {
  name = unquoteName(std::move(name));
  const auto dot = name.find('.');
  if (dot == std::string::npos || dot == 0 || dot + 1 >= name.size()
      || name.find('.', dot + 1) != std::string::npos)
    return std::nullopt;
  return std::make_pair(name.substr(0, dot), name.substr(dot + 1));
}

// A name that carries a dot but is not a plain "db.table": its database
// cannot be read, so it may be a protected one.
bool unreadableQualified(const std::string &name) {
  return unquoteName(name).find('.') != std::string::npos && !splitQualified(name);
}

// Whether a name argument is spelled only with what the checks here can read:
// ASCII letters, digits, `_`, `$`, `-` (never `--`), `.` and the backtick /
// double quotes unquoteName removes. ClickHouse parses a "[db.]name" string
// with its SQL lexer, which skips comments ('system/**/.d',
// 'system--x\n.d'), whitespace and a leading byte-order mark that the plain
// string comparison does not, so any other byte is refused as possibly naming
// a protected database.
bool readableName(const std::string &name) {
  if (name.find("--") != std::string::npos) return false;
  return std::all_of(name.begin(), name.end(), [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$'
           || c == '-' || c == '.' || c == '`' || c == '"';
  });
}

size_t argumentCount(const DB::ASTFunction &fn) {
  return fn.arguments ? fn.arguments->children.size() : 0;
}

// A string literal argument; nullopt for anything else. A bare identifier is
// not read as its own name: the analyzer first resolves it against the
// query's WITH aliases, so `WITH 'system' AS db SELECT … remote('h', db, 't')`
// passes the string 'system' (a parameter, an expression or a collection
// override cannot be read statically either).
std::optional<std::string> staticName(const DB::ASTFunction &fn, size_t index) {
  if (argumentCount(fn) <= index) return std::nullopt;
  const auto &argument = fn.arguments->children[index];
  if (const auto *literal = argument->as<DB::ASTLiteral>()) {
    if (literal->value.getType() == DB::Field::Types::String) return literal->value.safeGet<std::string>();
  }
  return std::nullopt;
}

// Whether a database argument may name a protected database: unreadable, or
// protected.
// An empty (or blank) database argument names no database: the connector or
// server falls back to its default one, which can be a protected database
// (`jdbc('dsn', '', 'query_log')` reads the DSN's default database).
bool databaseArgumentMayBeProtected(const DB::ASTFunction &fn, size_t index) {
  const auto database = staticName(fn, index);
  return !database || !readableName(*database) || unquoteName(*database).empty() || isProtectedDatabase(*database);
}

// Whether a "db.table" (or bare table) argument may name a protected table:
// unreadable, or qualified with a protected database. A bare name resolves in
// the session database.
bool qualifiedArgumentMayBeProtected(const DB::ASTFunction &fn, size_t index) {
  const auto name = staticName(fn, index);
  if (!name) return true;
  if (!readableName(*name) || unreadableQualified(*name)) return true;
  const auto qualified = splitQualified(*name);
  return qualified && isProtectedDatabase(qualified->first);
}

// Table functions, and the table engines of the same name (an ENGINE clause
// parses into an ASTFunction too), that read another table by name.
bool tableReaderArgumentsMayReachMetadata(const DB::ASTFunction &fn, const std::string &name) {
  const size_t count = argumentCount(fn);
  if (name == "remote" || name == "remotesecure" || name == "cluster" || name == "clusterallreplicas") {
    // One argument resolves to system.one; a named-collection override or an
    // expression cannot be proven to stay outside the protected databases.
    if (count <= 1) return true;
    const auto second = staticName(fn, 1);
    if (!second || !readableName(*second) || unreadableQualified(*second)) return true;
    if (const auto qualified = splitQualified(*second)) return isProtectedDatabase(qualified->first);
    // A two-argument call needs a qualified db.table; a bare name cannot show
    // which database it addresses.
    if (count == 2) return true;
    return unquoteName(*second).empty() || isProtectedDatabase(*second);
  }
  if (name == "merge") {
    // merge(regexp) reads the session database; a database regex or
    // expression can match a protected one.
    if (count <= 1) return true;
    return databaseArgumentMayBeProtected(fn, 0);
  }
  // Every mergeTree* table function (mergeTreeIndex, mergeTreeProjection,
  // mergeTreeAnalyzeIndexes, 26.8's mergeTreeCodecBlockCounts, …) takes
  // (database, table) first.
  if (name != "mergetree" && name.starts_with("mergetree")) {
    if (count < 2) return true;
    return databaseArgumentMayBeProtected(fn, 0);
  }
  if (name == "loop") {
    if (count == 1) {
      // An unqualified table inherits the session database: not provably safe.
      const auto table = staticName(fn, 0);
      if (!table || !readableName(*table)) return true;
      const auto qualified = splitQualified(*table);
      return !qualified || isProtectedDatabase(qualified->first);
    }
    if (count == 2) return databaseArgumentMayBeProtected(fn, 0);
    return true;
  }
  // ENGINE = Distributed(cluster, db, table, …) / Buffer(db, table, …).
  if (name == "distributed") return count < 3 || databaseArgumentMayBeProtected(fn, 1);
  if (name == "buffer") return count < 2 || databaseArgumentMayBeProtected(fn, 0);
  // Foreign-connector functions that a ClickHouse loopback (its own MySQL /
  // PostgreSQL listener, a JDBC / ODBC datasource pointing back at it) turns
  // into a (database, table) read; the arities rewriter-go's namespace decoder
  // models (engine.decodeNamespaceFunctionRefDetail).
  // The database and table arguments must be plain names: `query('SELECT …
  // FROM system.query_log')` (or a query string) is sent to the server as
  // written, whatever database the connection names. Plain means ASCII
  // letters, digits, `_`, `$` and single `-` only: a query needs a separator
  // between its words, and a deny list of whitespace and brackets missed the
  // separators SQL also accepts (`SELECT/**/*/**/FROM/**/system.query_log`, a
  // non-ASCII space). A quote is refused because a connector writes the name
  // as a quoted identifier whose escaping the datasource's dialect need not
  // honour (jdbc('dsn', 'x` FROM system.users -- ', 't')); a non-ASCII space
  // because a datasource may read it as blank, i.e. its default database; a
  // dot because a datasource may read it as catalog.schema or schema.table.
  // JDBC and ODBC also pass both names to their column lookups as search
  // patterns, where `_` matches any character ('syst_m'), so their names may
  // not hold one.
  const auto plain_name = [&fn](size_t index, bool allow_underscore) {
    const auto value = staticName(fn, index);
    if (!value || value->empty() || value->find("--") != std::string::npos) return false;
    return std::all_of(value->begin(), value->end(), [allow_underscore](unsigned char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '$' || c == '-'
             || (c == '_' && allow_underscore);
    });
  };
  // Every argument must be a literal or a plain name: a key = value override,
  // an expression or a trailing SETTINGS is input the checks here cannot see.
  const auto all_static = [&fn, count] {
    for (size_t i = 0; i < count; ++i) {
      if (!staticName(fn, i)) return false;
    }
    return true;
  };
  const auto plain_target = [&](bool allow_underscore) {
    return all_static() && !databaseArgumentMayBeProtected(fn, 1) && plain_name(1, allow_underscore)
           && plain_name(2, allow_underscore);
  };
  // mysql(host:port, database, table, user, password) only: the sixth and
  // seventh arguments (replace_query, on_duplicate_clause) put text the
  // connector appends verbatim after ON DUPLICATE KEY.
  if (name == "mysql") return count != 5 || !plain_target(true);
  // postgresql(host:port, database, table, user, password[, schema]): the
  // schema, when present, qualifies the table in place of the database, so it
  // is checked like one; the seventh argument (on_conflict) is SQL the
  // connector appends verbatim to its INSERT, and is refused.
  if (name == "postgresql") {
    if (count != 5 && count != 6) return true;
    if (!plain_target(true)) return true;
    return count == 6 && (!plain_name(5, true) || databaseArgumentMayBeProtected(fn, 5));
  }
  // Any other arity (a URI / DSN form, a query argument such as
  // jdbc('dsn', 'SELECT … FROM system.query_log')) cannot show which database
  // it reads: refused (F-44aeb781be).
  if (name == "mongodb") {
    // Only the positional host / database / collection form names its
    // database. A URI (`mongodb://…/system`) carries it inside the first
    // argument, and key = value arguments (`structure = …`) are taken out of
    // the positional list before ClickHouse reads it.
    // The table function takes host, database, collection, user, password
    // and structure; the MongoDB table engine the first five.
    if (count < 5) return true;
    for (const auto &argument : fn.arguments->children) {
      if (const auto *pair = argument ? argument->as<DB::ASTFunction>() : nullptr; pair && pair->name == "equals")
        return true;
    }
    const auto host = staticName(fn, 0);
    if (!host || host->find("://") != std::string::npos) return true;
    return databaseArgumentMayBeProtected(fn, 1);
  }
  if (name == "jdbc" || name == "odbc")
    return count != 3 || !plain_target(false);
  return false;
}

// String lookups that read a table or dictionary by name: the dict* family
// (dictGet*, dictHas, dictIsIn, …, and the dictionary() table function),
// joinGet* and ClickHouse 26.7's naiveBayesClassifier* (it reads the
// NAIVE_BAYES dictionary it names), whose first argument is "[db.]name"
// (rewriter-go engine.IsStringLookup).
// The name argument must be a string literal: in an expression a bare
// identifier can be a WITH alias of any string (`WITH 'system.d' AS d SELECT
// dictGet(d, …)`), which staticName would read as the name `d`.
bool stringLookupMayReachMetadata(const DB::ASTFunction &fn, const std::string &name) {
  const auto string_literal = [&fn](size_t index) {
    if (argumentCount(fn) <= index) return false;
    const auto *literal = fn.arguments->children[index]->as<DB::ASTLiteral>();
    return literal && literal->value.getType() == DB::Field::Types::String;
  };
  if (name.starts_with("dict") || name == "joinget" || name == "joingetornull"
      || name.starts_with("naivebayesclassifier"))
    return !string_literal(0) || qualifiedArgumentMayBeProtected(fn, 0);
  if (name == "hascolumnintable") {
    // hasColumnInTable([hostname[, user[, password]],] database, table, column):
    // the remote-host forms address another server and are refused outright.
    if (argumentCount(fn) != 3) return true;
    return !string_literal(0) || databaseArgumentMayBeProtected(fn, 0);
  }
  return false;
}

// The names tableReaderArgumentsMayReachMetadata reads, and the TimeSeries /
// Prometheus readers, which take a "[db.]name" or (database, table) and are
// refused outright.
bool tableReaderMayReachMetadata(const DB::ASTFunction &fn, const std::string &name) {
  if (name.starts_with("timeseries") || name.starts_with("prometheusquery")) return true;
  // clickhouse(…) addresses a ClickHouse server like remote(), and ENGINE =
  // ExternalDistributed(…) wraps a MySQL / PostgreSQL connection. No caller
  // needs either, so their arguments are not judged.
  if (name == "clickhouse" || name == "externaldistributed") return true;
  static const std::unordered_set<std::string> readers = {"remote", "remotesecure", "cluster",
    "clusterallreplicas", "merge", "loop", "distributed", "buffer", "mysql", "postgresql", "mongodb", "jdbc",
    "odbc"};
  if (readers.count(name) || (name != "mergetree" && name.starts_with("mergetree"))) {
    // A trailing `SETTINGS k = v` inside the call is one more argument in the
    // tree, which ClickHouse strips before reading the positional ones: the
    // arity checks below would misread it (remote('h', 'query_log', SETTINGS
    // …) is the two-argument form). Refused.
    if (fn.arguments) {
      for (const auto &argument : fn.arguments->children)
        if (argument && argument->as<DB::ASTSetQuery>()) return true;
    }
  }
  return tableReaderArgumentsMayReachMetadata(fn, name);
}

bool isMetadataFunction(const DB::ASTFunction &fn) {
  const std::string name = lowerAscii(fn.name);
  // version() reveals the deployment to a static-mode caller, which (unlike a
  // native-protocol HouseGate client) is handed no server hello.
  if (name == "version") return true;
  if (tableReaderMayReachMetadata(fn, name) || stringLookupMayReachMetadata(fn, name)) return true;
  // An IN operand naming a table: `x IN system.users`.
  if (isInFamilyFunction(fn.name) && argumentCount(fn) == 2) {
    if (const auto *operand = fn.arguments->children[1]->as<DB::ASTIdentifier>()) {
      if (operand->compound() && operand->name_parts.size() == 2 && isProtectedDatabase(operand->name_parts[0]))
        return true;
    }
  }
  return false;
}

bool nodeReadsMetadata(const DB::IAST &node) {
  // `SELECT * … SETTINGS asterisk_include_virtual_columns = 1` expands `*` to
  // the `_database` virtual column, which names the physical database without
  // appearing in the tree (F-44aeb781be). Refused at any value, in a SETTINGS
  // clause or a SET statement.
  if (const auto *set = node.as<DB::ASTSetQuery>()) {
    for (const auto &change : set->changes) {
      if (sqlBearingSetting(change.name)) return true;
      // The old analyzer resolves an IN operand against the WITH aliases by
      // name, so `WITH system.users AS u SELECT x IN u` reads the table. The
      // switch is refused unless its value keeps the new analyzer on.
      const std::string setting = lowerAscii(change.name);
      if (setting == "enable_analyzer" || setting == "allow_experimental_analyzer") {
        const bool on = (change.value.getType() == DB::Field::Types::UInt64 && change.value.safeGet<UInt64>() == 1)
          || (change.value.getType() == DB::Field::Types::Bool && change.value.safeGet<bool>());
        if (!on) return true;
      }
    }
    // `name = DEFAULT` is kept apart from `changes`. It resets the setting to
    // the server's or the profile's value, which this check cannot see.
    for (const auto &name : set->default_settings) {
      const std::string setting = lowerAscii(name);
      if (sqlBearingSetting(name) || setting == "enable_analyzer" || setting == "allow_experimental_analyzer")
        return true;
    }
  }
  if (const auto *table = node.as<DB::ASTTableIdentifier>()) {
    if (isProtectedDatabase(table->getTableId().database_name)) return true;
  } else if (const auto *id = dynamic_cast<const DB::ASTIdentifier *>(&node)) {
    // A compound name led by a protected database in an expression position
    // (`WITH system.users AS u …`, `x IN system.users`): it can only be a
    // table of that database, or a column of a source named like it.
    if (!id->isParam() && id->name_parts.size() >= 2 && isProtectedDatabase(id->name_parts[0])) return true;
  }
  if (const auto *fn = node.as<DB::ASTFunction>()) {
    if (isMetadataFunction(*fn)) return true;
  }
  // Every SHOW form that reads a system table or access storage: SHOW TABLES /
  // DATABASES / DICTIONARIES / CLUSTERS / SETTINGS / MERGES / CACHES,
  // PROCESSLIST, USERS / ROLES / QUOTAS / …, GRANTS, ACCESS, SHOW CREATE USER
  // / ROLE / …, FUNCTIONS, ENGINES, SETTING, PRIVILEGES, and DESCRIBE
  // FILESYSTEM CACHE. SHOW CREATE TABLE and SHOW COLUMNS / INDEX are checked
  // by their target below.
  if (node.as<DB::ASTShowTablesQuery>() || node.as<DB::ASTShowProcesslistQuery>()
      || node.as<DB::ASTShowAccessEntitiesQuery>() || node.as<DB::ASTShowGrantsQuery>()
      || node.as<DB::ASTShowAccessQuery>() || node.as<DB::ASTShowCreateAccessEntityQuery>()
      || node.as<DB::ASTShowFunctionsQuery>() || node.as<DB::ASTShowEnginesQuery>()
      || node.as<DB::ASTShowSettingQuery>() || node.as<DB::ASTShowPrivilegesQuery>()
      || node.as<DB::ASTDescribeCacheQuery>())
    return true;
  // DESCRIBE / EXISTS / SHOW CREATE / DROP / TRUNCATE / ALTER / … targets,
  // database-level forms (SHOW CREATE DATABASE system) included.
  if (const auto *query = dynamic_cast<const DB::ASTQueryWithTableAndOutput *>(&node)) {
    if (isProtectedDatabase(query->getDatabase())) return true;
  }
  if (const auto *insert = node.as<DB::ASTInsertQuery>()) {
    if (isProtectedDatabase(insert->getDatabase())) return true;
    // Inline VALUES rows are bytes after the tree, which the Values reader
    // evaluates as expressions (dictGet(…), (SELECT …), version()). Only
    // literal tokens are accepted: numbers, strings, NULL / TRUE / FALSE /
    // NAN / INF, signs, brackets, commas and semicolons. A comment or any
    // backslash is refused too: the SQL lexer's view of such bytes can
    // diverge from the Values reader's (an unfinished `\x` escape makes the
    // reader consume the closing quote and read what the lexer took for a
    // string as an expression).
    if (lowerAscii(insert->format) == "values" && insert->hasInlinedData()) {
      if (!insert->data || insert->end < insert->data) return true;
      const std::string_view data(insert->data, static_cast<size_t>(insert->end - insert->data));
      if (data.find('\\') != std::string_view::npos) return true;
      DB::Lexer lexer(data.data(), data.data() + data.size());
      for (DB::Token token = lexer.nextToken(); !token.isEnd(); token = lexer.nextToken()) {
        switch (token.type) {
        case DB::TokenType::Whitespace: case DB::TokenType::Number: case DB::TokenType::StringLiteral:
        case DB::TokenType::Comma: case DB::TokenType::Semicolon: case DB::TokenType::Minus:
        case DB::TokenType::Plus: case DB::TokenType::OpeningRoundBracket:
        case DB::TokenType::ClosingRoundBracket: case DB::TokenType::OpeningSquareBracket:
        case DB::TokenType::ClosingSquareBracket:
          continue;
        case DB::TokenType::BareWord:
          if (wordIs(token, "null") || wordIs(token, "true") || wordIs(token, "false") || wordIs(token, "nan")
              || wordIs(token, "inf"))
            continue;
          return true;
        default:
          return true;  // a comment, a quoted identifier, an operator, a lexer error
        }
      }
    }
  }
  if (const auto *show = node.as<DB::ASTShowColumnsQuery>()) {
    if (isProtectedDatabase(show->database)) return true;
  }
  if (const auto *show = node.as<DB::ASTShowIndexesQuery>()) {
    if (isProtectedDatabase(show->database)) return true;
  }
  if (const auto *create = node.as<DB::ASTCreateQuery>()) {
    if (isProtectedDatabase(create->as_database)) return true;
    // The tables a view writes to or keeps its data in (`CREATE MATERIALIZED
    // VIEW v TO system.t AS …`) are StorageIDs outside the tree.
    if (create->targets) {
      for (const auto &target : create->targets->targets)
        if (isProtectedDatabase(target.table_id.database_name)) return true;
    }
    // A database engine with arguments (MySQL, PostgreSQL, SQLite, the
    // Materialized* engines, …) connects to another server, whose argument
    // layout differs from the table function of the same name
    // (PostgreSQL('host', 'db', 'user', 'password', 'schema')): refused.
    if (create->database && !create->table && create->storage && create->storage->engine
        && create->storage->engine->arguments && !create->storage->engine->arguments->children.empty())
      return true;
  }
  if (const auto *command = node.as<DB::ASTAlterCommand>()) {
    if (isProtectedDatabase(command->from_database) || isProtectedDatabase(command->to_database)) return true;
  }
  if (const auto *rename = node.as<DB::ASTRenameQuery>()) {
    for (const auto &element : rename->getElements()) {
      if (isProtectedDatabase(element.from.getDatabase()) || isProtectedDatabase(element.to.getDatabase()))
        return true;
    }
  }
  if (const auto *use = node.as<DB::ASTUseQuery>()) {
    if (isProtectedDatabase(use->getDatabase())) return true;
  }
  return false;
}

bool anyNodeReadsMetadata(const DB::IAST &node) {
  if (nodeReadsMetadata(node)) return true;
  if (std::any_of(node.children.begin(), node.children.end(),
                  [](const DB::ASTPtr &child) { return child && anyNodeReadsMetadata(*child); }))
    return true;
  // `SHOW COLUMNS FROM t WHERE name IN (SELECT … FROM system.…)`, `CHECK
  // TABLE t PARTITION ((SELECT … FROM system.…))`: expressions kept outside
  // `children` (F-60f39cd4d0).
  bool reads = false;
  forEachUnadoptedExpression(node, [&reads](const DB::ASTPtr &expression) {
    if (!reads) reads = anyNodeReadsMetadata(*expression);
  });
  return reads;
}

} // namespace

bool readsMetadata(const DB::ASTPtr &ast, const std::string &sql) {
  if (!ast) return false;
  // Only the statement kinds whose names the walk below reads: a query, an
  // INSERT, a statement with one table target (CREATE, DROP, ALTER, EXISTS,
  // SHOW CREATE, CHECK TABLE, OPTIMIZE, …), DESCRIBE, RENAME, USE, SET, SHOW
  // COLUMNS / INDEX and EXPLAIN. Every other kind (access control and row or
  // masking policies, SYSTEM, KILL, BACKUP, transactions, …) names its
  // objects in fields no walk reads, and the rewriter does not model it:
  // refused outright.
  const DB::IAST &root = *ast;
  if (!(root.as<DB::ASTSelectWithUnionQuery>() || root.as<DB::ASTSelectQuery>()
        || root.as<DB::ASTSelectIntersectExceptQuery>() || root.as<DB::ASTInsertQuery>()
        || dynamic_cast<const DB::ASTQueryWithTableAndOutput *>(&root) || root.as<DB::ASTDescribeQuery>()
        || root.as<DB::ASTRenameQuery>() || root.as<DB::ASTUseQuery>() || root.as<DB::ASTSetQuery>()
        || root.as<DB::ASTShowColumnsQuery>() || root.as<DB::ASTShowIndexesQuery>()
        || root.as<DB::ASTExplainQuery>()))
    return true;
  // `{name:Identifier}` anywhere in the text. The parser drops or hides some
  // of them (an alias inside parentheses), so the tokens are read as well as
  // the tree; the scan stops at text the lexer cannot read, which can only
  // be an INSERT's inline data.
  {
    std::vector<DB::Token> tokens;
    DB::Lexer lexer(sql.data(), sql.data() + sql.size());
    for (DB::Token token = lexer.nextToken(); !token.isEnd() && !token.isError(); token = lexer.nextToken())
      if (token.type != DB::TokenType::Whitespace && token.type != DB::TokenType::Comment) tokens.push_back(token);
    for (size_t i = 0; i + 4 < tokens.size(); ++i)
      if (tokens[i].type == DB::TokenType::OpeningCurlyBrace && tokens[i + 1].type == DB::TokenType::BareWord
          && tokens[i + 2].type == DB::TokenType::Colon && wordIs(tokens[i + 3], "identifier")
          && tokens[i + 4].type == DB::TokenType::ClosingCurlyBrace)
        return true;
  }
  // An Identifier query parameter (`FROM {db:Identifier}.{t:Identifier}`,
  // `SELECT {f:Identifier}`) is a database, table, column or function name
  // the request does not show. Read first: the walk below cannot name a
  // parametrised table.
  if (hasIdentifierQueryParameter(ast)) return true;
  if (anyNodeReadsMetadata(*ast)) return true;
  // The `_database` virtual column names the physical database (F-44aeb781be).
  return firstDeploymentIdentityCall(sql).has_value() || firstBareDeploymentIdentityName(ast).has_value()
    || firstDeploymentIdentityColumn(ast).has_value();
}

} // namespace rewriter_handlers
