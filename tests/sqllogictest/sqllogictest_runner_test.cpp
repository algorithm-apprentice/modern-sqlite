#include "sqllogictest_runner.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace modern_sqlite::slt {
namespace {

TEST(SqllogictestRunner, ComputesRfc1321Md5TestVectors) {
  EXPECT_EQ(ComputeMd5Hex(""), "d41d8cd98f00b204e9800998ecf8427e");
  EXPECT_EQ(ComputeMd5Hex("a"), "0cc175b9c0f1b6a831c399e269772661");
  EXPECT_EQ(ComputeMd5Hex("abc"), "900150983cd24fb0d6963f7d28e17f72");
  EXPECT_EQ(ComputeMd5Hex("message digest"), "f96b697d7cb7938d525a2f31aaf161d0");
  EXPECT_EQ(ComputeMd5Hex("abcdefghijklmnopqrstuvwxyz"), "c3fcd3d76192e4007dfb496cca67e13b");
}

TEST(SqllogictestRunner, ExecutesStatementsQueriesSortsHashesLabelsAndConditionals) {
  constexpr std::string_view kScript = R"(
# Basic sqllogictest dialect verification
statement ok
CREATE TABLE t(a INT, b REAL, c TEXT);
INSERT INTO t VALUES (2, 1.5, 'hi'), (1, NULL, ''), (3, -0.0, 'a' || char(1) || 'b');

statement error
INSERT INTO nonexistent VALUES (1);

onlyif postgresql
statement ok
THIS IS NOT VALID SQLITE SYNTAX;

skipif sqlite
statement ok
ALSO SKIPPED FOR SQLITE;

onlyif postgresql
halt

onlyif postgresql
hash-threshold 100

onlyif sqlite
query IRT nosort
SELECT a, b, c FROM t ORDER BY a
----
1
NULL
(empty)
2
1.500
hi
3
0.000
a@b

# Multi-column rowsort vs valuesort distinction
query IT rowsort
SELECT a, c FROM t WHERE a IN (1, 2)
----
1
(empty)
2
hi

query IT valuesort
SELECT a, c FROM t WHERE a IN (1, 2)
----
(empty)
1
2
hi

# Whitespace-only text cell & empty result set & large real value
query T nosort
SELECT ' '
----
 

query I nosort
SELECT a FROM t WHERE 0
----

query R nosort
SELECT 1725436586697640946858688965569256363112777243042596638790631055949824.0
----
1725436586697640946858688965569256363112777243042596638790631055949824.000

query I rowsort mylabel
SELECT a FROM t
----
1
2
3

query I valuesort mylabel
SELECT a FROM t ORDER BY a DESC
----
3 values hashing to PLACEHOLDER_32_HEX_CHARACTERS_HERE

halt

statement ok
INVALID SQL AFTER HALT MUST BE IGNORED
)";

  const std::string expected_md5 = ComputeMd5Hex("1\n2\n3\n");
  std::string script{kScript};
  const std::size_t pos = script.find("PLACEHOLDER_32_HEX_CHARACTERS_HERE");
  ASSERT_NE(pos, std::string::npos);
  script.replace(pos, std::string_view{"PLACEHOLDER_32_HEX_CHARACTERS_HERE"}.size(), expected_md5);

  const RunStats stats = RunScriptText(ScriptInput{.name = "inline.test", .content = script});
  EXPECT_TRUE(stats.ok()) << (stats.failures.empty() ? "" : stats.failures[0].reason);
  EXPECT_EQ(stats.statements_passed, 2U);
  EXPECT_EQ(stats.statements_failed, 0U);
  EXPECT_EQ(stats.queries_passed, 8U);
  EXPECT_EQ(stats.queries_failed, 0U);
  EXPECT_EQ(stats.skipped, 3U);
}

TEST(SqllogictestRunner, ReportsStatementQueryHeaderAndLabelErrors) {
  constexpr std::string_view kBadScript = R"(
statement ok
SELECT * FROM missing_table;

statement error
SELECT 1;

query I nosort
SELECT 1
----
2

query I nosort lbl
SELECT 1
----
1

query I nosort lbl
SELECT 2
----
2

query Z nosort
SELECT 1
----
1

query I nosort
SELECT 1; SELECT 2
----
1

unknown_directive ok
)";

  const RunStats stats = RunScriptText(ScriptInput{.name = "bad.test", .content = kBadScript});
  EXPECT_FALSE(stats.ok());
  EXPECT_EQ(stats.statements_failed, 2U);
  EXPECT_EQ(stats.queries_passed, 1U);
  EXPECT_EQ(stats.queries_failed, 4U);
  EXPECT_EQ(stats.runner_errors, 1U);
  EXPECT_EQ(stats.failures.size(), 7U);
}

}  // namespace
}  // namespace modern_sqlite::slt
