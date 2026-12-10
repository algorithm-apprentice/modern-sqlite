#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "modern_sqlite/api/sqlite3ext.h"

SQLITE_EXTENSION_INIT1

#if defined(_WIN32)
#define SAMPLE_EXT_EXPORT __declspec(dllexport)
#else
#define SAMPLE_EXT_EXPORT __attribute__((visibility("default")))
#endif

static void ext_add_func(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 2) {
    sqlite3_result_error(ctx, "ext_add expects 2 arguments", -1);
    return;
  }
  if (sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  const sqlite3_int64 a = sqlite3_value_int64(argv[0]);
  const sqlite3_int64 b = sqlite3_value_int64(argv[1]);
  sqlite3_result_int64(ctx, a + b);
}

static void ext_concat_str_func(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 3) {
    sqlite3_result_error(ctx, "ext_concat_str expects 3 arguments", -1);
    return;
  }
  sqlite3_str* s = sqlite3_str_new(sqlite3_context_db_handle(ctx));
  const char* a = (const char*)sqlite3_value_text(argv[0]);
  const char* b = (const char*)sqlite3_value_text(argv[1]);
  const char* sep = (const char*)sqlite3_value_text(argv[2]);
  if (a != NULL) {
    sqlite3_str_appendall(s, a);
  }
  if (sep != NULL && sep[0] != '\0') {
    sqlite3_str_appendchar(s, 2, sep[0]);
  }
  sqlite3_str_appendf(s, "%s[%d]", b != NULL ? b : "", sqlite3_str_length(s));
  sqlite3_result_str(ctx, s, SQLITE_FINISH);
}

typedef struct SampleBox {
  sqlite3_int64 value;
} SampleBox;

static void destroy_sample_box(void* p) { sqlite3_free(p); }

static void ext_make_box_func(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 1) {
    sqlite3_result_error(ctx, "ext_make_box expects 1 argument", -1);
    return;
  }
  SampleBox* box = (SampleBox*)sqlite3_malloc((int)sizeof(SampleBox));
  if (box == NULL) {
    sqlite3_result_error_nomem(ctx);
    return;
  }
  box->value = sqlite3_value_int64(argv[0]);
  sqlite3_result_pointer(ctx, box, "sample_box_v1", destroy_sample_box);
}

static void ext_read_box_func(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 1) {
    sqlite3_result_error(ctx, "ext_read_box expects 1 argument", -1);
    return;
  }
  SampleBox* box = (SampleBox*)sqlite3_value_pointer(argv[0], "sample_box_v1");
  if (box == NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  sqlite3_result_int64(ctx, box->value);
}

static void ext_read_wrong_box_func(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc != 1) {
    sqlite3_result_error(ctx, "ext_read_wrong_box expects 1 argument", -1);
    return;
  }
  SampleBox* box = (SampleBox*)sqlite3_value_pointer(argv[0], "other_box_type");
  if (box == NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  sqlite3_result_int64(ctx, box->value);
}

static void ext_clientdata_func(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  (void)argc;
  (void)argv;
  sqlite3* db = sqlite3_context_db_handle(ctx);
  const char* val = (const char*)sqlite3_get_clientdata(db, "sample_ext_tag");
  if (val == NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  sqlite3_result_text(ctx, val, -1, SQLITE_TRANSIENT);
}

/* Shadow-table backed virtual table `ext_kv` exercising cached prepared statements,
   re-entrant CREATE/DROP TABLE, LIMIT pushdown, sqlite3_vtab_collation, and sqlite3_vtab_config. */
typedef struct ExtKvVtab {
  sqlite3_vtab base;
  sqlite3* db;
  char* shadow_name;
  sqlite3_stmt* insert_stmt;
  sqlite3_stmt* delete_stmt;
} ExtKvVtab;

typedef struct ExtKvCursor {
  sqlite3_vtab_cursor base;
  sqlite3_stmt* scan_stmt;
  int eof;
} ExtKvCursor;

static int ext_kv_init_common(sqlite3* db, int is_create, int argc, const char* const* argv,
                              sqlite3_vtab** ppVtab, char** pzErr) {
  (void)argc;
  int rc = sqlite3_declare_vtab(db, "CREATE TABLE x(k TEXT, v INT)");
  if (rc != SQLITE_OK) {
    return rc;
  }
  rc = sqlite3_vtab_config(db, SQLITE_VTAB_CONSTRAINT_SUPPORT, 1);
  if (rc != SQLITE_OK) {
    return rc;
  }

  ExtKvVtab* vtab = (ExtKvVtab*)sqlite3_malloc((int)sizeof(ExtKvVtab));
  if (vtab == NULL) {
    return SQLITE_NOMEM;
  }
  memset(vtab, 0, sizeof(ExtKvVtab));
  vtab->db = db;
  vtab->shadow_name = sqlite3_mprintf("%s_store", argv[2]);
  if (vtab->shadow_name == NULL) {
    sqlite3_free(vtab);
    return SQLITE_NOMEM;
  }

  if (is_create) {
    char* create_sql =
        sqlite3_mprintf("CREATE TABLE IF NOT EXISTS \"%w\"(id INTEGER PRIMARY KEY, k TEXT, v INT)",
                        vtab->shadow_name);
    if (create_sql == NULL) {
      sqlite3_free(vtab->shadow_name);
      sqlite3_free(vtab);
      return SQLITE_NOMEM;
    }
    rc = sqlite3_exec(db, create_sql, NULL, NULL, pzErr);
    sqlite3_free(create_sql);
    if (rc != SQLITE_OK) {
      sqlite3_free(vtab->shadow_name);
      sqlite3_free(vtab);
      return rc;
    }
  }

  char* ins_sql = sqlite3_mprintf("INSERT OR REPLACE INTO \"%w\"(id, k, v) VALUES (?, ?, ?)",
                                  vtab->shadow_name);
  char* del_sql = sqlite3_mprintf("DELETE FROM \"%w\" WHERE id = ?", vtab->shadow_name);
  if (ins_sql == NULL || del_sql == NULL) {
    sqlite3_free(ins_sql);
    sqlite3_free(del_sql);
    sqlite3_free(vtab->shadow_name);
    sqlite3_free(vtab);
    return SQLITE_NOMEM;
  }
  rc = sqlite3_prepare_v2(db, ins_sql, -1, &vtab->insert_stmt, NULL);
  if (rc == SQLITE_OK) {
    rc = sqlite3_prepare_v2(db, del_sql, -1, &vtab->delete_stmt, NULL);
  }
  sqlite3_free(ins_sql);
  sqlite3_free(del_sql);
  if (rc != SQLITE_OK) {
    if (vtab->insert_stmt != NULL) {
      sqlite3_finalize(vtab->insert_stmt);
    }
    if (vtab->delete_stmt != NULL) {
      sqlite3_finalize(vtab->delete_stmt);
    }
    sqlite3_free(vtab->shadow_name);
    sqlite3_free(vtab);
    return rc;
  }

  *ppVtab = &vtab->base;
  return SQLITE_OK;
}

static int ext_kv_create(sqlite3* db, void* pAux, int argc, const char* const* argv,
                         sqlite3_vtab** ppVtab, char** pzErr) {
  (void)pAux;
  return ext_kv_init_common(db, 1, argc, argv, ppVtab, pzErr);
}

static int ext_kv_connect(sqlite3* db, void* pAux, int argc, const char* const* argv,
                          sqlite3_vtab** ppVtab, char** pzErr) {
  (void)pAux;
  return ext_kv_init_common(db, 0, argc, argv, ppVtab, pzErr);
}

static int ext_kv_disconnect(sqlite3_vtab* pVtab) {
  ExtKvVtab* vtab = (ExtKvVtab*)pVtab;
  if (vtab->insert_stmt != NULL) {
    sqlite3_finalize(vtab->insert_stmt);
    vtab->insert_stmt = NULL;
  }
  if (vtab->delete_stmt != NULL) {
    sqlite3_finalize(vtab->delete_stmt);
    vtab->delete_stmt = NULL;
  }
  sqlite3_free(vtab->shadow_name);
  sqlite3_free(vtab);
  return SQLITE_OK;
}

static int ext_kv_destroy(sqlite3_vtab* pVtab) {
  ExtKvVtab* vtab = (ExtKvVtab*)pVtab;
  sqlite3* db = vtab->db;
  char* drop_sql = sqlite3_mprintf("DROP TABLE IF EXISTS \"%w\"", vtab->shadow_name);
  int rc = ext_kv_disconnect(pVtab);
  if (drop_sql != NULL) {
    int drop_rc = sqlite3_exec(db, drop_sql, NULL, NULL, NULL);
    sqlite3_free(drop_sql);
    if (rc == SQLITE_OK) {
      rc = drop_rc;
    }
  }
  return rc;
}

static int ext_kv_best_index(sqlite3_vtab* pVtab, sqlite3_index_info* pIdxInfo) {
  (void)pVtab;
  int limit_idx = -1;
  for (int i = 0; i < pIdxInfo->nConstraint; ++i) {
    if (!pIdxInfo->aConstraint[i].usable) {
      continue;
    }
    const char* coll = sqlite3_vtab_collation(pIdxInfo, i);
    (void)coll;
    if (pIdxInfo->nOrderBy == 0 && pIdxInfo->aConstraint[i].op == SQLITE_INDEX_CONSTRAINT_LIMIT &&
        limit_idx < 0) {
      limit_idx = i;
    }
  }
  if (limit_idx >= 0) {
    pIdxInfo->idxNum = 1;
    pIdxInfo->aConstraintUsage[limit_idx].argvIndex = 1;
    pIdxInfo->aConstraintUsage[limit_idx].omit = 0;
  } else {
    pIdxInfo->idxNum = 0;
  }
  pIdxInfo->estimatedCost = 10.0;
  pIdxInfo->estimatedRows = 10;
  return SQLITE_OK;
}

static int ext_kv_open(sqlite3_vtab* pVtab, sqlite3_vtab_cursor** ppCursor) {
  (void)pVtab;
  ExtKvCursor* cur = (ExtKvCursor*)sqlite3_malloc((int)sizeof(ExtKvCursor));
  if (cur == NULL) {
    return SQLITE_NOMEM;
  }
  memset(cur, 0, sizeof(ExtKvCursor));
  cur->eof = 1;
  *ppCursor = &cur->base;
  return SQLITE_OK;
}

static int ext_kv_close(sqlite3_vtab_cursor* pCur) {
  ExtKvCursor* cur = (ExtKvCursor*)pCur;
  if (cur->scan_stmt != NULL) {
    sqlite3_finalize(cur->scan_stmt);
    cur->scan_stmt = NULL;
  }
  sqlite3_free(cur);
  return SQLITE_OK;
}

static int ext_kv_filter(sqlite3_vtab_cursor* pCur, int idxNum, const char* idxStr, int argc,
                         sqlite3_value** argv) {
  (void)idxStr;
  ExtKvCursor* cur = (ExtKvCursor*)pCur;
  ExtKvVtab* vtab = (ExtKvVtab*)pCur->pVtab;
  if (cur->scan_stmt != NULL) {
    sqlite3_finalize(cur->scan_stmt);
    cur->scan_stmt = NULL;
  }
  char* sql = NULL;
  if (idxNum == 1 && argc >= 1) {
    sql = sqlite3_mprintf("SELECT id, k, v FROM \"%w\" ORDER BY id LIMIT ?", vtab->shadow_name);
  } else {
    sql = sqlite3_mprintf("SELECT id, k, v FROM \"%w\" ORDER BY id", vtab->shadow_name);
  }
  if (sql == NULL) {
    return SQLITE_NOMEM;
  }
  int rc = sqlite3_prepare_v2(vtab->db, sql, -1, &cur->scan_stmt, NULL);
  sqlite3_free(sql);
  if (rc != SQLITE_OK) {
    return rc;
  }
  if (idxNum == 1 && argc >= 1) {
    rc = sqlite3_bind_int64(cur->scan_stmt, 1, sqlite3_value_int64(argv[0]));
    if (rc != SQLITE_OK) {
      return rc;
    }
  }
  rc = sqlite3_step(cur->scan_stmt);
  if (rc == SQLITE_ROW) {
    cur->eof = 0;
    return SQLITE_OK;
  }
  if (rc == SQLITE_DONE) {
    cur->eof = 1;
    return SQLITE_OK;
  }
  cur->eof = 1;
  return rc;
}

static int ext_kv_next(sqlite3_vtab_cursor* pCur) {
  ExtKvCursor* cur = (ExtKvCursor*)pCur;
  if (cur->scan_stmt == NULL) {
    cur->eof = 1;
    return SQLITE_OK;
  }
  const int rc = sqlite3_step(cur->scan_stmt);
  if (rc == SQLITE_ROW) {
    cur->eof = 0;
    return SQLITE_OK;
  }
  cur->eof = 1;
  return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

static int ext_kv_eof(sqlite3_vtab_cursor* pCur) { return ((ExtKvCursor*)pCur)->eof; }

static int ext_kv_column(sqlite3_vtab_cursor* pCur, sqlite3_context* ctx, int col) {
  ExtKvCursor* cur = (ExtKvCursor*)pCur;
  if (sqlite3_vtab_nochange(ctx)) {
    return SQLITE_OK;
  }
  if (cur->scan_stmt == NULL) {
    sqlite3_result_null(ctx);
    return SQLITE_OK;
  }
  sqlite3_result_value(ctx, sqlite3_column_value(cur->scan_stmt, col + 1));
  return SQLITE_OK;
}

static int ext_kv_rowid(sqlite3_vtab_cursor* pCur, sqlite3_int64* pRowid) {
  ExtKvCursor* cur = (ExtKvCursor*)pCur;
  *pRowid = cur->scan_stmt != NULL ? sqlite3_column_int64(cur->scan_stmt, 0) : 0;
  return SQLITE_OK;
}

static int ext_kv_update(sqlite3_vtab* pVtab, int argc, sqlite3_value** argv,
                         sqlite3_int64* pRowid) {
  ExtKvVtab* vtab = (ExtKvVtab*)pVtab;
  if (argc == 1) {
    sqlite3_reset(vtab->delete_stmt);
    sqlite3_clear_bindings(vtab->delete_stmt);
    sqlite3_bind_int64(vtab->delete_stmt, 1, sqlite3_value_int64(argv[0]));
    const int rc = sqlite3_step(vtab->delete_stmt);
    sqlite3_reset(vtab->delete_stmt);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
  }
  sqlite3_reset(vtab->insert_stmt);
  sqlite3_clear_bindings(vtab->insert_stmt);
  if (sqlite3_value_type(argv[1]) == SQLITE_NULL) {
    sqlite3_bind_null(vtab->insert_stmt, 1);
  } else {
    sqlite3_bind_int64(vtab->insert_stmt, 1, sqlite3_value_int64(argv[1]));
  }
  sqlite3_bind_value(vtab->insert_stmt, 2, argv[2]);
  sqlite3_bind_value(vtab->insert_stmt, 3, argv[3]);
  const int rc = sqlite3_step(vtab->insert_stmt);
  sqlite3_reset(vtab->insert_stmt);
  if (rc != SQLITE_DONE) {
    return rc;
  }
  if (pRowid != NULL) {
    *pRowid = sqlite3_last_insert_rowid(vtab->db);
  }
  return SQLITE_OK;
}

static sqlite3_module ext_kv_module = {
    0,
    ext_kv_create,
    ext_kv_connect,
    ext_kv_best_index,
    ext_kv_disconnect,
    ext_kv_destroy,
    ext_kv_open,
    ext_kv_close,
    ext_kv_filter,
    ext_kv_next,
    ext_kv_eof,
    ext_kv_column,
    ext_kv_rowid,
    ext_kv_update,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

SAMPLE_EXT_EXPORT int sqlite3_sampleloadableext_init(sqlite3* db, char** pzErrMsg,
                                                     const sqlite3_api_routines* pApi) {
  (void)pzErrMsg;
  SQLITE_EXTENSION_INIT2(pApi);
  int rc = sqlite3_create_function_v2(db, "ext_add", 2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                                      ext_add_func, NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }
  rc = sqlite3_create_function_v2(db, "ext_concat_str", 3, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                                  ext_concat_str_func, NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }
  rc = sqlite3_create_function_v2(db, "ext_make_box", 1, SQLITE_UTF8, NULL, ext_make_box_func, NULL,
                                  NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }
  rc = sqlite3_create_function_v2(db, "ext_read_box", 1, SQLITE_UTF8, NULL, ext_read_box_func, NULL,
                                  NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }
  rc = sqlite3_create_function_v2(db, "ext_read_wrong_box", 1, SQLITE_UTF8, NULL,
                                  ext_read_wrong_box_func, NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }
  rc = sqlite3_create_function_v2(db, "ext_clientdata_echo", 0, SQLITE_UTF8, NULL,
                                  ext_clientdata_func, NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }
  return sqlite3_create_module_v2(db, "ext_kv", &ext_kv_module, NULL, NULL);
}

static void ext_perm_tag_func(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  (void)argc;
  (void)argv;
  sqlite3_result_text(ctx, "loaded-permanently", -1, SQLITE_STATIC);
}

SAMPLE_EXT_EXPORT int sample_perm_init(sqlite3* db, char** pzErrMsg,
                                       const sqlite3_api_routines* pApi) {
  (void)pzErrMsg;
  SQLITE_EXTENSION_INIT2(pApi);
  const int rc = sqlite3_create_function_v2(db, "ext_perm_tag", 0, SQLITE_UTF8, NULL,
                                            ext_perm_tag_func, NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    return rc;
  }
  return SQLITE_OK_LOAD_PERMANENTLY;
}

SAMPLE_EXT_EXPORT int sample_fail_init(sqlite3* db, char** pzErrMsg,
                                       const sqlite3_api_routines* pApi) {
  (void)db;
  SQLITE_EXTENSION_INIT2(pApi);
  if (pzErrMsg != NULL) {
    *pzErrMsg = sqlite3_mprintf("intentional extension init failure");
  }
  return SQLITE_ERROR;
}
