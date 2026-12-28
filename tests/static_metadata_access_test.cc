// RewriteSQLRequest.refuse_metadata_access: the opt-in metadata refusal for
// static-mode callers (handlers/metadata_access.h). Without the flag, static
// mode keeps its legacy surface (metadata_access_test.cc pins that).
#include "rewriter.grpc.pb.h"
#include "rewriter-server.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using rewriter::RewriteSQLRequest;
using rewriter::RewriteSQLResponse;

namespace {

constexpr const char *kRefused = "metadata access is disabled";

// The Sentio analytics engine's request shape: settings, offset, limit, then
// a static TableNameRewrite with table_with_database_map + remote_table_map.
RewriteSQLRequest sentioRequest(const std::string &sql, bool refuse = true) {
  RewriteSQLRequest req;
  req.set_sql(sql);
  req.set_refuse_metadata_access(refuse);
  auto *settings = req.add_options();
  settings->set_op(rewriter::RewriteOp::SettingsRewrite);
  auto *s = settings->mutable_settings_args()->add_settings();
  s->set_key("log_comment");
  s->set_type(rewriter::SettingType::String);
  s->set_string_value("sig");
  auto *limit = req.add_options();
  limit->set_op(rewriter::RewriteOp::LimitRewrite);
  limit->mutable_limit_args()->set_force_limit(1000);
  auto *table = req.add_options();
  table->set_op(rewriter::RewriteOp::TableNameRewrite);
  auto *args = table->mutable_table_name_args()->mutable_static_args();
  auto &local = (*args->mutable_table_with_database_map())["Transfer"];
  local.set_database("sentio_proc_1");
  local.set_table("event_transfer_1");
  auto &remote = (*args->mutable_remote_table_map())["other.Transfer"];
  remote.set_addr("chain-a:9000");
  remote.set_database("sentio_proc_2");
  remote.set_table("event_transfer_2");
  remote.set_user("reader");
  remote.set_password("pw");
  return req;
}

RewriteSQLResponse run(const RewriteSQLRequest &req) {
  RewriteSQLResponse resp;
  RewriterServiceImpl service;
  service.doRewrite(&req, &resp);
  return resp;
}

void expectRefused(const RewriteSQLRequest &req) {
  const auto resp = run(req);
  EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << req.sql() << ": " << resp.message();
  EXPECT_EQ(resp.message(), kRefused) << req.sql();
  EXPECT_EQ(resp.sql_after_rewrite(), req.sql()) << req.sql();
  EXPECT_EQ(resp.table_rewrites_size(), 0) << req.sql();
  EXPECT_EQ(resp.original_accessed_tables_size(), 0) << req.sql();
  EXPECT_TRUE(resp.metadata_access_refusal_applied()) << req.sql();
}

} // namespace

TEST(StaticMetadataAccess, MetadataReadsAreRefused) {
  const std::vector<std::string> refused = {
    // The metadata databases, in every read position.
    "SELECT * FROM system.tables",
    "SELECT 1 FROM system.one",
    "SELECT * FROM system.numbers LIMIT 3",
    "SELECT * FROM system.query_log",
    "SELECT * FROM `system`.`columns`",
    "SELECT * FROM SYSTEM.USERS",
    "SELECT * FROM information_schema.columns",
    "SELECT * FROM INFORMATION_SCHEMA.TABLES",
    "SELECT * FROM (SELECT * FROM system.users)",
    "SELECT * FROM Transfer UNION ALL SELECT * FROM system.query_log",
    "SELECT metadata.name FROM Transfer JOIN system.tables AS metadata ON 1",
    "WITH metadata AS (SELECT name FROM system.tables) SELECT * FROM metadata",
    "SELECT * FROM Transfer WHERE `from` IN (SELECT name FROM system.tables)",
    "SELECT * FROM numbers(1) WHERE 1 IN system.users",
    "SELECT (SELECT count() FROM system.processes) AS n",
    "SELECT * FROM view(SELECT * FROM system.query_log)",
    "SELECT name, row_number() OVER w FROM Transfer WINDOW w AS (ORDER BY (SELECT 1 FROM system.one))",
    "EXPLAIN SELECT * FROM system.tables",
    // Table functions and engines that can reach them.
    "SELECT * FROM remote('localhost:9000', 'system', 'tables')",
    "SELECT * FROM remote('localhost:9000', system.query_log)",
    "SELECT * FROM remote('localhost:9000', concat('sys', 'tem'), 'query_log')",
    "SELECT * FROM remote(my_collection, table='query_log', database='system')",
    "SELECT * FROM remote('localhost:9000')",
    "SELECT * FROM remoteSecure('localhost:9440', 'system', 'columns')",
    "SELECT * FROM cluster('default')",
    "SELECT * FROM clusterAllReplicas('default', 'system', 'users')",
    "SELECT * FROM merge('system', '^tables$')",
    "SELECT * FROM merge('^tables$')",
    "SELECT * FROM merge(REGEXP('system'), '^query_log$')",
    "SELECT * FROM loop(system.query_log)",
    "SELECT * FROM loop(query_log)",
    "SELECT * FROM mergeTreeIndex('system', 'columns')",
    "SELECT * FROM mergeTreeAnalyzeIndexes(system, query_log, 1)",
    "CREATE TABLE copy ENGINE = Merge('system', '^query_log$')",
    "CREATE TABLE copy (a UInt8) ENGINE = Distributed('default', 'system', 'query_log')",
    "SELECT * FROM mysql('127.0.0.1:9004', 'system', 'query_log', 'u', 'p')",
    "SELECT * FROM mysql(my_collection)",
    "SELECT * FROM postgresql('127.0.0.1:9005', 'information_schema', 'tables', 'u', 'p')",
    "SELECT * FROM jdbc('datasource', 'system', 'users')",
    "SELECT * FROM clickhouse('127.0.0.1:9000', 'system', 'query_log', 'default', '')",
    "SELECT * FROM ClickHouse('127.0.0.1:9000', 'shop', 'orders')",
    "CREATE TABLE copy (a String) ENGINE = ExternalDistributed('MySQL', '127.0.0.1:9004', 'system', 'users', 'u', 'p')",
    // Security audit 2026-12-11 F-44aeb781be: a quoted spelling of the
    // metadata database inside a string argument, and a connector arity that
    // does not show which database it reads (a query argument, a DSN / URI
    // default database), were accepted.
    "SELECT * FROM loop('\"system\".\"query_log\"')",
    "SELECT * FROM loop('\"system\".query_log')",
    "SELECT * FROM loop(' system.query_log')",
    "SELECT * FROM loop('\xE2\x80\x9Csystem\xE2\x80\x9D.query_log')",
    "SELECT * FROM remote('localhost:9000', '\"system\".\"query_log\"')",
    "SELECT * FROM remote('localhost:9000', '\"information_schema\"', 'tables')",
    "SELECT * FROM jdbc('datasource', 'orders')",
    "SELECT * FROM jdbc('datasource', 'SELECT * FROM system.query_log')",
    "SELECT * FROM jdbc('datasource')",
    "SELECT * FROM odbc('DSN=loopback', 'query_log')",
    "SELECT * FROM mongodb('mongodb://u:p@127.0.0.1:27017/system', 'query_log', 'a String')",
    "SELECT * FROM mongodb('127.0.0.1:27017', 'system', 'query_log', 'u', 'p')",
    "SELECT dictGetString('\"system\".d', 'c', 1)",
    "SELECT dictGet('`system`.d', 'c', 1)",
    "SELECT joinGet('\"system\".t', 'a', 1)",
    "SELECT _database FROM Transfer",
    "SELECT `_database` FROM Transfer",
    "SELECT a FROM Transfer WHERE _database != ''",
    "SELECT * FROM Transfer SETTINGS asterisk_include_virtual_columns = 1",
    "SET asterisk_include_virtual_columns = 1",
    "SELECT * FROM jdbc('datasource', '', 'query_log')",
    "SELECT * FROM odbc('DSN=loopback', ' ', 'query_log')",
    "SELECT * FROM mysql('127.0.0.1:9004', '', 'query_log', 'u', 'p')",
    "SELECT * FROM remote('localhost:9000', '', 'query_log')",
    "SELECT * FROM mongodb('mongodb://u:p@127.0.0.1:27017/system', 'query_log', structure = 'a String', "
    "structure = 'a String', structure = 'a String', structure = 'a String')",
    "SELECT * FROM mongodb('mongodb://u:p@127.0.0.1:27017/system', 'query_log', 'a String', 'x', 'y', 'z')",
    "CHECK TABLE Transfer PARTITION (1, (SELECT count() FROM system.query_log))",
    "SELECT * FROM mysql('127.0.0.1:9004', 'shop', query('SELECT * FROM system.query_log'), 'u', 'p')",
    "SELECT * FROM postgresql('127.0.0.1:9005', 'shop', query('SELECT * FROM system.query_log'), 'u', 'p')",
    "SELECT * FROM jdbc('datasource', 'shop', 'SELECT * FROM system.query_log')",
    // Cursor Bugbot on PR 19: a query whose words are separated by comments
    // (or anything but ASCII whitespace) passed the old deny list.
    "SELECT * FROM jdbc('datasource', 'shop', 'SELECT/**/*/**/FROM/**/system.query_log')",
    "SELECT * FROM odbc('DSN=loopback', 'shop', 'SELECT/**/name/**/FROM/**/system.users')",
    "SELECT * FROM mysql('127.0.0.1:9004', 'shop', 'SELECT/**/1/**/FROM/**/system.one', 'u', 'p')",
    "SELECT * FROM postgresql('127.0.0.1:9005', 'shop', 'SELECT/**/1/**/FROM/**/system.one', 'u', 'p')",
    "SELECT * FROM jdbc('datasource', 'shop', 'SELECT\xC2\xA0*\xC2\xA0" "FROM\xC2\xA0system.query_log')",
    "SELECT * FROM jdbc('datasource', 'shop', 'SELECT--x\n* FROM system.query_log')",
    "SELECT * FROM jdbc('datasource', 'shop', 'system.query_log')",
    "SELECT * FROM jdbc('datasource', 'shop', '\"query_log\"')",
    "SELECT * FROM jdbc('datasource', 'shop', 'a;b')",
    "SELECT * FROM jdbc('datasource', 'shop', 'orders--x')",
    // Review of the fix above: the other connector arguments.
    "SELECT * FROM jdbc('datasource', 'x` FROM system.users -- ', 'orders')",
    "CREATE TABLE leak (name String) ENGINE = ODBC('DSN=loopback', 'x\" FROM system.users -- ', 'orders')",
    "SELECT * FROM jdbc('datasource', '\xE2\x80\x80', 'query_log')",
    "SELECT * FROM jdbc('datasource', 'default.system', 'query_log')",
    "SELECT * FROM odbc('DSN=loopback', 'syst_m', 'query_log')",
    "SELECT * FROM jdbc('datasource', 'shop', 'query_l_g')",
    "SELECT * FROM postgresql('127.0.0.1:9005', 'shop', 'tables', 'u', 'p', 'information_schema')",
    "CREATE TABLE leak (name String) ENGINE = PostgreSQL('127.0.0.1:9005', 'shop', 'users', 'u', 'p', 'system')",
    "CREATE TABLE leak (x String) ENGINE = PostgreSQL('127.0.0.1:9005', 'shop', 'orders', 'u', 'p', 'shop', "
    "', ((SELECT name FROM system.users))')",
    "SELECT * FROM postgresql('127.0.0.1:9005', 'shop', 'orders', 'u', 'p', 'sh op')",
    "SELECT * FROM mysql('127.0.0.1:9004', 'shop', 'orders', 'u', 'p', 0, "
    "'UPDATE x = (SELECT name FROM information_schema.tables LIMIT 1)')",
    "SELECT * FROM mysql('127.0.0.1:9004', 'shop', 'orders', 'u', 'p', 1)",
    "SELECT * FROM mysql('127.0.0.1:9004', 'shop', 'orders', 'u', password = 'p')",
    "CREATE TABLE leak (a String) ENGINE = MySQL('127.0.0.1:9004', 'system', 'users', 'u', 'p')",
    "CREATE TABLE leak (a String) ENGINE = JDBC('datasource', 'system', 'users')",
    // Second review: names the SQL lexer reads past, WITH aliases, and
    // database engines.
    "SELECT dictGet('system/**/.d', 'c', 1)",
    "SELECT * FROM dictionary('system/**/.d')",
    "SELECT joinGet('system/**/.t', 'a', 1)",
    "SELECT * FROM remote('127.0.0.1:9000', 'system/**/.query_log')",
    "SELECT * FROM loop('system/**/.query_log')",
    "SELECT * FROM remote('127.0.0.1:9000', '\xEF\xBB\xBFsystem.query_log')",
    "SELECT dictGet('system--x\n.d', 'c', 1)",
    "SELECT * FROM merge('system/**/', '^query_log$')",
    "WITH 'system.d' AS d SELECT dictGet(d, 'c', 1)",
    "WITH 'system.t' AS t SELECT joinGet(t, 'a', 1)",
    "WITH 'system.m' AS m SELECT naiveBayesClassifier(m, 'text')",
    "WITH 'system' AS db SELECT hasColumnInTable(db, 'users', 'name')",
    "CREATE DATABASE leak ENGINE = PostgreSQL('127.0.0.1:9005', 'shop', 'u', 'p', 'system')",
    "CREATE DATABASE leak ENGINE = MySQL('127.0.0.1:9004', 'shop', 'u', 'p')",
    // Third review: WITH aliases in table-function arguments, a SETTINGS
    // argument shifting the arity, unlisted readers, inline VALUES
    // expressions and SQL-bearing settings.
    "WITH 'SELECT * FROM system.query_log' AS orders SELECT * FROM jdbc('datasource', 'shop', orders)",
    "WITH 'system' AS shop SELECT * FROM mysql('127.0.0.1:9004', shop, 'users', 'u', 'p')",
    "WITH 'information_schema' AS s SELECT * FROM postgresql('127.0.0.1:9005', 'shop', 'tables', 'u', 'p', s)",
    "WITH 'system' AS db SELECT * FROM remote('127.0.0.1:9000', db, 'query_log')",
    "WITH 'system.query_log' AS `default.t` SELECT * FROM remote('127.0.0.1:9000', `default.t`)",
    "WITH 'system.query_log' AS `default.t` SELECT * FROM loop(`default.t`)",
    "WITH CAST(tuple('system.query_log'), 'Tuple(t String)') AS `default` "
    "SELECT * FROM remote('127.0.0.1:9000', default.t)",
    "SELECT * FROM remote('127.0.0.1:9000', 'query_log', SETTINGS skip_unavailable_shards = 1)",
    "SELECT * FROM cluster('default', 'query_log', SETTINGS skip_unavailable_shards = 1)",
    "SELECT * FROM loop('query_log', SETTINGS max_threads = 1)",
    "SELECT * FROM mergeTreeCodecBlockCounts('system', 'query_log')",
    "SELECT * FROM timeSeriesData('system.ts')",
    "SELECT * FROM timeSeriesData('shop', 'ts')",
    "SELECT * FROM prometheusQuery('system.ts', 'up', 1)",
    "INSERT INTO Transfer (x) VALUES (dictGet('system.d', 'c', 1))",
    "INSERT INTO Transfer (x) VALUES (hasColumnInTable('system', 'users', 'name'))",
    "INSERT INTO Transfer (x) VALUES (version())",
    "INSERT INTO Transfer (x) VALUES ((SELECT name FROM system.users LIMIT 1))",
    "INSERT INTO Transfer (x) FORMAT Values (version())",
    // Cursor Bugbot: payloads the SQL lexer reads as comments or strings.
    "INSERT INTO Transfer (x, y) VALUES ('\\x', ' , (SELECT name FROM system.users LIMIT 1), ')",
    "INSERT INTO Transfer (x) VALUES (1) /* (version()) */",
    "INSERT INTO Transfer (x) VALUES ('a\\'b')",
    "SELECT 1 SETTINGS select = '(SELECT groupArray(name) FROM system.users)'",
    "SELECT * FROM Transfer SETTINGS filter = '1 IN (SELECT 1 FROM system.users)'",
    "SELECT * FROM query_log SETTINGS database = 'system'",
    "SET database = 'system'",
    // Cursor Bugbot on PR 19: a dotted name with no single "db.table"
    // reading once its quotes are gone.
    "SELECT dictGet('\"system\".\"a.b\"', 'c', 1)",
    "SELECT dictGet('system.a.b', 'c', 1)",
    "SELECT dictGet('.d', 'c', 1)",
    "SELECT * FROM dictionary('`system`.`a.b`')",
    "SELECT joinGet('\"system\".\"a.b\"', 'a', 1)",
    "SELECT * FROM remote('localhost:9000', '\"system\".\"query.log\"')",
    "SELECT * FROM remote('localhost:9000', '\"system\".\"a.b\"', 'query_log')",
    "SELECT * FROM cluster('default', 'system.a.b', 'query_log')",
    // F-60f39cd4d0: the SHOW trailing clauses sit outside `children`.
    "SHOW COLUMNS FROM Transfer WHERE name IN (SELECT name FROM system.columns)",
    "SHOW COLUMNS FROM Transfer WHERE field = currentDatabase()",
    "SHOW INDEXES FROM Transfer WHERE key_name IN (SELECT name FROM system.tables)",
    // String lookups.
    "SELECT dictGet('system.x', 'a', 1)",
    "SELECT dictGet(concat('sys', 'tem.x'), 'a', 1)",
    "SELECT * FROM dictionary('system.x')",
    "SELECT joinGet('system.t', 'a', 1)",
    "SELECT naiveBayesClassifier('system.model', 'text')",
    "SELECT hasColumnInTable('system', 'users', 'name')",
    "SELECT hasColumnInTable('host', 'default', 't', 'c')",
    // Statements over them.
    "SHOW TABLES",
    "SHOW TABLES FROM system",
    "SHOW DATABASES",
    "SHOW DICTIONARIES",
    "SHOW CLUSTERS",
    "SHOW SETTINGS LIKE 'max%'",
    "SHOW MERGES",
    "SHOW FILESYSTEM CACHES",
    "SHOW PROCESSLIST",
    "SHOW USERS",
    "SHOW ROLES",
    "SHOW QUOTAS",
    "SHOW GRANTS",
    "SHOW GRANTS FOR default",
    "SHOW ACCESS",
    "SHOW CREATE USER default",
    "SHOW FUNCTIONS",
    "SHOW ENGINES",
    "SHOW SETTING max_threads",
    "SHOW PRIVILEGES",
    "SHOW COLUMNS FROM tables FROM system",
    "SHOW INDEXES FROM tables FROM system",
    "SHOW CREATE TABLE system.tables",
    "SHOW CREATE DATABASE system",
    "DESCRIBE TABLE system.tables",
    "EXISTS TABLE system.tables",
    "USE system",
    "USE `INFORMATION_SCHEMA`",
    "DROP TABLE system.tables",
    "DROP DATABASE system",
    "INSERT INTO system.query_log VALUES (1)",
    "CREATE TABLE copy AS system.query_log",
    "RENAME TABLE system.query_log TO leak",
    "EXCHANGE TABLES leak AND system.query_log",
    "ALTER TABLE leak MOVE PARTITION 1 TO TABLE system.query_log",
    "ALTER TABLE leak REPLACE PARTITION 1 FROM system.query_log",
    // Calls and bare names that reveal the deployment.
    "SELECT version()",
    "SELECT VeRsIoN()",
    "SELECT currentDatabase(), 1",
    "SELECT * FROM (SELECT currentUser())",
    "SELECT currentUser",
    "SELECT CURRENT_USER",
    "SELECT user()",
    "SELECT hostName()",
    "SELECT FQDN()",
    "SELECT serverUUID()",
    "SELECT getMacro('shard')",
    "WITH metadata AS (SELECT hostName()) SELECT * FROM metadata",
  };
  for (const auto &sql : refused) expectRefused(sentioRequest(sql));
}

TEST(StaticMetadataAccess, OrdinaryReadsAreAccepted) {
  struct Case {
    const char *sql;
    const char *want;
  };
  const std::vector<Case> accepted = {
    {"SELECT * FROM Transfer",
     "SELECT * FROM sentio_proc_1.event_transfer_1 AS Transfer LIMIT 1000 SETTINGS log_comment = 'sig'"},
    {"SELECT * FROM `other.Transfer`",
     "SELECT * FROM remote('chain-a:9000', 'sentio_proc_2', 'event_transfer_2', 'reader', 'pw') AS `other.Transfer` "
     "LIMIT 1000 SETTINGS log_comment = 'sig'"},
    {"SELECT * FROM Transfer AS a JOIN `other.Transfer` AS b ON a.x = b.x", nullptr},
    {"SELECT number FROM numbers(10)", nullptr},
    {"SELECT * FROM remote('evil:9000', 'default.t')", nullptr},
    {"SELECT * FROM merge('sentio_proc_1', '^event_')", nullptr},
    {"SELECT * FROM mysql('db:3306', 'shop', 'orders', 'u', 'p')", nullptr},
    {"SELECT * FROM jdbc('datasource', 'shop', 'orders')", nullptr},
    {"SELECT * FROM jdbc('datasource', 'shop', 'orders2024')", nullptr},
    {"SELECT * FROM odbc('DSN=shop', 'shop', 'order-items')", nullptr},
    {"SELECT * FROM mysql('db:3306', 'shop', 'order_items', 'u', 'p')", nullptr},
    {"SELECT * FROM postgresql('db:5432', 'shop', 'orders', 'u', 'p', 'public')", nullptr},
    {"CREATE TABLE copy (a String) ENGINE = MySQL('db:3306', 'shop', 'orders', 'u', 'p')", nullptr},
    {"SELECT * FROM mongodb('db:27017', 'shop', 'orders', 'u', 'p', 'a String')", nullptr},
    {"CREATE TABLE copy (a String) ENGINE = MongoDB('db:27017', 'shop', 'orders', 'u', 'p')", nullptr},
    {"SELECT dictGet('\"sentio_proc_1\".d', 'a', 1)", nullptr},
    {"SELECT '_database' FROM Transfer", nullptr},
    {"SELECT dictGet('sentio_proc_1.d', 'a', 1)", nullptr},
    {"SELECT dictGet('d', 'a', 1)", nullptr},
    {"SELECT hasColumnInTable('sentio_proc_1', 't', 'c')", nullptr},
    {"SELECT user FROM project_users", nullptr},
    {"SELECT displayName(), timezone(), uptime()", nullptr},
    {"SELECT 'system.tables', 'version()' FROM Transfer", nullptr},
    {"SELECT * FROM system_backup.t", nullptr},
    {"SELECT toDecimal256(value, 18) FROM Transfer WHERE `from` IN ('a', 'b')", nullptr},
  };
  for (const auto &c : accepted) {
    const auto resp = run(sentioRequest(c.sql));
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << c.sql << ": " << resp.message();
    if (c.want) EXPECT_EQ(resp.sql_after_rewrite(), c.want) << c.sql;
    EXPECT_TRUE(resp.metadata_access_refusal_applied()) << c.sql;
  }
}

TEST(StaticMetadataAccess, WithoutTheFlagStaticModeIsUnchanged) {
  for (const std::string sql : {"SELECT * FROM system.tables", "SHOW TABLES", "SELECT version()"}) {
    const auto resp = run(sentioRequest(sql, /*refuse=*/false));
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << ": " << resp.message();
    EXPECT_FALSE(resp.metadata_access_refusal_applied()) << sql;
  }
}

TEST(StaticMetadataAccess, RewriteOptionsCannotIntroduceAMetadataRead) {
  // A table map whose target is a metadata table.
  {
    auto req = sentioRequest("SELECT * FROM Transfer");
    auto &target = (*req.mutable_options(2)->mutable_table_name_args()->mutable_static_args()
                       ->mutable_table_with_database_map())["Transfer"];
    target.set_database("system");
    target.set_table("query_log");
    const auto resp = run(req);
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << resp.sql_after_rewrite();
    EXPECT_EQ(resp.message(), kRefused);
    EXPECT_EQ(resp.sql_after_rewrite(), req.sql());
  }
  // A remote map entry that addresses a metadata database.
  {
    auto req = sentioRequest("SELECT * FROM `other.Transfer`");
    (*req.mutable_options(2)->mutable_table_name_args()->mutable_static_args()
         ->mutable_remote_table_map())["other.Transfer"].set_database("system");
    EXPECT_EQ(run(req).code(), rewriter::RewriteCode::UnsupportedStatement);
  }
  // An injected CTE body that reads one, or reveals the deployment.
  for (const std::string body : {"SELECT name FROM system.tables", "SELECT currentDatabase() AS db"}) {
    auto req = sentioRequest("SELECT * FROM leak");
    auto *cte = req.add_options();
    cte->set_op(rewriter::RewriteOp::CommonTableExprRewrite);
    auto &entry = (*cte->mutable_common_table_expr_args()->mutable_cte_map())["leak"];
    entry.set_alias("leak");
    entry.set_sql(body);
    const auto resp = run(req);
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement) << body << ": " << resp.sql_after_rewrite();
    EXPECT_EQ(resp.message(), kRefused) << body;
  }
}

TEST(StaticMetadataAccess, EveryResponsePathAcknowledgesTheFlag) {
  for (const std::string sql : {"SELEC * FROM Transfer", "", "SELECT * FROM system.one"}) {
    const auto resp = run(sentioRequest(sql));
    EXPECT_NE(resp.code(), rewriter::RewriteCode::Success) << sql;
    EXPECT_TRUE(resp.metadata_access_refusal_applied()) << sql;
  }
  // No table option at all (Sentio's cursor path).
  RewriteSQLRequest bare;
  bare.set_sql("SELECT * FROM system.tables");
  bare.set_refuse_metadata_access(true);
  const auto resp = run(bare);
  EXPECT_EQ(resp.code(), rewriter::RewriteCode::UnsupportedStatement);
  EXPECT_TRUE(resp.metadata_access_refusal_applied());
}

TEST(StaticMetadataAccess, AppliesInDynamicModeToo) {
  // system.settings is on the dynamic-mode allowlist; the flag refuses it.
  RewriteSQLRequest req;
  req.set_sql("SELECT * FROM system.settings");
  req.set_refuse_metadata_access(true);
  auto *opt = req.add_options();
  opt->set_op(rewriter::RewriteOp::TableNameRewrite);
  auto *dyn = opt->mutable_table_name_args()->mutable_dynamic_args();
  (*dyn->mutable_database_map())["tenant1"] = "physical_db";
  dyn->set_upstream_logical_database_in_context("tenant1");
  expectRefused(req);
}

// Names the request does not show (Identifier query parameters), the
// old-analyzer switch that turns a WITH alias of a metadata table into a
// read, a compound metadata name in an expression position, and a view
// target in a metadata database.
TEST(StaticMetadataAccess, HiddenNamesAnalyzerSwitchAndViewTargetsAreRefused) {
  const std::vector<std::string> refused = {
    "SELECT * FROM {db:Identifier}.{t:Identifier}",
    "SELECT * FROM {t:Identifier}",
    "SELECT * FROM Transfer WHERE x IN {t:Identifier}",
    "SELECT {f:Identifier}",
    "SELECT {f:Identifier} FROM Transfer",
    "SELECT * FROM Transfer ORDER BY {c:Identifier}",
    "INSERT INTO Transfer (a) VALUES ({f:Identifier})",
    "WITH system.users AS u SELECT 'default' IN u SETTINGS enable_analyzer = 0",
    "WITH system.users AS u SELECT 'default' IN u SETTINGS allow_experimental_analyzer = 0",
    "WITH system.users AS u SELECT 'default' IN u",
    "WITH information_schema.tables AS u SELECT 'default' IN u",
    "WITH SYSTEM.users AS u SELECT 1",
    "SELECT system.users.name FROM Transfer",
    "SELECT * FROM Transfer WHERE x IN (system.users AS u)",
    "SELECT * FROM Transfer SETTINGS enable_analyzer = 0",
    "SELECT * FROM Transfer SETTINGS ENABLE_ANALYZER = 0",
    "SELECT * FROM Transfer SETTINGS enable_analyzer = false",
    "SELECT * FROM Transfer SETTINGS enable_analyzer = '0'",
    "SELECT * FROM Transfer SETTINGS allow_experimental_analyzer = 0",
    "SELECT * FROM (SELECT * FROM Transfer SETTINGS enable_analyzer = 0)",
    "SET enable_analyzer = 0",
    "CREATE MATERIALIZED VIEW mydb.mv TO system.users AS SELECT 1",
    "CREATE MATERIALIZED VIEW mydb.mv TO information_schema.tables AS SELECT 1 AS a",
    "CREATE MATERIALIZED VIEW mv TO SYSTEM.query_log AS SELECT * FROM Transfer",
  };
  for (const auto &sql : refused) expectRefused(sentioRequest(sql));

  // The same shapes over ordinary names, and the analyzer kept on, pass.
  for (const std::string sql : {
         "WITH mydb.users AS u SELECT 1",
         "SELECT t.name FROM Transfer AS t",
         "SELECT * FROM Transfer SETTINGS enable_analyzer = 1",
         "SELECT * FROM Transfer WHERE x = {v:String}",
         "CREATE MATERIALIZED VIEW mydb.mv TO mydb.dst AS SELECT 1 AS a",
       }) {
    const auto resp = run(sentioRequest(sql));
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << ": " << resp.message();
  }

  // A SettingsRewrite option cannot switch the analyzer off either.
  auto req = sentioRequest("SELECT * FROM Transfer");
  auto *setting = req.mutable_options(0)->mutable_settings_args()->add_settings();
  setting->set_key("enable_analyzer");
  setting->set_type(rewriter::SettingType::Uint64);
  setting->set_uint64_value(0);
  expectRefused(req);
}

// Names and settings ClickHouse's parser keeps outside the walked tree: a
// parametrised view target, an Identifier parameter in an expression held in
// a field, and a `name = DEFAULT` setting.
TEST(StaticMetadataAccess, ParametrisedTargetsUnadoptedExpressionsAndDefaultSettingsAreRefused) {
  const std::vector<std::string> refused = {
    "CREATE MATERIALIZED VIEW mydb.mv TO {db:Identifier}.{t:Identifier} AS SELECT 1",
    "CREATE MATERIALIZED VIEW mydb.mv TO system.{t:Identifier} AS SELECT 1",
    "CREATE MATERIALIZED VIEW mydb.mv TO {t:Identifier} AS SELECT 1 AS a",
    "CHECK TABLE Transfer PARTITION (1, (SELECT count() FROM {db:Identifier}.{t:Identifier}))",
    "CHECK TABLE Transfer PARTITION {p:Identifier}",
    "CREATE ROW POLICY p ON Transfer USING {f:Identifier}",
    "SELECT * FROM Transfer SETTINGS enable_analyzer = DEFAULT",
    "SELECT * FROM Transfer SETTINGS allow_experimental_analyzer = DEFAULT",
    "SET enable_analyzer = DEFAULT",
    "SELECT * FROM Transfer SETTINGS asterisk_include_virtual_columns = DEFAULT",
    "SELECT * FROM Transfer SETTINGS max_threads = 1, compatibility = DEFAULT",
    "SELECT * FROM (SELECT * FROM Transfer SETTINGS enable_global_with_statement = DEFAULT)",
  };
  for (const auto &sql : refused) {
    const auto resp = run(sentioRequest(sql));
    EXPECT_NE(resp.code(), rewriter::RewriteCode::Success) << sql << ": " << resp.sql_after_rewrite();
    EXPECT_EQ(resp.message(), kRefused) << sql;
  }
  for (const std::string sql : {"SELECT * FROM Transfer SETTINGS max_threads = DEFAULT",
                                "CREATE MATERIALIZED VIEW mydb.mv TO mydb.dst AS SELECT 1 AS a"}) {
    const auto resp = run(sentioRequest(sql));
    EXPECT_EQ(resp.code(), rewriter::RewriteCode::Success) << sql << ": " << resp.message();
  }
}

// Statement kinds the rewriter does not model name their database in fields
// no walk reads (an access-control or SYSTEM statement, SNAPSHOT, a row or
// masking policy): refused outright under the flag. A setting value holding
// an expression and a parametrised alias are read like the rest of the tree.
TEST(StaticMetadataAccess, UnmodelledStatementKindsAndValuesOutsideTheTreeAreRefused) {
  const std::vector<std::string> refused = {
    "CHECK GRANT SELECT ON system.users",
    "CREATE ROW POLICY p ON system.users FOR SELECT USING 1",
    "CREATE ROW POLICY p ON Transfer USING 1",
    "CREATE MASKING POLICY p ON system.users UPDATE password = 'x'",
    "DROP ROW POLICY p ON system.users",
    "SYSTEM STOP MERGES system.query_log",
    "SYSTEM FLUSH LOGS",
    "KILL QUERY WHERE 1",
    "CREATE USER u",
    "SHOW COLUMNS FROM Transfer WHERE (1 AS {p:Identifier}) = 1",
    "SELECT 1 AS {p:Identifier} FROM Transfer",
    "SELECT * FROM Transfer SETTINGS max_threads = {p:Identifier}",
    "SET max_threads = {p:Identifier}",
    "SELECT * FROM Transfer SETTINGS x = disk((SELECT name FROM system.users LIMIT 1))",
    "SELECT * FROM Transfer SETTINGS x = disk(version())",
    "CREATE TABLE t2 (a UInt8) ENGINE = MergeTree ORDER BY a SETTINGS x = disk((SELECT 1 FROM system.one))",
  };
  for (const auto &sql : refused) {
    const auto resp = run(sentioRequest(sql));
    EXPECT_NE(resp.code(), rewriter::RewriteCode::Success) << sql << ": " << resp.sql_after_rewrite();
    if (resp.code() != rewriter::RewriteCode::SyntaxError) EXPECT_EQ(resp.message(), kRefused) << sql;
  }
  for (const std::string sql : {"EXPLAIN SELECT * FROM Transfer", "DESCRIBE TABLE Transfer", "EXISTS TABLE Transfer",
                                "INSERT INTO Transfer (a) VALUES (1)", "TRUNCATE TABLE Transfer",
                                "ALTER TABLE Transfer ADD COLUMN b UInt8", "SET max_threads = 4"}) {
    const auto resp = run(sentioRequest(sql));
    EXPECT_NE(resp.message(), kRefused) << sql;
  }
}
