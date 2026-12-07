#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlite3.h"

static void c_double_val(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 1 || sqlite3_value_type(argv[0]) == SQLITE_NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  sqlite3_result_int64(ctx, sqlite3_value_int64(argv[0]) * 2);
}

static int c_rev_collation(void* arg, int len1, const void* s1, int len2, const void* s2) {
  int min_len = len1 < len2 ? len1 : len2;
  int cmp = min_len > 0 ? memcmp(s1, s2, (size_t)min_len) : 0;
  (void)arg;
  if (cmp == 0) {
    cmp = len1 - len2;
  }
  return -cmp;
}

static int check_rc(int rc, int expected, const char* what) {
  if (rc != expected) {
    fprintf(stderr, "C11 smoke failure at %s: got %d expected %d\n", what, rc, expected);
    return 1;
  }
  return 0;
}

int main(void) {
  sqlite3* db = NULL;
  sqlite3_stmt* stmt = NULL;
  const char* tail = NULL;
  char* errmsg = NULL;
  int rc = 0;

  if (sqlite3_libversion_number() != SQLITE_VERSION_NUMBER) {
    fprintf(stderr, "unexpected version number\n");
    return 1;
  }
  if (!sqlite3_complete("SELECT 1;") || sqlite3_complete("SELECT 1")) {
    fprintf(stderr, "unexpected sqlite3_complete result\n");
    return 1;
  }

  rc = sqlite3_open(":memory:", &db);
  if (check_rc(rc, SQLITE_OK, "sqlite3_open(:memory:)")) {
    return 1;
  }
  {
    sqlite3_mutex* mtx = sqlite3_db_mutex(db);
    if (mtx == NULL) {
      fprintf(stderr, "expected non-null db mutex in default serialized mode\n");
      sqlite3_close(db);
      return 1;
    }
    sqlite3_mutex_enter(mtx);
    if (!sqlite3_mutex_held(mtx) || sqlite3_mutex_notheld(mtx)) {
      fprintf(stderr, "unexpected mutex held state\n");
      sqlite3_mutex_leave(mtx);
      sqlite3_close(db);
      return 1;
    }
    sqlite3_mutex_leave(mtx);
  }

  rc = sqlite3_create_function_v2(db, "c_double", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                                  c_double_val, NULL, NULL, NULL);
  if (check_rc(rc, SQLITE_OK, "sqlite3_create_function_v2")) {
    sqlite3_close(db);
    return 1;
  }

  rc = sqlite3_create_collation_v2(db, "C_REV", SQLITE_UTF8, NULL, c_rev_collation, NULL);
  if (check_rc(rc, SQLITE_OK, "sqlite3_create_collation_v2")) {
    sqlite3_close(db);
    return 1;
  }

  rc = sqlite3_exec(db,
                    "CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT COLLATE C_REV, n INT);"
                    "INSERT INTO items(name, n) VALUES ('alpha', 10), ('gamma', 20), ('beta', 30);",
                    NULL, NULL, &errmsg);
  if (check_rc(rc, SQLITE_OK, "sqlite3_exec setup")) {
    sqlite3_free(errmsg);
    sqlite3_close(db);
    return 1;
  }
  if (sqlite3_changes(db) != 3 || sqlite3_total_changes(db) != 3 ||
      sqlite3_last_insert_rowid(db) != 3) {
    fprintf(stderr, "unexpected changes/rowid counters\n");
    sqlite3_close(db);
    return 1;
  }

  rc = sqlite3_prepare_v2(
      db, "SELECT name, c_double(n + ?1) FROM items ORDER BY name COLLATE C_REV; SELECT 99;", -1,
      &stmt, &tail);
  if (check_rc(rc, SQLITE_OK, "sqlite3_prepare_v2") || stmt == NULL || tail == NULL ||
      strstr(tail, "SELECT 99") == NULL) {
    fprintf(stderr, "prepare/tail failure\n");
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return 1;
  }

  rc = sqlite3_bind_int(stmt, 1, 5);
  if (check_rc(rc, SQLITE_OK, "sqlite3_bind_int")) {
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return 1;
  }
  {
    sqlite3_stmt* tstmt = NULL;
    char transient_buf[8] = "hi_c11";
    rc = sqlite3_prepare_v2(db, "SELECT ?1", -1, &tstmt, NULL);
    if (check_rc(rc, SQLITE_OK, "prepare SQLITE_TRANSIENT") ||
        check_rc(sqlite3_bind_text(tstmt, 1, transient_buf, -1, SQLITE_TRANSIENT), SQLITE_OK,
                 "bind SQLITE_TRANSIENT")) {
      sqlite3_finalize(tstmt);
      sqlite3_finalize(stmt);
      sqlite3_close(db);
      return 1;
    }
    transient_buf[0] = 'X';
    if (check_rc(sqlite3_step(tstmt), SQLITE_ROW, "step SQLITE_TRANSIENT") ||
        strcmp((const char*)sqlite3_column_text(tstmt, 0), "hi_c11") != 0) {
      fprintf(stderr, "SQLITE_TRANSIENT copy mismatch\n");
      sqlite3_finalize(tstmt);
      sqlite3_finalize(stmt);
      sqlite3_close(db);
      return 1;
    }
    sqlite3_finalize(tstmt);
  }

  const char* expected_names[3] = {"gamma", "beta", "alpha"};
  const sqlite3_int64 expected_vals[3] = {50, 70, 30};
  int row = 0;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const unsigned char* name = sqlite3_column_text(stmt, 0);
    sqlite3_int64 val = sqlite3_column_int64(stmt, 1);
    if (row >= 3 || name == NULL || strcmp((const char*)name, expected_names[row]) != 0 ||
        val != expected_vals[row]) {
      fprintf(stderr, "row %d mismatch\n", row);
      sqlite3_finalize(stmt);
      sqlite3_close(db);
      return 1;
    }
    ++row;
  }
  if (check_rc(rc, SQLITE_DONE, "sqlite3_step done") || row != 3) {
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return 1;
  }

  rc = sqlite3_finalize(stmt);
  if (check_rc(rc, SQLITE_OK, "sqlite3_finalize")) {
    sqlite3_close(db);
    return 1;
  }

  /* Verify generate_series TVF and C11 virtual table struct definitions compile & run. */
  {
    sqlite3_stmt* gs = NULL;
    sqlite3_module dummy_mod;
    memset(&dummy_mod, 0, sizeof(dummy_mod));
    (void)dummy_mod.iVersion;
    rc = sqlite3_prepare_v2(db, "SELECT SUM(value) FROM generate_series(1, 10)", -1, &gs, NULL);
    if (check_rc(rc, SQLITE_OK, "prepare generate_series") ||
        check_rc(sqlite3_step(gs), SQLITE_ROW, "step generate_series") ||
        sqlite3_column_int(gs, 0) != 55) {
      fprintf(stderr, "generate_series C11 smoke mismatch\n");
      sqlite3_finalize(gs);
      sqlite3_close(db);
      return 1;
    }
    sqlite3_finalize(gs);
  }

  /* Verify everyday metadata & transaction C APIs in pure C11. */
  {
    int fk_out = -1;
    if (sqlite3_txn_state(db, "main") != SQLITE_TXN_NONE || sqlite3_db_readonly(db, "temp") != 0 ||
        !sqlite3_compileoption_used("ENABLE_FTS5") || sqlite3_keyword_count() <= 0 ||
        !sqlite3_keyword_check("SELECT", 6) ||
        check_rc(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, 1, &fk_out), SQLITE_OK,
                 "sqlite3_db_config") ||
        fk_out != 1) {
      fprintf(stderr, "C11 metadata/txn/db_config smoke failure\n");
      sqlite3_close(db);
      return 1;
    }
    sqlite3_set_last_insert_rowid(db, 777);
    if (sqlite3_last_insert_rowid(db) != 777) {
      fprintf(stderr, "C11 set_last_insert_rowid failure\n");
      sqlite3_close(db);
      return 1;
    }
  }

  rc = sqlite3_close_v2(db);
  if (check_rc(rc, SQLITE_OK, "sqlite3_close_v2")) {
    return 1;
  }

  return 0;
}
