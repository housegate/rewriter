// Metadata-access gaps closed after comparing with upstream sql-rewriter
// (#23 / #24): a database_map entry routed to a ClickHouse metadata database,
// and calls that reveal the shared deployment (the physical session database,
// the shared ClickHouse user, the host). Both rules are mirrored in
// rewriter-go with the same messages.
#include "rewriter.grpc.pb.h"
#include "rewriter-server.h"
#include "handlers/table_reference.h"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

using rewriter::RewriteSQLRequest;
using rewriter::RewriteSQLResponse;

namespace {

// housegate's shape of dynamic arguments.
rewriter::RewriteTableDynamicArgs *addHousegateArgs(RewriteSQLRequest *req, bool si) {
  auto *opt = req->add_options();
  opt->set_op(rewriter::RewriteOp::TableNameRewrite);
  auto *dyn = opt->mutable_table_name_args()->mutable_dynamic_args();
  (*dyn->mutable_database_map())["tenant1"] = "physical_db";
  dyn->add_known_physical_databases("physical_db");
  for (const char *db : {"physical_db", "hg_safe", "hg_unsafe", "hg_promote"}) dyn->add_protected_databases(db);
  dyn->set_upstream_logical_database_in_context("tenant1");
  if (si) {
    auto *s = dyn->mutable_storage_integrity();
    s->set_contract_version(rewriter::STORAGE_INTEGRITY_CONTRACT_V2);
    for (const char *db : {"hg_safe", "hg_unsafe", "hg_promote"}) s->add_reserved_databases(db);
  }
  return dyn;
}

RewriteSQLResponse run(const RewriteSQLRequest &req) {
  RewriteSQLResponse resp;
  RewriterServiceImpl service;
  service.doRewrite(&req, &resp);
  return resp;
}

RewriteSQLResponse rewrite(const std::string &sql, bool si = false) {
  RewriteSQLRequest req;
  req.set_sql(sql);
  addHousegateArgs(&req, si);
  return run(req);
}

} // namespace

TEST(MetadataAccess, DatabaseMapToAMetadataDatabaseIsInvalid) {
  for (const std::string physical : {"system", "information_schema", "INFORMATION_SCHEMA"}) {
    RewriteSQLRequest req;
    req.set_sql("SELECT * FROM b_db.t");
    auto *dyn = addHousegateArgs(&req, false);
    (*dyn->mutable_database_map())["b_db"] = physical;
    const auto resp = run(req);
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::InvalidRewriteRequest) << physical;
    EXPECT_EQ(resp.message(), "database_map entry \"b_db\" maps to the metadata database \"" + physical + "\"");
    EXPECT_EQ(resp.sql_after_rewrite(), "SELECT * FROM b_db.t");
  }
  // Database names are case-sensitive: `System` is an ordinary database.
  RewriteSQLRequest req;
  req.set_sql("SELECT * FROM b_db.t");
  (*addHousegateArgs(&req, false)->mutable_database_map())["b_db"] = "System";
  EXPECT_EQ(run(req).code(), rewriter::RewriteCode::Success);
}

TEST(MetadataAccess, DeploymentIdentityCallsAreRefusedInDynamicMode) {
  const std::map<std::string, std::string> refused = {
    {"SELECT currentDatabase()", "currentDatabase"},
    {"SELECT CURRENTDATABASE()", "CURRENTDATABASE"},
    {"SELECT database()", "database"},
    {"SELECT currentUser()", "currentUser"},
    {"SELECT user()", "user"},
    {"SELECT hostName()", "hostName"},
    {"SELECT FQDN()", "FQDN"},
    {"SELECT serverUUID()", "serverUUID"},
    {"SELECT getMacro('shard')", "getMacro"},
    {"SELECT * FROM tenant1.t WHERE a = hostName()", "hostName"},
    {"WITH m AS (SELECT currentUser()) SELECT * FROM m", "currentUser"},
    {"SELECT * FROM (SELECT currentDatabase())", "currentDatabase"},
    {"SELECT SCHEMA()", "SCHEMA"},
    {"SELECT currentSchemas(true)", "currentSchemas"},
    {"SELECT fullHostName()", "fullHostName"},
    // Bare names the analyzer resolves as the function (no parentheses).
    {"SELECT currentDatabase", "currentDatabase"},
    {"SELECT a FROM tenant1.o WHERE a IN (current_user)", "current_user"},
    {"SELECT current_user", "current_user"},
    {"SELECT a FROM tenant1.t WHERE b = CURRENT_DATABASE", "CURRENT_DATABASE"},
    {"SELECT authenticatedUser()", "authenticatedUser"},
    {"SELECT authUser()", "authUser"},
    // ClickHouse 26.8 functions.
    {"SELECT pgGetUserById(1)", "pgGetUserById"},
    {"SELECT pg_get_userbyid(1)", "pg_get_userbyid"},
    {"SELECT currentRequestURL()", "currentRequestURL"},
    {"SELECT currentHandler()", "currentHandler"},
  };
  for (const bool si : {false, true}) {
    for (const auto &[sql, name] : refused) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << sql << " si=" << si;
      EXPECT_EQ(resp.message(), "function " + name + " is not accessible") << sql << " si=" << si;
      EXPECT_EQ(resp.sql_after_rewrite(), sql);
    }
  }
}

// Identity names a ClickHouse 26.8.37.168 server reads without a call's
// parentheses (internal design doc 2026-11-14 official ClickHouse switch,
// Step 5). Since 26.5 a bare function name as a higher-order function's first
// argument is that function applied to the lambda arguments when no column or
// alias has the name and the function takes arguments: measured,
// `SELECT arrayMap(currentSchemas, [true])` returns `[['<physical database>']]`
// and `arrayMap(pgGetUserById, [toUInt32(0)])` the shared ClickHouse user. A
// function that allows omitting its parentheses is called by its bare name:
// `SELECT SESSION_USER` (the 26.6 alias of currentUser) returns the shared
// user, and the 26.8 currentRequestURL / currentHandler resolve the same way.
// Every spelling is refused like the call; a column of that name is refused
// too, a deliberate over-refusal.
TEST(MetadataAccess, ClickHouse268BareIdentityNamesAreRefused) {
  const std::map<std::string, std::string> refused = {
    {"SELECT arrayMap(currentSchemas, [true])", "currentSchemas"},
    {"SELECT arrayMap(current_schemas, [true])", "current_schemas"},
    {"SELECT arrayMap(CURRENTSCHEMAS, [true])", "CURRENTSCHEMAS"},
    {"SELECT arrayMap(`currentSchemas`, [true])", "currentSchemas"},
    {"SELECT arrayFilter(x -> has(x, 'a'), arrayMap(currentSchemas, [true]))", "currentSchemas"},
    {"SELECT arrayMap(pgGetUserById, [toUInt32(0)])", "pgGetUserById"},
    {"SELECT arrayMap(pg_get_userbyid, [1])", "pg_get_userbyid"},
    {"SELECT a FROM tenant1.o WHERE has(arrayMap(currentSchemas, [true]), [s])", "currentSchemas"},
    {"SELECT SESSION_USER", "SESSION_USER"},
    {"SELECT session_user", "session_user"},
    {"SELECT a FROM tenant1.o WHERE s = SESSION_USER", "SESSION_USER"},
    {"SELECT currentRequestURL", "currentRequestURL"},
    {"SELECT currentHandler", "currentHandler"},
    {"SELECT current_schemas FROM tenant1.o", "current_schemas"},
  };
  for (const bool si : {false, true}) {
    for (const auto &[sql, name] : refused) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << sql << " si=" << si;
      EXPECT_EQ(resp.message(), "function " + name + " is not accessible") << sql << " si=" << si;
      EXPECT_EQ(resp.sql_after_rewrite(), sql);
      EXPECT_EQ(resp.table_rewrites_size(), 0) << sql;
    }
  }
  // A bare function name that reveals nothing, a qualified column and a
  // function whose bare name the server cannot call stay accepted.
  for (const std::string sql : {"SELECT arrayMap(negate, [1, 2])", "SELECT arrayMap(toString, [a]) FROM tenant1.o",
                                "SELECT o.currentSchemas FROM tenant1.o AS o", "SELECT pgTableIsVisible(1)",
                                "SELECT arrayMap(pg_table_is_visible, [1])", "SELECT 'SESSION_USER'"}) {
    const auto resp = rewrite(sql);
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << ": " << resp.message();
  }
}

// ClickHouse 26.8's AI functions (aiGenerate, aiClassify, aiExtract,
// aiTranslate, aiEmbed, aiFilter, aiRedact, aiSimilarity, and their AI*
// aliases) send their text to an LLM provider (internal design doc
// 2026-11-14 official ClickHouse switch, Step 5). They are generally
// available (`allow_experimental_ai_functions` is obsolete) and take their
// provider, endpoint and API key from the named collection the call's
// `credentials` parameter or the `ai_function_*_default_credentials` setting
// names; a SQL-created collection is admitted by default
// (`ai_function_allow_sql_named_collections`). Whether a collection exists
// that the one ClickHouse user every tenant shares may use is deployment
// configuration the rewriter cannot see, and the server answers an unknown
// name with `There is no named collection`, so every spelling is refused in
// dynamic mode, as a call and as a higher-order function's bare argument.
TEST(MetadataAccess, AIFunctionsAreRefusedInDynamicMode) {
  const std::map<std::string, std::string> refused = {
    {"SELECT aiGenerate('hi')", "aiGenerate"},
    {"SELECT AIGenerate('hi')", "AIGenerate"},
    {"SELECT aiClassify('x', ['a', 'b'])", "aiClassify"},
    {"SELECT AIClassify('x', ['a', 'b'])", "AIClassify"},
    {"SELECT aiExtract('x', 'name')", "aiExtract"},
    {"SELECT AIExtract('x', 'name')", "AIExtract"},
    {"SELECT aiTranslate('x', 'fr')", "aiTranslate"},
    {"SELECT AITranslate('x', 'fr')", "AITranslate"},
    {"SELECT aiEmbed('x')", "aiEmbed"},
    {"SELECT AIEmbed('x')", "AIEmbed"},
    {"SELECT aiFilter('x', 'is it')", "aiFilter"},
    {"SELECT AIFilter('x', 'is it')", "AIFilter"},
    {"SELECT aiRedact('x', ['email'])", "aiRedact"},
    {"SELECT AIRedact('x', ['email'])", "AIRedact"},
    {"SELECT aiSimilarity('x', 'y')", "aiSimilarity"},
    {"SELECT AISimilarity('x', 'y')", "AISimilarity"},
    {"SELECT `aiGenerate`('hi')", "aiGenerate"},
    {"SELECT aigenerate('hi')", "aigenerate"},
    {"SELECT aiGenerate('hi', map('credentials', 'c'))", "aiGenerate"},
    {"SELECT a FROM tenant1.o WHERE aiFilter(s, 'cond')", "aiFilter"},
    {"INSERT INTO tenant1.o (s) VALUES (aiGenerate('x'))", "aiGenerate"},
    {"INSERT INTO tenant1.p SELECT aiGenerate(s) FROM tenant1.o", "aiGenerate"},
    {"CREATE TABLE tenant1.n (a String DEFAULT aiGenerate('x')) ENGINE = Memory", "aiGenerate"},
    {"CREATE VIEW tenant1.v AS SELECT aiGenerate(s) FROM tenant1.o", "aiGenerate"},
    {"SELECT arrayMap(x -> aiGenerate(x), ['a'])", "aiGenerate"},
    {"SELECT arrayMap(aiGenerate, ['x'])", "aiGenerate"},
    {"SELECT arrayMap(AIEmbed, ['x'])", "AIEmbed"},
    {"SELECT arrayFilter(aiFilter, ['a'], ['c'])", "aiFilter"},
  };
  for (const bool si : {false, true}) {
    for (const auto &[sql, name] : refused) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << sql << " si=" << si;
      EXPECT_EQ(resp.message(), "function " + name + " is not accessible") << sql << " si=" << si;
      EXPECT_EQ(resp.sql_after_rewrite(), sql);
      EXPECT_EQ(resp.table_rewrites_size(), 0) << sql;
    }
  }
  // A string, a qualified column and a name that only starts like one are not calls.
  for (const std::string sql : {"SELECT 'aiGenerate(1)'", "SELECT o.aiEmbed FROM tenant1.o AS o",
                                "SELECT aiGenerated(1) FROM tenant1.o"}) {
    const auto resp = rewrite(sql);
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << ": " << resp.message();
  }
  // Static mode keeps its legacy surface, as for the identity calls.
  RewriteSQLRequest req;
  req.set_sql("SELECT aiGenerate('hi')");
  auto *opt = req.add_options();
  opt->set_op(rewriter::RewriteOp::TableNameRewrite);
  opt->mutable_table_name_args()->mutable_static_args();
  EXPECT_EQ(run(req).code(), rewriter::RewriteCode::Success);
}

// Step 5 fix round 1 (internal design doc 2026-11-14 official ClickHouse
// switch): the other routes to a bare refused name, each measured on
// 26.8.37.168. An `APPLY(f)` column transformer calls f on every column
// (`SELECT * APPLY(pgGetUserById) FROM (SELECT toUInt32(0) AS a)` returns the
// shared user) and keeps f as a string, not an identifier. An INSERT's
// inline Values text is raw bytes the Values reader evaluates
// (`INSERT INTO t (s) VALUES (SESSION_USER)`, with or without SETTINGS,
// stores the shared user). The opaque positions rewriter-go reads as text
// (INSERT … SETTINGS … SELECT, ALTER … UPDATE, a column DEFAULT in ALTER)
// were already refused here and are pinned for parity, with the pre-existing
// bare currentUser / currentDatabase. An Identifier query parameter in an expression is substituted before
// analysis (`SELECT {f:Identifier}` with f = session_user returns the shared
// user) and the request carries no values: `statement is not supported`.
TEST(MetadataAccess, ClickHouse268FixRoundOneRoutesAreRefused) {
  const std::vector<std::pair<std::string, std::string>> refused = {
    {"SELECT * APPLY(aiGenerate) FROM tenant1.o", "aiGenerate"},
    {"SELECT COLUMNS('s') APPLY aiEmbed FROM tenant1.o", "aiEmbed"},
    {"SELECT COLUMNS('a') APPLY(pgGetUserById) FROM tenant1.o", "pgGetUserById"},
    {"SELECT COLUMNS('a') APPLY currentSchemas FROM tenant1.o", "currentSchemas"},
    {"SELECT * APPLY(currentDatabase) FROM tenant1.o", "currentDatabase"},
    {"INSERT INTO tenant1.o (s) SETTINGS max_threads = 1 SELECT arrayMap(currentSchemas, [true])", "currentSchemas"},
    {"INSERT INTO tenant1.o (s) SETTINGS max_threads = 1 SELECT arrayMap(aiGenerate, ['x'])", "aiGenerate"},
    {"ALTER TABLE tenant1.o UPDATE s = toString(arrayMap(aiGenerate, ['x'])) WHERE 1", "aiGenerate"},
    {"ALTER TABLE tenant1.o UPDATE s = SESSION_USER WHERE 1", "SESSION_USER"},
    {"ALTER TABLE tenant1.o MODIFY COLUMN s String DEFAULT SESSION_USER", "SESSION_USER"},
    {"INSERT INTO tenant1.o (s) SETTINGS max_threads = 1 VALUES (SESSION_USER)", "SESSION_USER"},
    {"INSERT INTO tenant1.o (s) VALUES (SESSION_USER)", "SESSION_USER"},
    {"INSERT INTO tenant1.o (s) VALUES ('a'), (`session_user`)", "session_user"},
    {"INSERT INTO tenant1.o (s) SETTINGS max_threads = 1 SELECT currentDatabase", "currentDatabase"},
    {"ALTER TABLE tenant1.o UPDATE s = currentUser WHERE 1", "currentUser"},
    {"ALTER TABLE tenant1.o MODIFY COLUMN s String DEFAULT currentDatabase", "currentDatabase"},
    {"INSERT INTO tenant1.o (s) SETTINGS max_threads = 1 VALUES (currentUser)", "currentUser"},
    {"INSERT INTO tenant1.o (s) VALUES (current_user)", "current_user"},
  };
  const std::vector<std::string> parameters = {
    "SELECT arrayMap({f:Identifier}, ['x'])",
    "SELECT {f:Identifier}",
    "SELECT {f:Identifier} FROM tenant1.o",
    "SELECT a FROM tenant1.o WHERE s = {f:Identifier}",
  };
  for (const bool si : {false, true}) {
    for (const auto &[sql, name] : refused) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << sql << " si=" << si;
      EXPECT_EQ(resp.message(), "function " + name + " is not accessible") << sql << " si=" << si;
      EXPECT_EQ(resp.sql_after_rewrite(), sql);
      EXPECT_EQ(resp.table_rewrites_size(), 0) << sql;
    }
    for (const auto &sql : parameters) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << sql << " si=" << si;
      EXPECT_EQ(resp.message(), "statement is not supported") << sql << " si=" << si;
      EXPECT_EQ(resp.sql_after_rewrite(), sql);
    }
    // Accepted: an ordinary APPLY, a String parameter, a qualified name, and
    // the user / database aliases (the documented residual).
    for (const std::string sql : {"SELECT * APPLY(toString) FROM tenant1.o", "SELECT {v:String}",
                                  "SELECT t.hostName FROM tenant1.t AS t", "SELECT user, database FROM tenant1.t",
                                  "INSERT INTO tenant1.o (s) VALUES ('hostName')"}) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << " si=" << si << ": " << resp.message();
    }
  }
}

// Step 5 fix round 1b: the identity and lookup functions measured NOT
// callable by a bare name on 26.8.37.168 (hostName, FQDN, fullHostName,
// serverUUID, authenticatedUser, authUser: UNKNOWN_IDENTIFIER; getMacro and
// the dictGet / joinGet / hasColumnInTable / naiveBayesClassifier lookups:
// a constant argument is required) are ordinary column names when bare, so a
// `hostname` column is accepted and rewritten in every position; their call
// form stays refused. A statement's own target named like a refused bare name
// is an object name, not an expression.
TEST(MetadataAccess, BareNamesOfNonCallableFunctionsAreOrdinaryColumns) {
  for (const bool si : {false, true}) {
    for (const std::string sql : {
           "SELECT hostname FROM tenant1.o WHERE hostname = 'h' ORDER BY hostname",
           "SELECT fqdn, serverUUID, getMacro, dictGet, naiveBayesClassifier FROM tenant1.o",
           "SELECT arrayMap(hostName, ['x']) FROM tenant1.o",
           "SELECT arrayMap(dictGet, ['d'], ['a'], [1]) FROM tenant1.o",
           "ALTER TABLE tenant1.o UPDATE hostname = 'x' WHERE hostname = 'y'",
           "ALTER TABLE tenant1.o MODIFY COLUMN hostname String DEFAULT 'h'",
           "INSERT INTO tenant1.o (hostname) VALUES ('x')",
           "INSERT INTO tenant1.o (hostname) SETTINGS max_threads = 1 VALUES ('x')",
           "INSERT INTO tenant1.o (hostname) SELECT hostname FROM tenant1.p",
         }) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << " si=" << si << ": " << resp.message();
      EXPECT_NE(resp.sql_after_rewrite().find("physical_db.`tenant1.o`"), std::string::npos)
        << sql << " -> " << resp.sql_after_rewrite();
    }
    for (const std::string sql : {"SELECT hostName()", "SELECT getMacro('shard')", "SELECT FQDN() FROM tenant1.o"}) {
      EXPECT_EQ(rewrite(sql, si).code(), rewriter::RewriteCode::UnsupportedStatement) << sql;
    }
    // A statement's own target is not an expression.
    for (const std::string sql : {"CREATE TABLE IF NOT EXISTS session_user (a UInt64) ENGINE = MergeTree ORDER BY a",
                                  "INSERT INTO current_user (a) VALUES (1)"}) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << " si=" << si << ": " << resp.message();
    }
  }
}

// Step 5 fix round 2 (internal design doc 2026-11-14 official ClickHouse
// switch), measured on 26.8.37.168: a refused name after a keyword inside a
// keyword-operand function (`trim(BOTH ' ' FROM SESSION_USER)`, `substring(x
// FROM n)`, `IS DISTINCT FROM`) is an expression (rewriter-go skipped it as an
// object name in opaque text), and the Values reader substitutes an
// Identifier parameter (`INSERT INTO t (a, s) VALUES (2, {f:Identifier})`
// with f = session_user stored `default`). An ALTER action's own column name
// is an object name, as a column declaration's is.
TEST(MetadataAccess, ClickHouse268FixRoundTwoRoutes) {
  const std::vector<std::pair<std::string, std::string>> refused = {
    {"ALTER TABLE tenant1.o UPDATE s = trim(BOTH ' ' FROM SESSION_USER) WHERE 1", "SESSION_USER"},
    {"ALTER TABLE tenant1.o UPDATE s = trim(LEADING 'x' FROM currentUser) WHERE 1", "currentUser"},
    {"ALTER TABLE tenant1.o UPDATE s = trim(BOTH ' ' FROM `session_user`) WHERE 1", "session_user"},
    {"ALTER TABLE tenant1.o UPDATE s = substring(SESSION_USER FROM 1 FOR 3) WHERE 1", "SESSION_USER"},
    {"ALTER TABLE tenant1.o MODIFY COLUMN s String DEFAULT trim(BOTH ' ' FROM SESSION_USER)", "SESSION_USER"},
    {"ALTER TABLE tenant1.o UPDATE s = 'z' WHERE s IS DISTINCT FROM SESSION_USER", "SESSION_USER"},
    {"ALTER TABLE tenant1.o UPDATE s = 'z' WHERE s IS NOT DISTINCT FROM current_user", "current_user"},
    {"ALTER TABLE tenant1.o UPDATE s = toString(EXTRACT(DAY FROM now())) || currentUser WHERE 1", "currentUser"},
    {"INSERT INTO tenant1.o (s) VALUES (toString(tuple(SESSION_USER).1))", "SESSION_USER"},
  };
  for (const bool si : {false, true}) {
    for (const auto &[sql, name] : refused) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << sql << " si=" << si;
      EXPECT_EQ(resp.message(), "function " + name + " is not accessible") << sql << " si=" << si;
    }
    for (const std::string sql : {"INSERT INTO tenant1.o (s) VALUES ({f:Identifier})",
                                  "INSERT INTO tenant1.o (s) FORMAT Values ({f:Identifier})",
                                  "INSERT INTO tenant1.o (s) VALUES ('a'), ({ f : Identifier })"}) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << sql << " si=" << si;
      EXPECT_EQ(resp.message(), "statement is not supported") << sql << " si=" << si;
    }
    // Refused whatever the message (an IN operand naming a table in a
    // mutation is R2; `position(a IN b)` is read as an IN there too).
    for (const std::string sql : {"ALTER TABLE tenant1.o UPDATE s = 'z' WHERE s IN session_user",
                                  "ALTER TABLE tenant1.o UPDATE a = position('a' IN SESSION_USER) WHERE 1",
                                  "INSERT INTO tenant1.o (s) SETTINGS max_threads = 1 SELECT trim(BOTH ' ' FROM SESSION_USER)"}) {
      EXPECT_NE(rewrite(sql, si).code(), rewriter::RewriteCode::Success) << sql << " si=" << si;
    }
    for (const std::string sql : {"ALTER TABLE tenant1.o ADD COLUMN session_user String",
                                  "ALTER TABLE tenant1.o DROP COLUMN session_user",
                                  "ALTER TABLE tenant1.o RENAME COLUMN session_user TO s2",
                                  "ALTER TABLE tenant1.o ADD COLUMN c String AFTER session_user",
                                  "ALTER TABLE tenant1.o MODIFY COLUMN s String DEFAULT substring(s FROM 1)",
                                  "INSERT INTO tenant1.o (s) VALUES ('{f:Identifier}')", "INSERT INTO tenant1.o (s) VALUES ({v:String})"}) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << " si=" << si << ": " << resp.message();
    }
  }
}

// ClickHouse 26.8 gives MergeTree, Memory, Log, View, MaterializedView and
// system tables a `_database` virtual column holding the physical database.
TEST(MetadataAccess, DatabaseVirtualColumnIsRefusedInDynamicMode) {
  for (const bool si : {false, true}) {
    for (const std::string sql : {
           "SELECT _database FROM tenant1.o",
           "SELECT o._database FROM tenant1.o",
           "SELECT `_database` FROM tenant1.o",
           "SELECT a FROM tenant1.o WHERE _database != ''",
           "SELECT a FROM (SELECT a, _database AS d FROM tenant1.o)",
           "SELECT _database FROM system.one",
           "INSERT INTO tenant1.p SELECT _database FROM tenant1.o",
         }) {
      const auto resp = rewrite(sql, si);
      EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << sql << " si=" << si;
      EXPECT_EQ(resp.message(), "virtual column _database is not accessible") << sql << " si=" << si;
      EXPECT_EQ(resp.sql_after_rewrite(), sql);
    }
    // A string, an alias that only spells the name, and another case are not the column.
    for (const std::string sql : {"SELECT '_database' FROM tenant1.o", "SELECT _DATABASE FROM tenant1.o"}) {
      EXPECT_EQ(rewrite(sql, si).code(), rewriter::RewriteCode::Success) << sql << " si=" << si;
    }
  }
}

// Security audit 2026-12-11 F-60f39cd4d0: the identity walks read only
// `children`, and the SHOW trailing clauses sit outside it, so a SHOW COLUMNS
// / INDEXES WHERE predicate on a bare identity name or `_database` was a
// LIKE oracle on the physical database or the shared user.
TEST(MetadataAccess, ShowTrailingClausesAreReadByTheIdentityChecks) {
  for (const bool si : {false, true}) {
    for (const std::string sql : {
           "SHOW COLUMNS FROM tenant1.o WHERE current_database LIKE 'p%'",
           "SHOW COLUMNS FROM tenant1.o WHERE session_user = 'default'",
           "SHOW INDEXES FROM tenant1.o WHERE current_database LIKE 'p%'",
           "SHOW COLUMNS FROM tenant1.o WHERE _database LIKE 'p%'",
         }) {
      const auto resp = rewrite(sql, si);
      EXPECT_NE(resp.code(), rewriter::RewriteCode::Success) << sql << " si=" << si << ": " << resp.sql_after_rewrite();
    }
  }
}

TEST(MetadataAccess, OtherCallsAndNamesAreAccepted) {
  // A qualified column, the ordinary-column aliases (user, database: a known
  // residual) and GRANT's CURRENT_USER keyword are not identity references.
  for (const std::string sql : {"SELECT version()", "SELECT 'hostName()' AS s", "SELECT user FROM tenant1.t",
                                "SELECT timezone()", "SELECT `user` FROM tenant1.t", "SELECT 1 -- hostName()",
                                "SELECT t.currentUser FROM tenant1.t AS t", "SELECT user, database FROM tenant1.t",
                                "GRANT SELECT ON tenant1.t TO CURRENT_USER",
                                // A table named like an identity function, before its column list.
                                "INSERT INTO user (a) VALUES (1)", "INSERT INTO TABLE database (a) VALUES (1)",
                                "CREATE TABLE schema (a UInt64) ENGINE = MergeTree ORDER BY a",
                                "CREATE TABLE IF NOT EXISTS hostName (a UInt64) ENGINE = MergeTree ORDER BY a"}) {
    const auto resp = rewrite(sql);
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << ": " << resp.message();
  }
}

TEST(MetadataAccess, StaticModeKeepsItsLegacySurface) {
  RewriteSQLRequest req;
  req.set_sql("SELECT hostName()");
  auto *opt = req.add_options();
  opt->set_op(rewriter::RewriteOp::TableNameRewrite);
  opt->mutable_table_name_args()->mutable_static_args();
  EXPECT_EQ(run(req).code(), rewriter::RewriteCode::Success);
}

TEST(MetadataAccess, FirstDeploymentIdentityCallReadsTokens) {
  using rewriter_handlers::firstDeploymentIdentityCall;
  EXPECT_EQ(firstDeploymentIdentityCall("SELECT a, hostName(), currentUser()"), "hostName");
  EXPECT_EQ(firstDeploymentIdentityCall("SELECT `hostName`()"), "hostName");
  EXPECT_EQ(firstDeploymentIdentityCall("SELECT hostName /* c */ ()"), "hostName");
  EXPECT_FALSE(firstDeploymentIdentityCall("SELECT t.hostName()"));
  EXPECT_FALSE(firstDeploymentIdentityCall("SELECT 'currentUser()'"));
  EXPECT_FALSE(firstDeploymentIdentityCall("SELECT hostName"));
  EXPECT_FALSE(firstDeploymentIdentityCall("CREATE USER u IDENTIFIED BY 'p'"));
  EXPECT_FALSE(firstDeploymentIdentityCall("INSERT INTO user (a) VALUES (1)"));
  EXPECT_FALSE(firstDeploymentIdentityCall("CREATE TABLE IF NOT EXISTS schema (a UInt64) ENGINE = Memory"));
  EXPECT_FALSE(firstDeploymentIdentityCall("CREATE MATERIALIZED VIEW mv TO database (a UInt64) AS SELECT 1 AS a"));
  EXPECT_EQ(firstDeploymentIdentityCall("INSERT INTO t (a) SELECT user()"), "user");
}

namespace {

// The probe's arguments: housegate's shape with two logical databases on one
// physical database and project_db as the session database.
RewriteSQLResponse rewriteCorpus(const std::string &sql, bool si) {
  RewriteSQLRequest req;
  req.set_sql(sql);
  auto *opt = req.add_options();
  opt->set_op(rewriter::RewriteOp::TableNameRewrite);
  auto *dyn = opt->mutable_table_name_args()->mutable_dynamic_args();
  (*dyn->mutable_database_map())["project_db"] = "physical_db";
  (*dyn->mutable_database_map())["other_db"] = "physical_db";
  dyn->add_known_physical_databases("physical_db");
  for (const char *db : {"physical_db", "hg_safe", "hg_unsafe", "hg_promote"}) dyn->add_protected_databases(db);
  dyn->set_upstream_logical_database_in_context("project_db");
  dyn->set_upstream_physical_database_in_context("physical_db");
  if (si) {
    auto *s = dyn->mutable_storage_integrity();
    s->set_contract_version(rewriter::STORAGE_INTEGRITY_CONTRACT_V2);
    for (const char *db : {"hg_safe", "hg_unsafe", "hg_promote"}) s->add_reserved_databases(db);
  }
  return run(req);
}

} // namespace

// Upstream sql-rewriter's metadata-access corpus (#23 / #24), run with
// housegate's dynamic arguments with the SI surface inactive. Upstream refuses
// all of `system` and information_schema; here the system-table allowlist
// (spec 2026-09-26 §5) decides, so the class (c) tables the Sentio driver
// reads (`tables`, `columns`, `parts`, …) stay a documented passthrough until
// its step 2 (housegate/housegate#218), and every information_schema table is
// refused. `SYSTEM` is not `system` (ClickHouse names are case-sensitive): it
// is an unmapped database, refused as such (housegate/housegate#336). Every refusal is pinned with its
// message; with the SI surface active each is still refused.
TEST(MetadataAccess, UpstreamCorpusOutcomes) {
  struct Case {
    const char *sql;
    rewriter::RewriteCode code;
    const char *message;  // checked for a refusal
  };
  const std::vector<Case> cases = {
    {"ALTER TABLE leak MOVE PARTITION 1 TO TABLE system.query_log", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"ALTER TABLE leak REPLACE PARTITION 1 FROM system.query_log", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"CREATE TABLE copy AS system.query_log", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"DESCRIBE TABLE system.tables", rewriter::RewriteCode::Success, ""},
    {"DROP TABLE system.tables", rewriter::RewriteCode::InvalidRewriteRequest, "DROP TABLE target references logical database 'system' which is not in database_map and not a known physical database; u"},
    {"EXCHANGE TABLES leak AND system.query_log", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"EXCHANGE TABLES system.query_log AND leak", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"EXISTS TABLE system.tables", rewriter::RewriteCode::InvalidRewriteRequest, "EXISTS TABLE target references logical database 'system' which is not in database_map and not a known physical database;"},
    {"RENAME TABLE leak TO system.query_log", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"RENAME TABLE system.query_log TO leak", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"SELECT * FROM (SELECT * FROM system.users)", rewriter::RewriteCode::UnsupportedStatement, "system table system.users is not accessible"},
    {"SELECT * FROM (SELECT currentDatabase())", rewriter::RewriteCode::UnsupportedStatement, "function currentDatabase is not accessible"},
    {"SELECT * FROM (SELECT currentUser())", rewriter::RewriteCode::UnsupportedStatement, "function currentUser is not accessible"},
    {"SELECT * FROM SYSTEM.SETTINGS", rewriter::RewriteCode::InvalidRewriteRequest, "database \"SYSTEM\" does not resolve through the caller's databases (it is not mapped for this account, or the account has no access)"},
    {"SELECT * FROM SYSTEM.USERS", rewriter::RewriteCode::InvalidRewriteRequest, "database \"SYSTEM\" does not resolve through the caller's databases (it is not mapped for this account, or the account has no access)"},
    {"SELECT * FROM Transfer UNION ALL SELECT * FROM system.query_log", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"SELECT * FROM `system`.`columns`", rewriter::RewriteCode::Success, ""},
    {"SELECT * FROM `system`.`settings`", rewriter::RewriteCode::Success, ""},
    {"SELECT * FROM cluster('default')", rewriter::RewriteCode::UnsupportedStatement, "table function cluster is not accepted"},
    {"SELECT * FROM cluster('default', 'system', 'tables')", rewriter::RewriteCode::UnsupportedStatement, "table function cluster is not accepted"},
    {"SELECT * FROM cluster('default', system.query_log)", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"SELECT * FROM clusterAllReplicas('default', 'system', 'users')", rewriter::RewriteCode::UnsupportedStatement, "system table system.users is not accessible"},
    {"SELECT * FROM information_schema.columns", rewriter::RewriteCode::UnsupportedStatement, "database information_schema is not accessible; tenant-filtered metadata reads are tracked in housegate/housegate#218"},
    {"SELECT * FROM information_schema.schemata", rewriter::RewriteCode::UnsupportedStatement, "database information_schema is not accessible; tenant-filtered metadata reads are tracked in housegate/housegate#218"},
    {"SELECT * FROM information_schema.tables", rewriter::RewriteCode::UnsupportedStatement, "database information_schema is not accessible; tenant-filtered metadata reads are tracked in housegate/housegate#218"},
    {"SELECT * FROM INFORMATION_SCHEMA.TABLES", rewriter::RewriteCode::UnsupportedStatement, "database INFORMATION_SCHEMA is not accessible; tenant-filtered metadata reads are tracked in housegate/housegate#218"},
    {"SELECT * FROM loop(`information_schema`.`tables`)", rewriter::RewriteCode::UnsupportedStatement, "database information_schema is not accessible; tenant-filtered metadata reads are tracked in housegate/housegate#218"},
    {"SELECT * FROM loop(concat('system', '.query_log'))", rewriter::RewriteCode::UnsupportedStatement, "table function loop is not accepted"},
    {"SELECT * FROM loop(system.query_log)", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"SELECT * FROM merge('system', '^tables$')", rewriter::RewriteCode::UnsupportedStatement, "system table system.^tables$ is not accessible"},
    {"SELECT * FROM merge(REGEXP('system'), '^query_log$')", rewriter::RewriteCode::UnsupportedStatement, "table function merge is not accepted"},
    {"SELECT * FROM merge(information_schema, '^tables$')", rewriter::RewriteCode::UnsupportedStatement, "database information_schema is not accessible; tenant-filtered metadata reads are tracked in housegate/housegate#218"},
    {"SELECT * FROM mergeTreeIndex('system', 'columns')", rewriter::RewriteCode::UnsupportedStatement, "table function mergeTreeIndex is not accepted"},
    {"SELECT * FROM mergeTreeAnalyzeIndexes(system, query_log, 1)", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"SELECT * FROM mergeTreeTextIndex(system, query_log, index_name)", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"SELECT * FROM remote('localhost:9000', 'system', 'tables')", rewriter::RewriteCode::UnsupportedStatement, "table function remote is not accepted"},
    {"SELECT * FROM remote('localhost:9000', concat('sys', 'tem'), 'query_log')", rewriter::RewriteCode::UnsupportedStatement, "table function remote is not accepted"},
    {"SELECT * FROM remote(my_collection, table='query_log', database='system')", rewriter::RewriteCode::UnsupportedStatement, "table function remote is not accepted"},
    {"SELECT * FROM remoteSecure('localhost:9440', 'system', 'columns')", rewriter::RewriteCode::UnsupportedStatement, "table function remoteSecure is not accepted"},
    {"SELECT * FROM system.columns", rewriter::RewriteCode::Success, ""},
    {"SELECT * FROM system.databases", rewriter::RewriteCode::Success, ""},
    {"SELECT * FROM system.grants", rewriter::RewriteCode::UnsupportedStatement, "system table system.grants is not accessible"},
    {"SELECT * FROM system.query_log", rewriter::RewriteCode::UnsupportedStatement, "system table system.query_log is not accessible"},
    {"SELECT * FROM system.settings", rewriter::RewriteCode::Success, ""},
    {"SELECT * FROM system.users", rewriter::RewriteCode::UnsupportedStatement, "system table system.users is not accessible"},
    {"SELECT * FROM system.processes", rewriter::RewriteCode::UnsupportedStatement, "system table system.processes is not accessible"},
    {"SELECT * FROM system.clusters", rewriter::RewriteCode::Success, ""},
    {"SELECT * FROM system.macros", rewriter::RewriteCode::UnsupportedStatement, "system table system.macros is not accessible"},
    {"SELECT * FROM system.parts", rewriter::RewriteCode::Success, ""},
    {"SELECT name FROM system.tables WHERE database = currentDatabase()", rewriter::RewriteCode::UnsupportedStatement, "function currentDatabase is not accessible"},
    {"SELECT CURRENTDATABASE()", rewriter::RewriteCode::UnsupportedStatement, "function CURRENTDATABASE is not accessible"},
    {"SELECT database()", rewriter::RewriteCode::UnsupportedStatement, "function database is not accessible"},
    {"SELECT current_database()", rewriter::RewriteCode::UnsupportedStatement, "function current_database is not accessible"},
    {"SELECT CURRENT_USER", rewriter::RewriteCode::UnsupportedStatement, "function CURRENT_USER is not accessible"},
    {"SELECT USER()", rewriter::RewriteCode::UnsupportedStatement, "function USER is not accessible"},
    {"SELECT VeRsIoN()", rewriter::RewriteCode::Success, ""},
    {"SELECT currentDatabase()", rewriter::RewriteCode::UnsupportedStatement, "function currentDatabase is not accessible"},
    {"SELECT currentUser", rewriter::RewriteCode::UnsupportedStatement, "function currentUser is not accessible"},
    {"SELECT currentUser()", rewriter::RewriteCode::UnsupportedStatement, "function currentUser is not accessible"},
    {"SELECT current_user()", rewriter::RewriteCode::UnsupportedStatement, "function current_user is not accessible"},
    {"SELECT hostName()", rewriter::RewriteCode::UnsupportedStatement, "function hostName is not accessible"},
    {"SELECT FQDN()", rewriter::RewriteCode::UnsupportedStatement, "function FQDN is not accessible"},
    {"SELECT serverUUID()", rewriter::RewriteCode::UnsupportedStatement, "function serverUUID is not accessible"},
    {"SELECT getMacro('shard')", rewriter::RewriteCode::UnsupportedStatement, "function getMacro is not accessible"},
    {"SELECT displayName()", rewriter::RewriteCode::Success, ""},
    {"SELECT tcpPort()", rewriter::RewriteCode::Success, ""},
    {"SELECT getServerPort('tcp_port')", rewriter::RewriteCode::Success, ""},
    {"SELECT currentRoles()", rewriter::RewriteCode::Success, ""},
    {"SELECT currentProfiles()", rewriter::RewriteCode::Success, ""},
    {"SELECT getSetting('max_threads')", rewriter::RewriteCode::Success, ""},
    {"SELECT shardNum()", rewriter::RewriteCode::Success, ""},
    {"SELECT uptime()", rewriter::RewriteCode::Success, ""},
    {"SELECT timezone()", rewriter::RewriteCode::Success, ""},
    {"SELECT metadata.name FROM Transfer JOIN system.columns AS metadata ON 1", rewriter::RewriteCode::Success, ""},
    {"SELECT metadata.name FROM Transfer JOIN system.tables AS metadata ON 1", rewriter::RewriteCode::Success, ""},
    {"SELECT name FROM SYSTEM.TABLES", rewriter::RewriteCode::InvalidRewriteRequest, "database \"SYSTEM\" does not resolve through the caller's databases (it is not mapped for this account, or the account has no access)"},
    {"SELECT name FROM system.tables LIMIT 10", rewriter::RewriteCode::Success, ""},
    {"SELECT user FROM project_users", rewriter::RewriteCode::Success, ""},
    {"SHOW COLUMNS FROM tables FROM system", rewriter::RewriteCode::Success, ""},
    {"SHOW CREATE TABLE system.tables", rewriter::RewriteCode::InvalidRewriteRequest, "SHOW CREATE TABLE target references logical database 'system' which is not in database_map and not a known physical data"},
    {"SHOW DATABASES", rewriter::RewriteCode::Success, ""},
    {"SHOW ENGINES", rewriter::RewriteCode::Success, ""},
    {"SHOW FUNCTIONS", rewriter::RewriteCode::Success, ""},
    {"SHOW INDEXES FROM tables FROM system", rewriter::RewriteCode::Success, ""},
    {"SHOW PROCESSLIST", rewriter::RewriteCode::UnsupportedStatement, "system table system.processes is not accessible"},
    {"SHOW SETTING max_threads", rewriter::RewriteCode::Success, ""},
    {"SHOW TABLES FROM system", rewriter::RewriteCode::InvalidRewriteRequest, "SHOW TABLES target logical database 'system' is not in database_map and not a known physical database; user does not hav"},
    {"SHOW TABLES FROM information_schema", rewriter::RewriteCode::InvalidRewriteRequest, "SHOW TABLES target logical database 'information_schema' is not in database_map and not a known physical database; user "},
    {"SHOW TABLES", rewriter::RewriteCode::Success, ""},
    {"USE SYSTEM", rewriter::RewriteCode::InvalidRewriteRequest, "USE target 'SYSTEM' is not in database_map and not a known physical database; user does not have this database"},
    {"USE `INFORMATION_SCHEMA`", rewriter::RewriteCode::InvalidRewriteRequest, "USE target 'INFORMATION_SCHEMA' is not in database_map and not a known physical database; user does not have this databa"},
    {"USE system", rewriter::RewriteCode::InvalidRewriteRequest, "USE target 'system' is not in database_map and not a known physical database; user does not have this database"},
    {"USE information_schema", rewriter::RewriteCode::InvalidRewriteRequest, "USE target 'information_schema' is not in database_map and not a known physical database; user does not have this databa"},
    {"USE physical_db", rewriter::RewriteCode::InvalidRewriteRequest, "protected database physical_db is not addressable"},
    {"USE project_db", rewriter::RewriteCode::Success, ""},
    {"WITH metadata AS (SELECT * FROM system.settings) SELECT * FROM metadata", rewriter::RewriteCode::Success, ""},
    {"WITH metadata AS (SELECT hostName()) SELECT * FROM metadata", rewriter::RewriteCode::UnsupportedStatement, "function hostName is not accessible"},
    {"WITH metadata AS (SELECT name FROM system.tables) SELECT * FROM metadata", rewriter::RewriteCode::Success, ""},
    {"SELECT dictGet('system.x', 'a', 1)", rewriter::RewriteCode::UnsupportedStatement, "system table system.x is not accessible"},
    {"SELECT * FROM numbers(1) WHERE 1 IN (SELECT 1 FROM system.users)", rewriter::RewriteCode::UnsupportedStatement, "system table system.users is not accessible"},
    {"SELECT * FROM numbers(1) WHERE 1 IN system.users", rewriter::RewriteCode::UnsupportedStatement, "system table system.users is not accessible"},
    {"SELECT joinGet('system.t', 'a', 1)", rewriter::RewriteCode::UnsupportedStatement, "system table system.t is not accessible"},
    {"SELECT hasColumnInTable('system', 'users', 'name')", rewriter::RewriteCode::UnsupportedStatement, "system table system.users is not accessible"},
  };
  for (const auto &c : cases) {
    const auto off = rewriteCorpus(c.sql, false);
    EXPECT_EQ(off.code(), c.code) << c.sql << ": " << off.message();
    if (c.code != rewriter::RewriteCode::Success) {
      EXPECT_EQ(off.message().substr(0, std::string(c.message).size()), c.message) << c.sql;
      const auto on = rewriteCorpus(c.sql, true);
      EXPECT_NE(on.code(), rewriter::RewriteCode::Success) << c.sql << " [V2]";
    }
  }
}
