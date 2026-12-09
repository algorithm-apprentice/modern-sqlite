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
  sqlite3_result_subtype(ctx, 77U);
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

static int c_trace_noop(unsigned mask, void* ctx, void* p, void* x) {
  (void)mask;
  (void)p;
  (void)x;
  if (ctx != NULL) {
    *(int*)ctx += 1;
  }
  return 0;
}

static int c_progress_noop(void* ctx) {
  if (ctx != NULL) {
    *(int*)ctx += 1;
  }
  return 0;
}

static int c_auth_allow(void* ctx, int action, const char* a, const char* b, const char* c,
                        const char* d) {
  (void)action;
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  if (ctx != NULL) {
    *(int*)ctx += 1;
  }
  return SQLITE_OK;
}

static void c_win_step(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  sqlite3_int64* acc = (sqlite3_int64*)sqlite3_aggregate_context(ctx, (int)sizeof(sqlite3_int64));
  if (acc != NULL && argc == 1) {
    *acc += sqlite3_value_int64(argv[0]);
  }
}

static void c_win_inverse(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  sqlite3_int64* acc = (sqlite3_int64*)sqlite3_aggregate_context(ctx, (int)sizeof(sqlite3_int64));
  if (acc != NULL && argc == 1) {
    *acc -= sqlite3_value_int64(argv[0]);
  }
}

static void c_win_value(sqlite3_context* ctx) {
  const sqlite3_int64* acc = (const sqlite3_int64*)sqlite3_aggregate_context(ctx, 0);
  sqlite3_result_int64(ctx, acc != NULL ? *acc : 0);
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

  /* Verify generate_series TVF, value subtype exports, and C11 virtual table struct definitions. */
  {
    sqlite3_stmt* sub_st = NULL;
    rc = sqlite3_prepare_v2(db, "SELECT c_double(21)", -1, &sub_st, NULL);
    if (check_rc(rc, SQLITE_OK, "prepare double_val subtype") ||
        check_rc(sqlite3_step(sub_st), SQLITE_ROW, "step double_val subtype") ||
        sqlite3_column_int(sub_st, 0) != 42 ||
        sqlite3_value_subtype(sqlite3_column_value(sub_st, 0)) != 77U) {
      fprintf(stderr, "C11 value subtype smoke mismatch\n");
      sqlite3_finalize(sub_st);
      sqlite3_close(db);
      return 1;
    }
    sqlite3_finalize(sub_st);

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

  /* Verify Stage B2 ecosystem C APIs across static and shared library boundaries in pure C11. */
  {
    int trace_hits = 0;
    int prog_hits = 0;
    int auth_hits = 0;
    sqlite3* bck_db = NULL;
    sqlite3_backup* bck = NULL;
    sqlite3_blob* blob = NULL;
    sqlite3_int64 ser_sz = 0;
    unsigned char* ser_buf = NULL;
    char blob_buf[6] = {0};
    char* ext_err = NULL;

    if (check_rc(sqlite3_trace_v2(db, SQLITE_TRACE_STMT, c_trace_noop, &trace_hits), SQLITE_OK,
                 "sqlite3_trace_v2") ||
        check_rc(sqlite3_set_authorizer(db, c_auth_allow, &auth_hits), SQLITE_OK,
                 "sqlite3_set_authorizer") ||
        check_rc(sqlite3_create_window_function(db, "c_wsum", 1, SQLITE_UTF8, NULL, c_win_step,
                                                c_win_value, c_win_value, c_win_inverse, NULL),
                 SQLITE_OK, "sqlite3_create_window_function")) {
      sqlite3_close(db);
      return 1;
    }
    sqlite3_progress_handler(db, 1, c_progress_noop, &prog_hits);
    if (sqlite3_limit(db, SQLITE_LIMIT_LENGTH, -1) <= 0 || sqlite3_sleep(0) != 0) {
      fprintf(stderr, "C11 limit/sleep failure\n");
      sqlite3_close(db);
      return 1;
    }
    if (check_rc(sqlite3_exec(db,
                              "CREATE TABLE b(id INTEGER PRIMARY KEY, d BLOB);"
                              "INSERT INTO b(id, d) VALUES (1, X'4142434445');"
                              "SELECT c_wsum(id) OVER (ORDER BY id ROWS BETWEEN 1 PRECEDING AND "
                              "CURRENT ROW) FROM b;",
                              NULL, NULL, NULL),
                 SQLITE_OK, "C11 window/trace/auth exec") ||
        trace_hits <= 0 || prog_hits <= 0 || auth_hits <= 0) {
      fprintf(stderr, "C11 hooks did not fire\n");
      sqlite3_close(db);
      return 1;
    }
    sqlite3_progress_handler(db, 0, NULL, NULL);
    sqlite3_set_authorizer(db, NULL, NULL);
    sqlite3_trace_v2(db, 0, NULL, NULL);

    if (check_rc(sqlite3_blob_open(db, "main", "b", "d", 1, 1, &blob), SQLITE_OK,
                 "sqlite3_blob_open") ||
        sqlite3_blob_bytes(blob) != 5 ||
        check_rc(sqlite3_blob_write(blob, "Z", 1, 2), SQLITE_OK, "sqlite3_blob_write") ||
        check_rc(sqlite3_blob_read(blob, blob_buf, 5, 0), SQLITE_OK, "sqlite3_blob_read") ||
        memcmp(blob_buf, "ABZDE", 5) != 0 ||
        check_rc(sqlite3_blob_close(blob), SQLITE_OK, "sqlite3_blob_close")) {
      fprintf(stderr, "C11 incremental blob failure\n");
      sqlite3_close(db);
      return 1;
    }

    ser_buf = sqlite3_serialize(db, "main", &ser_sz, 0);
    if (ser_buf == NULL || ser_sz < 4096 ||
        check_rc(sqlite3_open(":memory:", &bck_db), SQLITE_OK, "open backup target") ||
        check_rc(sqlite3_deserialize(bck_db, "main", ser_buf, ser_sz, ser_sz,
                                     SQLITE_DESERIALIZE_FREEONCLOSE),
                 SQLITE_OK, "sqlite3_deserialize")) {
      fprintf(stderr, "C11 serialize/deserialize failure\n");
      sqlite3_close(bck_db);
      sqlite3_close(db);
      return 1;
    }

    bck = sqlite3_backup_init(bck_db, "main", db, "main");
    if (bck == NULL || check_rc(sqlite3_backup_step(bck, -1), SQLITE_DONE, "sqlite3_backup_step") ||
        sqlite3_backup_remaining(bck) != 0 || sqlite3_backup_pagecount(bck) <= 0 ||
        check_rc(sqlite3_backup_finish(bck), SQLITE_OK, "sqlite3_backup_finish")) {
      fprintf(stderr, "C11 online backup failure\n");
      sqlite3_close(bck_db);
      sqlite3_close(db);
      return 1;
    }
    sqlite3_close(bck_db);

    if (check_rc(sqlite3_enable_load_extension(db, 0), SQLITE_OK, "enable_load_extension") ||
        check_rc(sqlite3_load_extension(db, "missing", NULL, &ext_err), SQLITE_ERROR,
                 "load_extension denied")) {
      sqlite3_free(ext_err);
      sqlite3_close(db);
      return 1;
    }
    sqlite3_free(ext_err);
  }

  /* Verify Stage F driver metadata, status, URI, error offset, file_control, and VFS C APIs in
   * pure C11 (both static and shared library boundaries). */
  {
    sqlite3_stmt* mst = NULL;
    const char* dt = NULL;
    const char* cs = NULL;
    int nn = 0;
    int pk = 0;
    int ai = 0;
    sqlite3_int64 s_cur = 0;
    sqlite3_int64 s_hi = 0;
    int db_cur = 0;
    int db_hi = 0;
    sqlite3_vfs* dflt_vfs = NULL;
    char* vfs_name = NULL;
    unsigned char rnd[8] = {0};

    if (!sqlite3_compileoption_used("ENABLE_COLUMN_METADATA") || sqlite3_db_name(db, 0) == NULL ||
        strcmp(sqlite3_db_name(db, 0), "main") != 0 || sqlite3_db_name(db, 1) == NULL ||
        strcmp(sqlite3_db_name(db, 1), "temp") != 0 ||
        check_rc(
            sqlite3_table_column_metadata(db, "main", "items", "name", &dt, &cs, &nn, &pk, &ai),
            SQLITE_OK, "sqlite3_table_column_metadata") ||
        dt == NULL || strcmp(dt, "TEXT") != 0 || cs == NULL || strcmp(cs, "C_REV") != 0 ||
        check_rc(sqlite3_status64(SQLITE_STATUS_MEMORY_USED, &s_cur, &s_hi, 0), SQLITE_OK,
                 "sqlite3_status64") ||
        check_rc(sqlite3_db_status(db, SQLITE_DBSTATUS_SCHEMA_USED, &db_cur, &db_hi, 0), SQLITE_OK,
                 "sqlite3_db_status") ||
        check_rc(sqlite3_prepare_v2(db, "SELECT id, name FROM items", -1, &mst, NULL), SQLITE_OK,
                 "prepare metadata smoke") ||
        sqlite3_column_database_name(mst, 0) == NULL ||
        strcmp(sqlite3_column_database_name(mst, 0), "main") != 0 ||
        sqlite3_column_table_name(mst, 0) == NULL ||
        strcmp(sqlite3_column_table_name(mst, 0), "items") != 0 ||
        sqlite3_column_origin_name(mst, 0) == NULL ||
        strcmp(sqlite3_column_origin_name(mst, 0), "id") != 0 ||
        sqlite3_normalized_sql(mst) == NULL ||
        sqlite3_stmt_status(mst, SQLITE_STMTSTATUS_MEMUSED, 0) <= 0 ||
        sqlite3_error_offset(db) != -1 || sqlite3_system_errno(db) != 0) {
      fprintf(stderr, "C11 driver metadata/status smoke failure\n");
      sqlite3_finalize(mst);
      sqlite3_close(db);
      return 1;
    }
    sqlite3_finalize(mst);

    dflt_vfs = sqlite3_vfs_find(NULL);
    sqlite3_randomness((int)sizeof(rnd), rnd);
    if (dflt_vfs == NULL ||
        check_rc(sqlite3_file_control(db, "main", SQLITE_FCNTL_VFSNAME, &vfs_name), SQLITE_OK,
                 "sqlite3_file_control VFSNAME") ||
        vfs_name == NULL ||
        check_rc(sqlite3_db_cacheflush(db), SQLITE_OK, "sqlite3_db_cacheflush") ||
        check_rc(sqlite3_db_release_memory(db), SQLITE_OK, "sqlite3_db_release_memory") ||
        sqlite3_soft_heap_limit64(-1) < 0 || sqlite3_hard_heap_limit64(-1) < 0 ||
        sqlite3_filename_database(sqlite3_db_filename(db, "main")) == NULL) {
      fprintf(stderr, "C11 VFS/file_control/heap_limit smoke failure\n");
      sqlite3_free(vfs_name);
      sqlite3_close(db);
      return 1;
    }
    sqlite3_free(vfs_name);

    /* Verify EXPLAIN, EXPLAIN QUERY PLAN, and pragma_* TVFs in pure C11. */
    {
      sqlite3_stmt* est = NULL;
      if (check_rc(sqlite3_prepare_v2(db, "EXPLAIN QUERY PLAN SELECT * FROM items", -1, &est, NULL),
                   SQLITE_OK, "prepare EXPLAIN QUERY PLAN") ||
          sqlite3_stmt_isexplain(est) != 2 || sqlite3_stmt_readonly(est) != 1 ||
          sqlite3_column_count(est) != 4 || sqlite3_column_name(est, 3) == NULL ||
          strcmp(sqlite3_column_name(est, 3), "detail") != 0 ||
          sqlite3_column_origin_name(est, 0) != NULL ||
          check_rc(sqlite3_step(est), SQLITE_ROW, "step EXPLAIN QUERY PLAN")) {
        fprintf(stderr, "C11 EXPLAIN QUERY PLAN smoke failure\n");
        sqlite3_finalize(est);
        sqlite3_close(db);
        return 1;
      }
      sqlite3_finalize(est);

      est = NULL;
      if (check_rc(sqlite3_prepare_v2(db, "SELECT name FROM pragma_table_info('items') WHERE pk=1",
                                      -1, &est, NULL),
                   SQLITE_OK, "prepare pragma_table_info TVF") ||
          check_rc(sqlite3_step(est), SQLITE_ROW, "step pragma_table_info TVF") ||
          sqlite3_column_text(est, 0) == NULL ||
          strcmp((const char*)sqlite3_column_text(est, 0), "id") != 0) {
        fprintf(stderr, "C11 pragma_* TVF smoke failure\n");
        sqlite3_finalize(est);
        sqlite3_close(db);
        return 1;
      }
      sqlite3_finalize(est);

      /* Verify math, concat_ws, unhex, sqlite_version, and ENABLE_MATH_FUNCTIONS in C11. */
      est = NULL;
      if (!sqlite3_compileoption_used("ENABLE_MATH_FUNCTIONS") ||
          check_rc(sqlite3_prepare_v2(
                       db,
                       "SELECT sqrt(16), concat_ws('-', 'a', NULL, 'b'), hex(unhex('4849')), "
                       "sqlite_version()",
                       -1, &est, NULL),
                   SQLITE_OK, "prepare math/string scalars") ||
          check_rc(sqlite3_step(est), SQLITE_ROW, "step math/string scalars") ||
          sqlite3_column_double(est, 0) != 4.0 || sqlite3_column_text(est, 1) == NULL ||
          strcmp((const char*)sqlite3_column_text(est, 1), "a-b") != 0 ||
          sqlite3_column_text(est, 2) == NULL ||
          strcmp((const char*)sqlite3_column_text(est, 2), "4849") != 0 ||
          sqlite3_column_text(est, 3) == NULL ||
          strcmp((const char*)sqlite3_column_text(est, 3), "3.54.0") != 0) {
        fprintf(stderr, "C11 math/string scalar smoke failure\n");
        sqlite3_finalize(est);
        sqlite3_close(db);
        return 1;
      }
      sqlite3_finalize(est);
    }
  }

  rc = sqlite3_close_v2(db);
  if (check_rc(rc, SQLITE_OK, "sqlite3_close_v2")) {
    return 1;
  }

  return 0;
}
