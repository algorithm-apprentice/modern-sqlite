#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {
namespace {

template <typename T>
T Must(Result<T> result) {
  if (!result.has_value()) {
    ADD_FAILURE() << "Unexpected error: " << result.error().message();
    std::abort();
  }
  return std::move(*result);
}

std::string ValueToString(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return "NULL";
    case SqlValueType::Integer:
      return std::to_string(value.integer_value().value_or(0));
    case SqlValueType::Real: {
      std::ostringstream oss;
      oss << value.real_value().value_or(0.0);
      return oss.str();
    }
    case SqlValueType::Text:
      return std::string{value.text_value().value_or(Utf8View{}).bytes()};
    case SqlValueType::Blob:
      return "<blob>";
  }
  return "?";
}

void Exec(WriteSession& db, std::string_view sql) {
  auto prepared = Must(db.Prepare(Utf8View{sql}));
  ASSERT_TRUE(prepared.statement.has_value()) << sql;
  if (!prepared.statement.has_value()) {
    return;
  }
  WriteStatement& stmt = *prepared.statement;
  while (true) {
    const auto step = Must(stmt.Step());
    if (step == WriteStep::Done) {
      break;
    }
  }
}

std::vector<std::vector<std::string>> QueryRows(WriteSession& db, std::string_view sql) {
  auto prepared = Must(db.Prepare(Utf8View{sql}));
  EXPECT_TRUE(prepared.statement.has_value()) << sql;
  std::vector<std::vector<std::string>> rows;
  if (!prepared.statement.has_value()) {
    return rows;
  }
  while (true) {
    const auto step = Must(prepared.statement->Step());
    if (step == WriteStep::Done) {
      break;
    }
    std::vector<std::string> row;
    for (const SqlValue& v : prepared.statement->row()) {
      row.push_back(ValueToString(v));
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

std::string QueryOne(WriteSession& db, std::string_view sql) {
  const auto rows = QueryRows(db, sql);
  if (rows.empty() || rows[0].empty()) {
    return "<empty>";
  }
  return rows[0][0];
}

bool ExpectQueryError(WriteSession& db, std::string_view sql) {
  auto prepared = db.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return true;
  }
  if (!prepared->statement.has_value()) {
    return false;
  }
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      return true;
    }
    if (*step == WriteStep::Done) {
      return false;
    }
  }
}

TEST(Json1, ParseValidatePrettyAndJson5) {
  auto db = Must(WriteSession::Open(":memory:"));

  EXPECT_EQ(QueryOne(db, "SELECT json(' { \"a\" : 1 , \"b\" : [ 2 , 3 ] } ')"),
            R"({"a":1,"b":[2,3]})");
  EXPECT_EQ(QueryOne(db, "SELECT json(NULL)"), "NULL");
  EXPECT_EQ(QueryOne(db, "SELECT json(123)"), "123");
  EXPECT_EQ(QueryOne(db, "SELECT json('-0')"), "-0");
  EXPECT_EQ(QueryOne(db, "SELECT json('1.0')"), "1.0");
  EXPECT_EQ(QueryOne(db, "SELECT json('1e5')"), "1e5");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json('{bad}')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json(X'0102')"));

  // JSON5 extensions canonicalize to strict RFC 8259 JSON.
  EXPECT_EQ(
      QueryOne(
          db,
          "SELECT json('{a: 0x10, b: ''hi'', c: [1, 2,], d: +5, e: .5, f: 5., /*cmt*/ //line\n "
          "g: Infinity, h: -Infinity, i: NaN}')"),
      R"({"a":16,"b":"hi","c":[1,2],"d":5,"e":0.5,"f":5.0,"g":9e999,"h":-9e999,"i":null})");

  // Surrogate pair decoding and control char escaping.
  EXPECT_EQ(QueryOne(db, R"(SELECT json_extract('"\uD83D\uDE00"', '$'))"), "\xF0\x9F\x98\x80");
  EXPECT_EQ(QueryOne(db, "SELECT json_quote('a\"b\\c\nd\te')"), R"("a\"b\\c\nd\te")");

  // json_valid flags (1 = RFC 8259, 2 = JSON5, 3 = RFC 8259 | JSON5; outside 1..15 errors).
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_valid('{a:1}'), json_valid('{a:1}', 1), "
                      "json_valid('{a:1}', 2), json_valid('{a:1}', 3), "
                      "json_valid(NULL), json_valid(123), json_valid(X'7B7D')"),
            (std::vector<std::vector<std::string>>{{"0", "0", "1", "1", "NULL", "1", "1"}}));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_valid('{\"a\":1}', 0)"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_valid('{}', 17)"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_valid('{}', NULL)"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_valid(NULL, 0)"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_valid('{}', 'abc')"));

  // json_error_position
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_error_position('{\"a\":1}'), "
                      "json_error_position('{\"a\":}'), "
                      "json_error_position('{a:1}'), json_error_position(NULL)"),
            (std::vector<std::vector<std::string>>{{"0", "6", "0", "NULL"}}));

  // json_pretty
  EXPECT_EQ(QueryOne(db, R"(SELECT json_pretty('{"a":1,"b":[2,3],"c":{},"d":[]}'))"),
            "{\n    \"a\": 1,\n    \"b\": [\n        2,\n        3\n    ],\n    \"c\": {},\n    "
            "\"d\": []\n}");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_pretty('{"a":[1,2]}', '  '))"),
            "{\n  \"a\": [\n    1,\n    2\n  ]\n}");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_pretty('{"a":[1,2]}', NULL))"),
            "{\n    \"a\": [\n        1,\n        2\n    ]\n}");
  EXPECT_EQ(QueryOne(db, "SELECT json_pretty(NULL)"), "NULL");

  // Nesting depth limit (> 1000 rejected cleanly without stack overflow).
  std::string deep(1005U, '[');
  deep.append(1005U, ']');
  EXPECT_EQ(QueryOne(db, "SELECT json_valid('" + deep + "')"), "0");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json('" + deep + "')"));
}

TEST(Json1, BuildersSubtypesTypeAndLength) {
  auto db = Must(WriteSession::Open(":memory:"));

  // Builders & subtype 'J' nesting.
  EXPECT_EQ(QueryOne(db, "SELECT json_array()"), "[]");
  EXPECT_EQ(QueryOne(db, "SELECT json_array(1, 2.5, 'hi', NULL, json('[3,4]'))"),
            R"([1,2.5,"hi",null,[3,4]])");
  EXPECT_EQ(QueryOne(db, "SELECT json_array('[3,4]')"), R"(["[3,4]"])");
  EXPECT_EQ(QueryOne(db, "SELECT json_object()"), "{}");
  EXPECT_EQ(QueryOne(db, "SELECT json_object('a', 1, 'b', json_array(2, 3), 'c', NULL)"),
            R"({"a":1,"b":[2,3],"c":null})");
  EXPECT_EQ(QueryOne(db, "SELECT json_object('a', 1, 'a', 2)"), R"({"a":1,"a":2})");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_object('a')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_object(1, 'x')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_object(NULL, 'x')"));
  EXPECT_EQ(QueryOne(db, "SELECT json_array(X'01')"), "[true]");
  EXPECT_EQ(QueryOne(db, "SELECT json_quote(X'01')"), "true");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_array(X'DEADBEEF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_quote(X'DEADBEEF')"));

  // Subtype preserved through COALESCE / CASE.
  EXPECT_EQ(QueryOne(db, "SELECT json_array(COALESCE(NULL, json('{\"x\":1}')))"), R"([{"x":1}])");
  EXPECT_EQ(QueryOne(db, "SELECT json_quote(json('[1,2]'))"), "[1,2]");
  EXPECT_EQ(QueryOne(db, "SELECT json_quote(NULL)"), "null");
  EXPECT_EQ(QueryOne(db, "SELECT json_quote(1.0)"), "1.0");

  // json_type & json_array_length
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_type('null'), json_type('true'), json_type('false'), "
                      "json_type('1'), json_type('1.0'), json_type('\"s\"'), "
                      "json_type('[]'), json_type('{}')"),
            (std::vector<std::vector<std::string>>{
                {"null", "true", "false", "integer", "real", "text", "array", "object"}}));
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_type('{\"a\":1}', '$.missing'), "
                      "json_type('{\"a\":null}', '$.a'), json_type(NULL)"),
            (std::vector<std::vector<std::string>>{{"NULL", "null", "NULL"}}));
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_array_length('42'), json_array_length('{}'), "
                      "json_array_length('[1,2,3]'), "
                      "json_array_length('{\"a\":[7,8]}', '$.a'), "
                      "json_array_length('{\"a\":1}', '$.missing'), json_array_length(NULL)"),
            (std::vector<std::vector<std::string>>{{"0", "0", "3", "2", "NULL", "NULL"}}));
}

TEST(Json1, ExtractAndArrowOperators) {
  auto db = Must(WriteSession::Open(":memory:"));

  // json_extract single & multi-path & quoted keys.
  EXPECT_EQ(QueryRows(db, R"(SELECT json_extract('{"a":1,"b":"hi","c":true,"d":null}', '$.a'),
                                    json_extract('{"a":1,"b":"hi","c":true,"d":null}', '$.b'),
                                    json_extract('{"a":1,"b":"hi","c":true,"d":null}', '$.c'),
                                    json_extract('{"a":1,"b":"hi","c":true,"d":null}', '$.d'),
                                    json_extract('{"a":1}', '$.missing'))"),
            (std::vector<std::vector<std::string>>{{"1", "hi", "1", "NULL", "NULL"}}));
  EXPECT_EQ(QueryOne(db, R"(SELECT json_extract('{"a":1,"b":2}', '$.a', '$.missing', '$.b'))"),
            "[1,null,2]");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_extract('{"a.b":1,"c\"d":2}', '$."a.b"', '$."c\"d"'))"),
            "[1,2]");
  EXPECT_EQ(QueryOne(db, "SELECT json_extract('[10,20,30]', '$[#-1]')"), "30");
  EXPECT_EQ(QueryOne(db, "SELECT json_extract('{\"a\":1}', NULL)"), "NULL");
  EXPECT_EQ(QueryOne(db, "SELECT json_extract('{\"a\":1}', '$.a', NULL)"), "NULL");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_extract('{\"a\":1}', 'bad')"));

  // -> vs ->> operators, chaining, shorthand, and precedence.
  EXPECT_EQ(QueryRows(db, R"(SELECT '{"a":null}' -> 'a', '{"a":null}' ->> 'a',
                                    typeof('{"a":null}' -> 'a'), typeof('{"a":null}' ->> 'a'))"),
            (std::vector<std::vector<std::string>>{{"null", "NULL", "text", "null"}}));
  EXPECT_EQ(QueryRows(db, R"(SELECT '{"a":"hi"}' -> 'a', '{"a":"hi"}' ->> 'a',
                                    '{"a":true}' -> 'a', '{"a":true}' ->> 'a',
                                    typeof('{"a":true}' ->> 'a'))"),
            (std::vector<std::vector<std::string>>{{R"("hi")", "hi", "true", "1", "integer"}}));
  EXPECT_EQ(QueryRows(db, R"(SELECT '[10,20,30]' -> -1, '[10,20,30]' ->> -1,
                                    '[10,20,30]' -> 1.0, '{"1.5":99}' -> 1.5, '{"1":77}' -> 1)"),
            (std::vector<std::vector<std::string>>{{"30", "30", "NULL", "99", "NULL"}}));
  EXPECT_EQ(QueryRows(db, R"(SELECT '{"a.b":42}' -> 'a.b', '{"a":{"b":7}}' -> '$.a.b')"),
            (std::vector<std::vector<std::string>>{{"42", "7"}}));
  EXPECT_EQ(QueryOne(db, R"(SELECT '{"a":{"b":[10,20]}}' -> 'a' -> 'b' ->> 1)"), "20");
  EXPECT_EQ(QueryOne(db, R"(SELECT ('{"a":2}' ->> 'a') + 3)"), "5");
  EXPECT_EQ(QueryOne(db, R"(SELECT '{"a":2}' ->> 'a' + 3)"), "5");
  EXPECT_EQ(QueryOne(db, R"(SELECT '{"a":"x"}' ->> 'a' || 'y')"), "xy");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_array('{"a":[1,2]}' -> 'a'))"), "[[1,2]]");
  EXPECT_EQ(QueryOne(db, R"(SELECT "->"('{"k":5}', 'k'))"), "5");
  EXPECT_EQ(QueryOne(db, R"(SELECT "->>"('{"k":"v"}', 'k'))"), "v");
}

TEST(Json1, MutatorsAndMergePatch) {
  auto db = Must(WriteSession::Open(":memory:"));

  // json_set / json_insert / json_replace / json_array_insert
  EXPECT_EQ(QueryRows(db, R"(SELECT json_set('[1,2]', '$[#]', 3),
                                    json_set('[1,2,3]', '$[#-1]', 99),
                                    json_insert('[1,2]', '$[#]', 3),
                                    json_insert('[1,2]', '$[0]', 99),
                                    json_replace('[1,2]', '$[#]', 3),
                                    json_replace('[1,2]', '$[1]', 99))"),
            (std::vector<std::vector<std::string>>{
                {"[1,2,3]", "[1,2,99]", "[1,2,3]", "[1,2]", "[1,2]", "[1,99]"}}));
  EXPECT_EQ(QueryRows(db, R"(SELECT json_array_insert('[1,2,3]', '$[1]', 99),
                                    json_array_insert('[1,2,3]', '$[#]', 99),
                                    json_array_insert('[1,2,3]', '$[0]', 0))"),
            (std::vector<std::vector<std::string>>{{"[1,99,2,3]", "[1,2,3,99]", "[0,1,2,3]"}}));
  EXPECT_EQ(QueryRows(db, R"(SELECT json_set('{"a":1}', '$', 99),
                                    json_replace('{"a":1}', '$', 99),
                                    json_insert('{"a":1}', '$', 99),
                                    json_set('{"a":1}', NULL, 2))"),
            (std::vector<std::vector<std::string>>{{"99", "99", R"({"a":1})", R"({"a":1})"}}));
  EXPECT_EQ(QueryOne(db, R"(SELECT json_set('{}', '$."a.b"', json('[1,2]')))"), R"({"a.b":[1,2]})");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_set('{"a":1,"a":2}', '$.a', 9))"), R"({"a":9,"a":2})");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_set('{}', '$.a')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_set('{}', 'bad', 1)"));

  // json_remove
  EXPECT_EQ(
      QueryRows(db, R"(SELECT json_remove('[0,1,2,3]', '$[1]', '$[1]'),
                                    json_remove('[0,1,2,3]', '$[#-1]'),
                                    json_remove('{"a":1,"a":2}', '$.a'),
                                    json_remove('{"a":1}', '$'),
                                    json_remove('{"a":1}', NULL))"),
      (std::vector<std::vector<std::string>>{{"[0,3]", "[0,1,2]", R"({"a":2})", "NULL", "NULL"}}));

  // RFC 7396 json_patch
  EXPECT_EQ(QueryOne(db, R"(SELECT json_patch('{"a":1,"b":2,"c":{"x":1,"y":2}}',
                                              '{"b":null,"c":{"y":3,"z":4},"d":{"k":1,"gone":null}}'))"),
            R"({"a":1,"c":{"x":1,"y":3,"z":4},"d":{"k":1}})");
  EXPECT_EQ(QueryRows(db, R"(SELECT json_patch('{"a":1}', '[1,2]'),
                                    json_patch('[1,2]', '{"a":1,"b":null}'),
                                    json_patch(NULL, '{}'), json_patch('{}', NULL))"),
            (std::vector<std::vector<std::string>>{{"[1,2]", R"({"a":1})", "NULL", "NULL"}}));
}

TEST(Json1, AggregateAndWindowFunctions) {
  auto db = Must(WriteSession::Open(":memory:"));

  Exec(db, "CREATE TABLE items(grp TEXT, k ANY, v ANY)");
  Exec(db,
       "INSERT INTO items VALUES ('a', 'x', 1), ('a', 'y', NULL), ('a', 2, 'hi'), "
       "('a', NULL, 99), ('b', 'z', '[1,2]')");

  // Empty groups
  EXPECT_EQ(QueryOne(db, "SELECT json_group_array(v) FROM items WHERE 0"), "[]");
  EXPECT_EQ(QueryOne(db, "SELECT json_group_object(k, v) FROM items WHERE 0"), "{}");

  // GROUP BY + ORDER BY inside aggregate + FILTER + subtype nesting
  EXPECT_EQ(QueryRows(db,
                      "SELECT grp, json_group_array(v ORDER BY rowid) FROM items "
                      "GROUP BY grp ORDER BY grp"),
            (std::vector<std::vector<std::string>>{
                {"a", R"([1,null,"hi",99])"},
                {"b", R"(["[1,2]"])"},
            }));
  EXPECT_EQ(QueryOne(db, "SELECT json_group_array(json(v)) FROM items WHERE grp = 'b'"), "[[1,2]]");
  EXPECT_EQ(QueryOne(db,
                     "SELECT json_group_array(v) FILTER (WHERE v IS NOT NULL) "
                     "FROM items WHERE grp = 'a'"),
            R"([1,"hi",99])");
  EXPECT_EQ(QueryRows(db,
                      "SELECT grp, json_group_object(k, v ORDER BY rowid) FROM items "
                      "GROUP BY grp ORDER BY grp"),
            (std::vector<std::vector<std::string>>{
                {"a", R"({"x":1,"y":null,"2":"hi"})"},
                {"b", R"({"z":"[1,2]"})"},
            }));
  EXPECT_EQ(QueryOne(db,
                     "SELECT json_group_array(json_object('g', grp, 'v', v)) "
                     "FROM items WHERE grp = 'b'"),
            R"([{"g":"b","v":"[1,2]"}])");

  // Window function OVER (...)
  EXPECT_EQ(QueryRows(db,
                      "SELECT rowid, json_group_array(v) OVER (ORDER BY rowid) "
                      "FROM items WHERE grp = 'a' AND k IS NOT NULL ORDER BY rowid"),
            (std::vector<std::vector<std::string>>{
                {"1", "[1]"},
                {"2", "[1,null]"},
                {"3", R"([1,null,"hi"])"},
            }));
}

TEST(Json1, JsonEachAndJsonTreeTvfs) {
  auto db = Must(WriteSession::Open(":memory:"));

  // json_each over object, array, scalar, and path
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value, type, atom, parent, fullkey, path
                             FROM json_each('{"a":1,"b":[2,3]}'))"),
            (std::vector<std::vector<std::string>>{
                {"a", "1", "integer", "1", "NULL", "$.a", "$"},
                {"b", "[2,3]", "array", "NULL", "NULL", "$.b", "$"},
            }));
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value, type, fullkey, path FROM json_each('[10,20]'))"),
            (std::vector<std::vector<std::string>>{
                {"0", "10", "integer", "$[0]", "$"},
                {"1", "20", "integer", "$[1]", "$"},
            }));
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value, type, atom, fullkey, path FROM json_each('42'))"),
            (std::vector<std::vector<std::string>>{{"NULL", "42", "integer", "42", "$", "$"}}));
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value, type, fullkey, path
                             FROM json_each('{"a":[10,20]}', '$.a'))"),
            (std::vector<std::vector<std::string>>{
                {"0", "10", "integer", "$.a[0]", "$.a"},
                {"1", "20", "integer", "$.a[1]", "$.a"},
            }));
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value, fullkey, path
                             FROM json_each('{"a.b":1,"ok_1":2,"ok":3}'))"),
            (std::vector<std::vector<std::string>>{
                {"a.b", "1", R"($."a.b")", "$"},
                {"ok_1", "2", R"($."ok_1")", "$"},
                {"ok", "3", "$.ok", "$"},
            }));
  EXPECT_EQ(QueryRows(db, R"(SELECT * FROM json_each('{"a":1}', '$.missing'))").size(), 0U);
  EXPECT_EQ(QueryRows(db, "SELECT * FROM json_each(NULL)").size(), 0U);
  EXPECT_EQ(QueryRows(db, R"(SELECT * FROM json_each('{"a":1}', NULL))").size(), 0U);
  EXPECT_TRUE(ExpectQueryError(db, "SELECT * FROM json_each('{bad}')"));
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT * FROM json_each('{"a":1}', 'bad'))"));

  // json_tree over nested object & with root path + parent/id consistency
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value, type, atom, id, parent, fullkey, path
                             FROM json_tree('{"a":1,"b":[2,3]}'))"),
            (std::vector<std::vector<std::string>>{
                {"NULL", R"({"a":1,"b":[2,3]})", "object", "NULL", "0", "NULL", "$", "$"},
                {"a", "1", "integer", "1", "1", "0", "$.a", "$"},
                {"b", "[2,3]", "array", "NULL", "2", "0", "$.b", "$"},
                {"0", "2", "integer", "2", "3", "2", "$.b[0]", "$.b"},
                {"1", "3", "integer", "3", "4", "2", "$.b[1]", "$.b"},
            }));
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value, type, fullkey, path
                             FROM json_tree('{"a":[10,20]}', '$.a'))"),
            (std::vector<std::vector<std::string>>{
                {"a", "[10,20]", "array", "$.a", "$"},
                {"0", "10", "integer", "$.a[0]", "$.a"},
                {"1", "20", "integer", "$.a[1]", "$.a"},
            }));
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value, type, fullkey, path
                             FROM json_tree('[[10,20]]', '$[0]'))"),
            (std::vector<std::vector<std::string>>{
                {"0", "[10,20]", "array", "$[0]", "$"},
                {"0", "10", "integer", "$[0][0]", "$[0]"},
                {"1", "20", "integer", "$[0][1]", "$[0]"},
            }));

  // Correlated lateral join over table rows using json_each & json_tree!
  Exec(db, "CREATE TABLE docs(id INT, body TEXT)");
  Exec(db, R"(INSERT INTO docs VALUES (1, '{"tags":["sql","cpp"]}'), (2, '{"tags":["json"]}'))");
  EXPECT_EQ(QueryRows(db,
                      "SELECT d.id, e.value FROM docs d, json_each(d.body, '$.tags') e "
                      "ORDER BY d.id, e.key"),
            (std::vector<std::vector<std::string>>{{"1", "sql"}, {"1", "cpp"}, {"2", "json"}}));

  // WHERE pushdown onto hidden columns json / root
  EXPECT_EQ(QueryRows(db, R"(SELECT key, value FROM json_each
                             WHERE json = '{"x":10,"y":20}' ORDER BY key)"),
            (std::vector<std::vector<std::string>>{{"x", "10"}, {"y", "20"}}));
}

TEST(Json1, AdversarialReviewRegressions) {
  auto db = Must(WriteSession::Open(":memory:"));

  // C1: -> and ->> inside CHECK and GENERATED ALWAYS AS (STORED and VIRTUAL).
  Exec(db,
       "CREATE TABLE g(j TEXT CHECK((j ->> 'a') > 0), "
       "a INT GENERATED ALWAYS AS (j ->> 'a') STORED, "
       "b TEXT GENERATED ALWAYS AS (j -> 'b') VIRTUAL)");
  Exec(db, R"(INSERT INTO g(j) VALUES ('{"a":42,"b":[7]}'))");
  EXPECT_EQ(QueryRows(db, "SELECT a, b FROM g"),
            (std::vector<std::vector<std::string>>{{"42", "[7]"}}));
  EXPECT_TRUE(ExpectQueryError(db, R"(INSERT INTO g(j) VALUES ('{"a":-1}'))"));

  // C2: Intermediate auto-creation, index == size, $[#-0], json_array_insert errors, BLOB checks.
  EXPECT_EQ(QueryOne(db, R"(SELECT json_set('{"a":1}', '$.b.c', 2))"), R"({"a":1,"b":{"c":2}})");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_set('{"a":1}', '$.b[0].c', 2))"),
            R"({"a":1,"b":[{"c":2}]})");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_set('{"a":1}', '$.b[#].c', 2))"),
            R"({"a":1,"b":[{"c":2}]})");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_set('{"a":1}', '$.b[1].c', 2))"), R"({"a":1})");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_insert('{"a":1}', '$.b.c', 2))"), R"({"a":1,"b":{"c":2}})");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_replace('{"a":1}', '$.b.c', 2))"), R"({"a":1})");
  EXPECT_EQ(QueryOne(db, "SELECT json_set('[1,2]', '$[2]', 9)"), "[1,2,9]");
  EXPECT_EQ(QueryOne(db, "SELECT json_set('[1,2]', '$[#-0]', 9)"), "[1,2,9]");
  EXPECT_EQ(QueryOne(db, "SELECT json_insert('[]', '$[0]', 9)"), "[9]");
  EXPECT_EQ(QueryOne(db, "SELECT json_array_insert('[]', '$[0]', 9)"), "[9]");
  EXPECT_EQ(QueryOne(db, "SELECT json_array_insert('[1,2]', '$[2]', 9)"), "[1,2,9]");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_array_insert('{"a":1}', '$.b[0]', 2))"),
            R"({"a":1,"b":[2]})");
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT json_array_insert('{"a":1}', '$.b', 2))"));
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT json_insert('{"a":1}', '$.a', X'DEADBEEF'))"));
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT json_replace('{"a":1}', '$.b', X'DEADBEEF'))"));

  // C3: json_patch duplicate keys (FIFO merge, first-only delete) and NULL LHS short-circuit.
  EXPECT_EQ(QueryOne(db, R"(SELECT json_patch('{"a":1}', '{"a":{"x":1},"a":{"x":2}}'))"),
            R"({"a":{"x":2}})");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_patch('{"a":1}', '{"a":{"x":1},"a":{"x":null}}'))"),
            R"({"a":{}})");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_patch('{"a":1,"a":2,"a":3}', '{"a":null}'))"),
            R"({"a":2,"a":3})");
  EXPECT_EQ(QueryOne(db, "SELECT json_patch(NULL, '{bad}')"), "NULL");

  // C4: ->> and json_pretty return plain TEXT (no subtype 'J'); FROM subquery strips subtype 'J'.
  EXPECT_EQ(QueryOne(db, R"(SELECT json_array('{"a":[1,2]}' ->> 'a'))"), R"(["[1,2]"])");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_array(json_pretty('{}')))"), R"(["{}"])");
  EXPECT_EQ(QueryOne(db, "SELECT json_array(x) FROM (SELECT json('[1,2]') AS x)"), R"(["[1,2]"])");

  // C5 & C6: UTF-8 BLOB inputs, empty RHS -> '', '{bad}' -> NULL, BLOB paths, $.a"b, JSON5 path
  // esc.
  EXPECT_EQ(QueryOne(db, "SELECT json(X'7B7D')"), "{}");
  EXPECT_EQ(QueryOne(db, "SELECT json_error_position(X'7B7D')"), "0");
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT '{"":42}' -> '')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT '{bad}' -> NULL"));
  EXPECT_EQ(QueryOne(db, R"(SELECT '{"a":1}' -> X'61')"), "1");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_extract('{"a\"b":1}', '$.a"b'))"), "1");
  EXPECT_EQ(QueryOne(db, R"(SELECT json_extract('{"aAb":9}', '$."a\x41b"'))"), "9");

  // C7: Correlated join on json_each.root, default root='$', typeof(json)='text', numeric keys, raw
  // path.
  Exec(db, "CREATE TABLE paths(p TEXT)");
  Exec(db, "INSERT INTO paths VALUES ('$.a'), ('$.b')");
  EXPECT_EQ(QueryRows(db, R"(SELECT p.p, e.value FROM json_each e, paths p
                             WHERE e.json = '{"a":[10],"b":[20]}' AND e.root = p.p ORDER BY p.p)"),
            (std::vector<std::vector<std::string>>{{"$.a", "10"}, {"$.b", "20"}}));
  EXPECT_EQ(QueryRows(db, R"(SELECT root, typeof(json) FROM json_each(123))"),
            (std::vector<std::vector<std::string>>{{"$", "text"}}));
  EXPECT_EQ(QueryRows(db, R"(SELECT key, fullkey FROM json_each('{"123":1,"1a":2,"a1":3}'))"),
            (std::vector<std::vector<std::string>>{
                {"123", R"($."123")"}, {"1a", R"($."1a")"}, {"a1", "$.a1"}}));
  EXPECT_EQ(
      QueryRows(db, R"(SELECT value, fullkey, path, root FROM json_each('[[10,20]]', '$[#-1]'))"),
      (std::vector<std::vector<std::string>>{
          {"10", "$[#-1][0]", "$[#-1]", "$[#-1]"},
          {"20", "$[#-1][1]", "$[#-1]", "$[#-1]"},
      }));

  // C8: JSON5 & UTF-8 parser fixes.
  EXPECT_EQ(QueryOne(db, "SELECT json_error_position('{\"\xF0\x9F\x98\x80\":}')"), "6");
  EXPECT_EQ(QueryOne(db, "SELECT json_error_position('{\"\xF0\x9F\x98\x80\": }')"), "6");
  EXPECT_EQ(QueryOne(db, "SELECT json_error_position('{\"a\": }')"), "6");
  EXPECT_EQ(QueryOne(db, "SELECT json_error_position('{\"\xF0\x9F\x98\x80\":  x}')"), "8");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json('+NaN')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json('-NaN')"));
  EXPECT_EQ(QueryOne(db, "SELECT json('[infinity, -INFINITY, nan]')"), "[9e999,-9e999,null]");
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT json('"\a"'))"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json('{true: 1}')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json('{Infinity: 1}')"));
  EXPECT_EQ(QueryOne(db, "SELECT json('{a\xC2\xA0: 1}')"), R"({"a":1})");
  EXPECT_EQ(
      QueryRows(db,
                "SELECT json('0x8000000000000000'), json_type('0x8000000000000000'), "
                "json('-0x0'), json(1e999)"),
      (std::vector<std::vector<std::string>>{{"9223372036854775808", "integer", "-0", "9e999"}}));
  EXPECT_EQ(QueryOne(db, "SELECT json_valid(char(34, 9, 34), 2)"), "1");
  EXPECT_EQ(QueryOne(db, "SELECT json('1' || char(0) || 'garbage')"), "1");

  // C9 & H4: BLOB keys in json_group_object, 0/1-arg arities, sliding window frame.
  EXPECT_EQ(QueryOne(db, "SELECT json_group_object(X'61', 1)"), R"({"a":1})");
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_extract(), json_extract('{\"a\":1}'), json_set(), "
                      "json_insert(), json_replace(), json_remove(), json_array_insert()"),
            (std::vector<std::vector<std::string>>{
                {"NULL", "NULL", "NULL", "NULL", "NULL", "NULL", "NULL"}}));
  Exec(db, "CREATE TABLE win(x INT)");
  Exec(db, "INSERT INTO win VALUES (10), (20), (30)");
  EXPECT_EQ(QueryRows(db,
                      "SELECT x, json_group_array(x) OVER (ORDER BY x "
                      "ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM win ORDER BY x"),
            (std::vector<std::vector<std::string>>{
                {"10", "[10]"}, {"20", "[10,20]"}, {"30", "[20,30]"}}));
}

TEST(Json1, JsonbEncodingDecodingFunctionsAndInterop) {
  auto db = Must(WriteSession::Open(":memory:"));

  // Exact SQLite 3.54.0 byte-for-byte JSONB encoding for scalars, strings, arrays, and objects.
  EXPECT_EQ(QueryRows(db,
                      "SELECT hex(jsonb('null')), hex(jsonb('true')), hex(jsonb('false')), "
                      "hex(jsonb('0')), hex(jsonb('42')), hex(jsonb('-123')), "
                      "hex(jsonb('1.5')), hex(jsonb('\"\"')), hex(jsonb('\"hello\"')), "
                      "hex(jsonb('\"a\\nb\"')), hex(jsonb('[]')), hex(jsonb('[1,2]')), "
                      "hex(jsonb('{}')), hex(jsonb('{\"a\":1}'))"),
            (std::vector<std::vector<std::string>>{{
                "00",
                "01",
                "02",
                "1330",
                "233432",
                "432D313233",
                "35312E35",
                "07",
                "5768656C6C6F",
                "48615C6E62",
                "0B",
                "4B13311332",
                "0C",
                "4C17611331",
            }}));
  // Size header boundaries: 11B inline, 12B 1-byte header, 150B 1-byte header, 300B 2-byte header.
  EXPECT_EQ(QueryOne(db, "SELECT hex(jsonb('\"12345678901\"'))"), "B73132333435363738393031");
  EXPECT_EQ(QueryOne(db, "SELECT hex(jsonb('\"123456789012\"'))"), "C70C313233343536373839303132");
  EXPECT_EQ(QueryOne(db,
                     "SELECT substr(hex(jsonb('\"' || replace(hex(zeroblob(150)), '00', 'a') || "
                     "'\"')), 1, 6)"),
            "C79661");
  EXPECT_EQ(QueryOne(db,
                     "SELECT substr(hex(jsonb('\"' || replace(hex(zeroblob(300)), '00', 'a') || "
                     "'\"')), 1, 6)"),
            "D7012C");
  EXPECT_EQ(QueryOne(db, "SELECT hex(jsonb(X'7B7D'))"), "0C");
  EXPECT_EQ(QueryOne(db, "SELECT typeof(jsonb('1')), jsonb(NULL)"), "blob");
  EXPECT_EQ(QueryRows(db, "SELECT jsonb(NULL), hex(jsonb(123)), hex(jsonb(1.5))"),
            (std::vector<std::vector<std::string>>{{"NULL", "33313233", "35312E35"}}));

  // Decoding ALL 13 SQLite JSONB element types (including INT5, FLOAT5, TEXT5, TEXTRAW, non-minimal
  // sizes).
  EXPECT_EQ(QueryRows(db,
                      "SELECT json(X'4430783161'), json(X'542D30783161'), "
                      "json(X'262E35'), json(X'26312E'), "
                      "json(X'495C783431'), json(X'39612262'), "
                      "json(X'1A22'), json(X'C70161'), "
                      "json(X'D7000161'), json(X'E70000000161'), json(X'F7000000000000000161')"),
            (std::vector<std::vector<std::string>>{{
                "26",
                "-26",
                "0.5",
                "1.0",
                R"("A")",
                R"("a\"b")",
                R"("\"")",
                R"("a")",
                R"("a")",
                R"("a")",
                R"("a")",
            }}));

  // json_valid(X, 1..15) matrix: RFC8259 (1), JSON5 (2), JSONB superficial (4), JSONB strict (8).
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_valid(jsonb('{}')), json_valid(jsonb('{}'), 1), "
                      "json_valid(jsonb('{}'), 4), json_valid(jsonb('{}'), 8), "
                      "json_valid('{}', 4), json_valid('{}', 8), json_valid('{}', 5), "
                      "json_valid(jsonb('{}'), 5), json_valid(X'2BFFFF', 4), "
                      "json_valid(X'2BFFFF', 8), json_valid(X'1C00', 4), json_valid(X'1C00', 8), "
                      "json_valid(X'1722', 4), json_valid(X'1722', 8), "
                      "json_valid(X'1A22', 8), json_valid(X'1922', 8), "
                      "json_valid(X'1822', 8), json_valid(X'1531', 8), json_valid(X'33312E35', 8)"),
            (std::vector<std::vector<std::string>>{{
                "0", "0", "1", "1", "0", "0", "1", "1", "1", "0",
                "1", "0", "1", "0", "1", "1", "0", "0", "0",
            }}));
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_valid(X'0D', 4), json_valid(X'0000', 4), "
                      "json_valid(X'1041', 4), json_valid(X'', 4), json_valid(X'FF', 8)"),
            (std::vector<std::vector<std::string>>{{"0", "0", "0", "0", "0"}}));

  // json_error_position on valid and malformed JSONB.
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_error_position(jsonb('{\"a\":[1,2]}')), "
                      "json_error_position(X''), json_error_position(X'FF'), "
                      "json_error_position(X'2BFFFF'), json_error_position(X'4B1331FF'), "
                      "json_error_position(X'1722'), json_error_position(X'1C00')"),
            (std::vector<std::vector<std::string>>{{"0", "1", "1", "2", "1", "2", "2"}}));

  // All 12 jsonb_* functions.
  EXPECT_EQ(QueryOne(db, "SELECT hex(jsonb_array(1, 'hi', NULL))"), "6B133127686900");
  EXPECT_EQ(QueryOne(db, "SELECT hex(jsonb_object('k', 99))"), "5C176B233939");
  EXPECT_EQ(QueryOne(db, "SELECT json(jsonb_array(jsonb('[1,2]'), json('[3,4]'), 'a\"b'))"),
            R"([[1,2],[3,4],"a\"b"])");
  EXPECT_EQ(QueryOne(db, "SELECT json(jsonb_insert(jsonb('[1,2]'), '$[#]', 3))"), "[1,2,3]");
  EXPECT_EQ(QueryOne(db, "SELECT json(jsonb_array_insert(jsonb('[1,3]'), '$[1]', 2))"), "[1,2,3]");
  EXPECT_EQ(QueryOne(db, "SELECT json(jsonb_replace(jsonb('{\"a\":1}'), '$.a', 9))"), R"({"a":9})");
  EXPECT_EQ(QueryOne(db, "SELECT json(jsonb_set(jsonb('{\"a\":1}'), '$.b', jsonb('[1,2]')))"),
            R"({"a":1,"b":[1,2]})");
  EXPECT_EQ(QueryOne(db, "SELECT json(jsonb_remove(jsonb('[1,2,3]'), '$[1]'))"), "[1,3]");
  EXPECT_EQ(
      QueryOne(
          db,
          "SELECT json(jsonb_patch(jsonb('{\"a\":1,\"b\":2}'), jsonb('{\"b\":null,\"c\":3}')))"),
      R"({"a":1,"c":3})");
  EXPECT_EQ(QueryRows(db,
                      "SELECT typeof(jsonb_extract(jsonb('{\"a\":1,\"b\":[2,3]}'), '$.a')), "
                      "jsonb_extract(jsonb('{\"a\":1,\"b\":[2,3]}'), '$.a'), "
                      "typeof(jsonb_extract(jsonb('{\"a\":1,\"b\":[2,3]}'), '$.b')), "
                      "hex(jsonb_extract(jsonb('{\"a\":1,\"b\":[2,3]}'), '$.b')), "
                      "typeof(jsonb_extract(jsonb('{\"a\":1,\"b\":2}'), '$.a', '$.b')), "
                      "json(jsonb_extract(jsonb('{\"a\":1,\"b\":2}'), '$.a', '$.b')), "
                      "jsonb_extract(jsonb('{\"a\":1}'), NULL), "
                      "jsonb_extract(jsonb('{\"a\":1}'), '$.a', NULL)"),
            (std::vector<std::vector<std::string>>{{
                "integer",
                "1",
                "blob",
                "4B13321333",
                "blob",
                "[1,2]",
                "NULL",
                "NULL",
            }}));

  // jsonb_group_array / jsonb_group_object (global, empty, GROUP BY, window + sliding frame).
  EXPECT_EQ(QueryOne(db, "SELECT hex(jsonb_group_array(x)) FROM (SELECT 1 AS x WHERE 0)"), "0B");
  EXPECT_EQ(QueryOne(db, "SELECT hex(jsonb_group_object('a', 1)) FROM (SELECT 1 WHERE 0)"), "0C");
  Exec(db, "CREATE TABLE jb_agg(grp TEXT, k TEXT, v INT)");
  Exec(db,
       "INSERT INTO jb_agg VALUES ('g1', 'a', 1), ('g1', 'b', 2), ('g1', NULL, 9), ('g2', 'c', 3)");
  EXPECT_EQ(QueryRows(db,
                      "SELECT grp, typeof(jsonb_group_array(v)), json(jsonb_group_array(v)), "
                      "json(jsonb_group_object(k, v)) FROM jb_agg GROUP BY grp ORDER BY grp"),
            (std::vector<std::vector<std::string>>{
                {"g1", "blob", "[1,2,9]", R"({"a":1,"b":2})"},
                {"g2", "blob", "[3]", R"({"c":3})"},
            }));
  EXPECT_EQ(QueryRows(db,
                      "SELECT v, json(jsonb_group_array(v) OVER (ORDER BY v "
                      "ROWS BETWEEN 1 PRECEDING AND CURRENT ROW)) "
                      "FROM jb_agg WHERE grp='g1' ORDER BY v"),
            (std::vector<std::vector<std::string>>{
                {"1", "[1]"},
                {"2", "[1,2]"},
                {"9", "[2,9]"},
            }));
  EXPECT_EQ(QueryOne(db, "SELECT json_array(json_group_array(1) OVER ())"), "[[1]]");

  // Table-stored JSONB (no subtype) round-trips seamlessly through all JSON/JSONB functions & TVFs.
  Exec(db, "CREATE TABLE jb_store(id INT, doc BLOB)");
  Exec(db, "INSERT INTO jb_store VALUES (1, jsonb('{\"a\":[10,20],\"b\":\"hi\"}'))");
  EXPECT_EQ(QueryRows(db,
                      "SELECT json(doc), json_type(doc, '$.a'), json_array_length(doc, '$.a'), "
                      "doc -> '$.b', doc ->> '$.b', json_array(doc), json_quote(doc), "
                      "json(jsonb_array(doc)), json_set('{}', '$.x', doc), "
                      "json(jsonb_set(jsonb('{}'), '$.x', doc)) FROM jb_store"),
            (std::vector<std::vector<std::string>>{{
                R"({"a":[10,20],"b":"hi"})",
                "array",
                "2",
                R"("hi")",
                "hi",
                R"([{"a":[10,20],"b":"hi"}])",
                R"({"a":[10,20],"b":"hi"})",
                R"([{"a":[10,20],"b":"hi"}])",
                R"({"x":{"a":[10,20],"b":"hi"}})",
                R"({"x":{"a":[10,20],"b":"hi"}})",
            }}));
  EXPECT_EQ(QueryRows(db,
                      "SELECT key, typeof(value), value, type, typeof(json) "
                      "FROM json_each((SELECT doc FROM jb_store))"),
            (std::vector<std::vector<std::string>>{
                {"a", "text", "[10,20]", "array", "blob"},
                {"b", "text", "hi", "text", "blob"},
            }));
  EXPECT_EQ(QueryRows(db, "SELECT fullkey, type, value FROM json_tree(jsonb('{\"a\":[1]}'))"),
            (std::vector<std::vector<std::string>>{
                {"$", "object", R"({"a":[1]})"},
                {"$.a", "array", "[1]"},
                {"$.a[0]", "integer", "1"},
            }));

  // Malformed & non-JSONB BLOB error boundaries.
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json(X'DEADBEEF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT jsonb(X'DEADBEEF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_array(X'DEADBEEF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT jsonb_array(X'DEADBEEF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_quote(X'DEADBEEF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_array(X'2BFFFF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT jsonb_array(X'2BFFFF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT jsonb_object(1, 2)"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT jsonb_object('a')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT * FROM json_each(X'DEADBEEF')"));

  // Round 1 Audit Regressions:
  // P0-1: Text JSON stored as BLOB starting with '[', '{', or '0'..'9' disambiguates cleanly.
  EXPECT_EQ(QueryRows(db,
                      "SELECT json(CAST('[1,23]' AS BLOB)), json(CAST('{\"a\":12}' AS BLOB)), "
                      "json(CAST('31.5' AS BLOB)), hex(jsonb(CAST('[1,23]' AS BLOB))), "
                      "hex(jsonb(CAST('{\"a\":12}' AS BLOB))), "
                      "json_valid(CAST('[1,23]' AS BLOB), 1), "
                      "json_valid(CAST('[1,23]' AS BLOB), 4), "
                      "json_error_position(CAST('[1,23]' AS BLOB))"),
            (std::vector<std::vector<std::string>>{{
                "[1,23]",
                R"({"a":12})",
                "31.5",
                "5B1331233233",
                "5C1761233132",
                "1",
                "0",
                "0",
            }}));
  EXPECT_EQ(QueryRows(db, "SELECT key, value FROM json_each(CAST('[1,23]' AS BLOB))"),
            (std::vector<std::vector<std::string>>{{"0", "1"}, {"1", "23"}}));

  // P0-2: json_valid bitmask OR semantics when both flag 4 and flag 8 are set (flags 12..15).
  EXPECT_EQ(QueryRows(db, "SELECT json_valid(X'2BFFFF', 12), json_valid(X'2BFFFF', 15)"),
            (std::vector<std::vector<std::string>>{{"1", "1"}}));

  // P0-3: Multi-byte zero-payload headers for NULL/TRUE/FALSE accepted by flag 4, rejected by 8.
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_valid(X'C000', 4), json_valid(X'C000', 8), "
                      "json_error_position(X'C000'), json_valid(X'C100', 8), "
                      "json_valid(X'C200', 8), json_valid(X'D00000', 8), "
                      "json_valid(X'E000000000', 8), json_valid(X'F00000000000000000', 8)"),
            (std::vector<std::vector<std::string>>{{"1", "0", "1", "0", "0", "0", "0", "0"}}));

  // P0-4: Exact JSONB depth limit (1000 nested empty arrays valid, 1001 invalid;
  // 999 arrays around scalar valid, 1000 arrays around scalar invalid).
  const auto build_nested_jsonb_hex = [](std::size_t depth, std::string_view inner_hex) {
    std::string cur{inner_hex};
    for (std::size_t i = 0U; i < depth; ++i) {
      const std::size_t payload_bytes = cur.size() / 2U;
      char hdr[16]{};
      int hdr_len = 0;
      if (payload_bytes <= 11U) {
        hdr_len = std::snprintf(hdr, sizeof(hdr), "%02X",
                                static_cast<unsigned int>((payload_bytes << 4U) | 0x0BU));
      } else if (payload_bytes <= 0xFFU) {
        hdr_len =
            std::snprintf(hdr, sizeof(hdr), "CB%02X", static_cast<unsigned int>(payload_bytes));
      } else {
        hdr_len =
            std::snprintf(hdr, sizeof(hdr), "DB%04X", static_cast<unsigned int>(payload_bytes));
      }
      cur = std::string{hdr, static_cast<std::size_t>(hdr_len)} + cur;
    }
    return cur;
  };
  EXPECT_EQ(QueryOne(db, "SELECT json_valid(X'" + build_nested_jsonb_hex(999U, "0B") + "', 8)"),
            "1");
  EXPECT_EQ(QueryOne(db, "SELECT json_valid(X'" + build_nested_jsonb_hex(1000U, "0B") + "', 8)"),
            "0");
  EXPECT_EQ(QueryOne(db, "SELECT json_valid(X'" + build_nested_jsonb_hex(999U, "1331") + "', 8)"),
            "1");
  EXPECT_EQ(QueryOne(db, "SELECT json_valid(X'" + build_nested_jsonb_hex(1000U, "1331") + "', 8)"),
            "0");

  // P0-5 & R2-P0-2: kJsonbFloat5 leading-zero floats decode AND re-encode validly as kJsonbFloat5.
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_valid(X'4630312E35', 8), json(X'4630312E35'), "
                      "json_valid(X'562D30312E35', 8), json(X'562D30312E35'), "
                      "hex(jsonb_set(jsonb('{\"a\":1}'), '$.a', X'4630312E35')), "
                      "json_valid(jsonb_set(jsonb('{\"a\":1}'), '$.a', X'4630312E35'), 8), "
                      "json(jsonb_set(jsonb('{\"a\":1}'), '$.a', X'4630312E35')), "
                      "json(jsonb_set(jsonb('{\"a\":1}'), '$.a', X'562D30312E35'))"),
            (std::vector<std::vector<std::string>>{{
                "1",
                "01.5",
                "1",
                "-01.5",
                "7C17614630312E35",
                "1",
                R"({"a":01.5})",
                R"({"a":-01.5})",
            }}));

  // P0-6: Built-in navigation and min/max window functions strip subtypes, while
  // json_group_array() and passthrough columns preserve them.
  EXPECT_EQ(QueryRows(db,
                      "SELECT json_array(first_value(json('[1]')) OVER ()), "
                      "json_array(last_value(json('[1]')) OVER ()), "
                      "json_array(nth_value(json('[1]'), 1) OVER ()), "
                      "json_array(lag(json('[1]'), 0) OVER ()), "
                      "json_array(lag(1, 1, json('[1]')) OVER ()), "
                      "json_array(lead(json('[1]'), 0) OVER ()), "
                      "json_array(min(json('[1]')) OVER ()), "
                      "json_array(max(json('[1]')) OVER ()), "
                      "json_array(json_group_array(json('[1]')) OVER ()), "
                      "json_array(json('[1]')), row_number() OVER ()"),
            (std::vector<std::vector<std::string>>{{
                R"(["[1]"])",
                R"(["[1]"])",
                R"(["[1]"])",
                R"(["[1]"])",
                R"(["[1]"])",
                R"(["[1]"])",
                R"(["[1]"])",
                R"(["[1]"])",
                "[[[1]]]",
                "[[1]]",
                "1",
            }}));
}

TEST(Json1, JsonExtractZeroDomFastPathAndValidation) {
  auto db = Must(WriteSession::Open(":memory:"));

  // RFC-8259 scalar extraction covering int64 boundaries, real, bool, null, string, nested paths.
  EXPECT_EQ(QueryRows(db,
                      R"(SELECT
                     json_extract('{"a":9223372036854775807,"b":-9223372036854775808,"c":1.25}', '$.a'),
                     typeof(json_extract('{"a":9223372036854775807}', '$.a')),
                     json_extract('{"a":9223372036854775807,"b":-9223372036854775808}', '$.b'),
                     json_extract('{"x":{"y":[10,20,{"z":"hello"}]}}', '$.x.y[2].z'),
                     json_extract('{"t":true,"f":false,"n":null,"e":""}', '$.t'),
                     json_extract('{"t":true,"f":false,"n":null,"e":""}', '$.f'),
                     json_extract('{"t":true,"f":false,"n":null,"e":""}', '$.n'),
                     json_extract('{"t":true,"f":false,"n":null,"e":""}', '$.e'),
                     json_extract('{"t":true}', '$.missing'),
                     json_extract('{"dup":1,"dup":2}', '$.dup'))"),
            (std::vector<std::vector<std::string>>{{
                "9223372036854775807",
                "integer",
                "-9223372036854775808",
                "hello",
                "1",
                "0",
                "NULL",
                "",
                "NULL",
                "1",
            }}));

  // Arrow ->> operator uses fast path for plain scalar extraction and preserves text types.
  EXPECT_EQ(
      QueryRows(db,
                R"(SELECT '{"k":42}' ->> '$.k', typeof('{"k":42}' ->> '$.k'),
                                '{"k":"abc"}' ->> '$.k', typeof('{"k":"abc"}' ->> '$.k'),
                                '{"k":1.5}' ->> '$.k', typeof('{"k":1.5}' ->> '$.k'))"),
      (std::vector<std::vector<std::string>>{{"42", "integer", "abc", "text", "1.5", "real"}}));

  // Trailing syntax errors AFTER the matched key MUST still error (full-document validation!).
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT json_extract('{"a":1, BAD}', '$.a'))"));
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT json_extract('{"a":1} trailing', '$.a'))"));
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT json_extract('{"a":1,"b":"\u123"}', '$.a'))"));
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT json_extract('{"a":1,"b":"unclosed', '$.a'))"));
  EXPECT_EQ(QueryOne(db, "SELECT json_extract('{\"a\":1,\"b\":\"\x01\"}', '$.a')"), "1");
  EXPECT_TRUE(ExpectQueryError(db, R"(SELECT '{"a":1, BAD}' ->> '$.a')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT '{bad}' ->> NULL"));

  // JSON5, escapes, large integer overflow, and complex values fall back cleanly to full parser.
  EXPECT_EQ(QueryRows(db,
                      R"(SELECT
                     json_extract('{a: 1, b: 0x10, /*comment*/ c: "hi",}', '$.b'),
                     json_extract('{"a\u0062": 77}', '$.ab'),
                     json_extract('{"s": "line1\n\"line2\""}', '$.s'),
                     typeof(json_extract('{"big": 99999999999999999999}', '$.big')),
                     json_extract('{"arr": [1, 2, 3]}', '$.arr'))"),
            (std::vector<std::vector<std::string>>{{
                "16",
                "77",
                "line1\n\"line2\"",
                "real",
                "[1,2,3]",
            }}));

  // Duplicate intermediate object keys must commit to the first key (no backtracking, SQLite 3.54).
  EXPECT_EQ(QueryRows(db,
                      R"(SELECT
                           json_extract('{"a":{"x":1},"a":{"y":2}}', '$.a.y'),
                           json_extract('{"a":1,"a":{"y":2}}', '$.a.y'),
                           json_extract('{"a":{"y":2},"a":{"y":9}}', '$.a.y'))"),
            (std::vector<std::vector<std::string>>{{"NULL", "NULL", "2"}}));

  // Deep nesting (> 64 fast-scanner cap) safely falls back to the heap-iterative parser.
  std::string deep_json;
  for (int i = 0; i < 200; ++i) {
    deep_json.append("[");
  }
  deep_json.append("42");
  for (int i = 0; i < 200; ++i) {
    deep_json.append("]");
  }
  EXPECT_EQ(QueryOne(db, "SELECT json_extract('{\"top\":7,\"deep\":" + deep_json + "}', '$.top')"),
            "7");
}

TEST(Json1, JsonbZeroDomFastPathAndErrorBoundaries) {
  auto db = Must(WriteSession::Open(":memory:"));

  // All scalar kinds, nested objects/arrays, arrow shorthands, json_type, and jsonb_extract.
  Exec(db, "CREATE TABLE jb_fast(id INTEGER PRIMARY KEY, doc BLOB NOT NULL)");
  Exec(db,
       R"SQL(
         INSERT INTO jb_fast VALUES
           (1, jsonb('{"a":42,"b":-9223372036854775808,"c":1.25,"t":true,"f":false,"n":null,"s":"hello","empty":"","nested":{"arr":[10,20,{"k":"v"}]}}')),
           (2, jsonb('[100,"two",true]')),
           (3, jsonb('{"dup":1,"dup":2}'))
       )SQL");
  EXPECT_EQ(QueryRows(db,
                      R"SQL(SELECT
                        json_extract(doc, '$.a'),
                        json_extract(doc, '$.b'),
                        json_extract(doc, '$.c'),
                        json_extract(doc, '$.t'),
                        json_extract(doc, '$.f'),
                        json_extract(doc, '$.n'),
                        json_extract(doc, '$.s'),
                        json_extract(doc, '$.empty'),
                        json_extract(doc, '$.nested.arr[2].k'),
                        json_extract(doc, '$.missing'),
                        doc ->> 'a',
                        doc ->> '$.nested.arr[1]',
                        doc -> 's',
                        doc -> 'n',
                        json_array(doc -> 't'),
                        jsonb_extract(doc, '$.nested.arr[0]'),
                        json_type(doc, '$.a'),
                        json_type(doc, '$.c'),
                        json_type(doc, '$.t'),
                        json_type(doc, '$.f'),
                        json_type(doc, '$.n'),
                        json_type(doc, '$.s')
                      FROM jb_fast WHERE id = 1)SQL"),
            (std::vector<std::vector<std::string>>{{
                "42",         "-9223372036854775808",
                "1.25",       "1",
                "0",          "NULL",
                "hello",      "",
                "v",          "NULL",
                "42",         "20",
                R"("hello")", "null",
                "[true]",     "10",
                "integer",    "real",
                "true",       "false",
                "null",       "text",
            }}));
  // Integer arrow shorthand on JSONB array + duplicate key first-match semantics.
  EXPECT_EQ(QueryRows(db, "SELECT doc ->> 0, doc ->> 1, doc -> 2 FROM jb_fast WHERE id = 2"),
            (std::vector<std::vector<std::string>>{{"100", "two", "true"}}));
  EXPECT_EQ(QueryOne(db, "SELECT json_extract(doc, '$.dup') FROM jb_fast WHERE id = 3"), "1");

  // SQLite 3.54.1 O(path) malformed JSONB boundary parity:
  // - mismatched container type returns NULL without touching unvisited siblings;
  // - valid key preceding corrupt sibling returns value;
  // - walking into corrupt sibling or non-minimal zero-payload header reports error.
  EXPECT_EQ(QueryOne(db, "SELECT json_extract(X'2BFFFF', '$.a')"), "NULL");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_extract(X'2BFFFF', '$[0]')"));
  EXPECT_EQ(QueryOne(db, "SELECT json_extract(X'7C176113312BFFFF', '$.a')"), "1");
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_extract(X'7C176113312BFFFF', '$.b')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_extract(X'C000', '$')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT json_type(X'2BFFFF')"));
  EXPECT_TRUE(ExpectQueryError(db, "SELECT X'DEADBEEF' -> NULL"));

  // Fallback paths: escaped JSONB strings, leading-zero ints, overflow ints, text JSON in BLOB.
  EXPECT_EQ(QueryRows(db,
                      R"SQL(SELECT
                        json_extract(jsonb('{"k":"line1\n\"line2\""}'), '$.k'),
                        json_extract(X'6C176133303037', '$.a'),
                        typeof(json_extract(jsonb('{"big":99999999999999999999}'), '$.big')),
                        json_extract(CAST('{"a":12}' AS BLOB), '$.a')
                      )SQL"),
            (std::vector<std::vector<std::string>>{{"line1\n\"line2\"", "7", "real", "12"}}));
}

}  // namespace
}  // namespace modern_sqlite
