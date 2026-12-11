#include <sqlite3.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  sqlite3* db = NULL;
  if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) !=
      SQLITE_OK) {
    fprintf(stderr, "sqlite3_open_v2 failed\n");
    if (db != NULL) {
      sqlite3_close(db);
    }
    return 1;
  }

  if (sqlite3_exec(db,
                   "CREATE TABLE kv(k INTEGER PRIMARY KEY, v TEXT);"
                   "INSERT INTO kv VALUES (1, 'modern'), (2, 'sqlite');",
                   NULL, NULL, NULL) != SQLITE_OK) {
    fprintf(stderr, "sqlite3_exec failed: %s\n", sqlite3_errmsg(db));
    sqlite3_close(db);
    return 1;
  }

  sqlite3_stmt* stmt = NULL;
  if (sqlite3_prepare_v2(db, "SELECT k, v FROM kv WHERE k >= ?1 ORDER BY k;", -1, &stmt, NULL) !=
      SQLITE_OK) {
    fprintf(stderr, "sqlite3_prepare_v2 failed: %s\n", sqlite3_errmsg(db));
    sqlite3_close(db);
    return 1;
  }

  if (sqlite3_bind_int64(stmt, 1, 1) != SQLITE_OK) {
    fprintf(stderr, "sqlite3_bind_int64 failed\n");
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return 1;
  }

  int rows = 0;
  int rc = SQLITE_OK;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const sqlite3_int64 key = sqlite3_column_int64(stmt, 0);
    const unsigned char* val = sqlite3_column_text(stmt, 1);
    if (key <= 0 || val == NULL || strlen((const char*)val) == 0U) {
      fprintf(stderr, "unexpected column values\n");
      sqlite3_finalize(stmt);
      sqlite3_close(db);
      return 1;
    }
    ++rows;
  }
  if (rc != SQLITE_DONE || rows != 2) {
    fprintf(stderr, "unexpected row count %d (rc=%d)\n", rows, rc);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return 1;
  }

  const int finalize_rc = sqlite3_finalize(stmt);
  const int close_rc = sqlite3_close(db);
  if (finalize_rc != SQLITE_OK || close_rc != SQLITE_OK) {
    fprintf(stderr, "cleanup failed (finalize=%d, close=%d)\n", finalize_rc, close_rc);
    return 1;
  }

  printf("c11_embedded_quickstart: ok (%s)\n", sqlite3_libversion());
  return 0;
}
