#ifndef MODERN_SQLITE_API_SQLITE3_H_
#define MODERN_SQLITE_API_SQLITE3_H_

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SQLITE_API
#if defined(MODERN_SQLITE_C_API_SHARED_EXPORTS)
#if defined(_WIN32)
#define SQLITE_API __declspec(dllexport)
#else
#define SQLITE_API __attribute__((visibility("default")))
#endif
#elif defined(MODERN_SQLITE_C_API_SHARED_IMPORTS) && defined(_WIN32)
#define SQLITE_API __declspec(dllimport)
#else
#define SQLITE_API
#endif
#endif

/* Version identity matching pinned SQLite 3.54.0 compatibility target. */
#define SQLITE_VERSION "3.54.0"
#define SQLITE_VERSION_NUMBER 3054000
#define SQLITE_SOURCE_ID "modern-sqlite 3.54.0-compat"

/* Primary result codes. */
#define SQLITE_OK 0
#define SQLITE_ERROR 1
#define SQLITE_INTERNAL 2
#define SQLITE_PERM 3
#define SQLITE_ABORT 4
#define SQLITE_BUSY 5
#define SQLITE_LOCKED 6
#define SQLITE_NOMEM 7
#define SQLITE_READONLY 8
#define SQLITE_INTERRUPT 9
#define SQLITE_IOERR 10
#define SQLITE_CORRUPT 11
#define SQLITE_NOTFOUND 12
#define SQLITE_FULL 13
#define SQLITE_CANTOPEN 14
#define SQLITE_PROTOCOL 15
#define SQLITE_EMPTY 16
#define SQLITE_SCHEMA 17
#define SQLITE_TOOBIG 18
#define SQLITE_CONSTRAINT 19
#define SQLITE_MISMATCH 20
#define SQLITE_MISUSE 21
#define SQLITE_NOLFS 22
#define SQLITE_AUTH 23
#define SQLITE_FORMAT 24
#define SQLITE_RANGE 25
#define SQLITE_NOTADB 26
#define SQLITE_NOTICE 27
#define SQLITE_WARNING 28
#define SQLITE_ROW 100
#define SQLITE_DONE 101

/* Extended result codes. */
#define SQLITE_CANTOPEN_ISDIR 526
#define SQLITE_CONSTRAINT_CHECK 275
#define SQLITE_CONSTRAINT_FOREIGNKEY 787
#define SQLITE_CONSTRAINT_NOTNULL 1299
#define SQLITE_CONSTRAINT_PRIMARYKEY 1555
#define SQLITE_CONSTRAINT_UNIQUE 2067

/* Fundamental datatypes. */
#define SQLITE_INTEGER 1
#define SQLITE_FLOAT 2
#define SQLITE_TEXT 3
#define SQLITE_BLOB 4
#define SQLITE_NULL 5
#define SQLITE3_TEXT 3

/* Flags for sqlite3_open_v2(). */
#define SQLITE_OPEN_READONLY 0x00000001
#define SQLITE_OPEN_READWRITE 0x00000002
#define SQLITE_OPEN_CREATE 0x00000004
#define SQLITE_OPEN_URI 0x00000040
#define SQLITE_OPEN_MEMORY 0x00000080
#define SQLITE_OPEN_NOMUTEX 0x00008000
#define SQLITE_OPEN_FULLMUTEX 0x00010000
#define SQLITE_OPEN_SHAREDCACHE 0x00020000
#define SQLITE_OPEN_PRIVATECACHE 0x00040000
#define SQLITE_OPEN_NOFOLLOW 0x01000000
#define SQLITE_OPEN_EXRESCODE 0x02000000

/* Text encoding and function flags. */
#define SQLITE_UTF8 1
#define SQLITE_UTF16LE 2
#define SQLITE_UTF16BE 3
#define SQLITE_UTF16 4
#define SQLITE_ANY 5
#define SQLITE_UTF16_ALIGNED 8
#define SQLITE_DETERMINISTIC 0x000000800
#define SQLITE_DIRECTONLY 0x000080000
#define SQLITE_SUBTYPE 0x000100000
#define SQLITE_INNOCUOUS 0x000200000
#define SQLITE_RESULT_SUBTYPE 0x001000000

/* Prepare flags for sqlite3_prepare_v3(). */
#define SQLITE_PREPARE_PERSISTENT 0x01
#define SQLITE_PREPARE_NORMALIZE 0x02
#define SQLITE_PREPARE_NO_VTAB 0x04

/* WAL checkpoint modes for sqlite3_wal_checkpoint_v2(). */
#define SQLITE_CHECKPOINT_PASSIVE 0
#define SQLITE_CHECKPOINT_FULL 1
#define SQLITE_CHECKPOINT_RESTART 2
#define SQLITE_CHECKPOINT_TRUNCATE 3
#define SQLITE_CHECKPOINT_NOOP (-1)

/* Transaction states returned by sqlite3_txn_state(). */
#define SQLITE_TXN_NONE 0
#define SQLITE_TXN_READ 1
#define SQLITE_TXN_WRITE 2

/* Database connection configuration options for sqlite3_db_config(). */
#define SQLITE_DBCONFIG_MAINDBNAME 1000
#define SQLITE_DBCONFIG_LOOKASIDE 1001
#define SQLITE_DBCONFIG_ENABLE_FKEY 1002
#define SQLITE_DBCONFIG_ENABLE_TRIGGER 1003
#define SQLITE_DBCONFIG_ENABLE_FTS3_TOKENIZER 1004
#define SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION 1005
#define SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE 1006
#define SQLITE_DBCONFIG_ENABLE_QPSG 1007
#define SQLITE_DBCONFIG_TRIGGER_EQP 1008
#define SQLITE_DBCONFIG_RESET_DATABASE 1009
#define SQLITE_DBCONFIG_DEFENSIVE 1010
#define SQLITE_DBCONFIG_WRITABLE_SCHEMA 1011
#define SQLITE_DBCONFIG_LEGACY_ALTER_TABLE 1012
#define SQLITE_DBCONFIG_DQS_DML 1013
#define SQLITE_DBCONFIG_DQS_DDL 1014
#define SQLITE_DBCONFIG_ENABLE_VIEW 1015
#define SQLITE_DBCONFIG_LEGACY_FILE_FORMAT 1016
#define SQLITE_DBCONFIG_TRUSTED_SCHEMA 1017
#define SQLITE_DBCONFIG_STMT_SCANSTATUS 1018
#define SQLITE_DBCONFIG_REVERSE_SCANORDER 1019
#define SQLITE_DBCONFIG_ENABLE_ATTACH_CREATE 1020
#define SQLITE_DBCONFIG_ENABLE_ATTACH_WRITE 1021
#define SQLITE_DBCONFIG_ENABLE_COMMENTS 1022
#define SQLITE_DBCONFIG_MAX 1022

/* Run-time limit categories for sqlite3_limit(). */
#define SQLITE_LIMIT_LENGTH 0
#define SQLITE_LIMIT_SQL_LENGTH 1
#define SQLITE_LIMIT_COLUMN 2
#define SQLITE_LIMIT_EXPR_DEPTH 3
#define SQLITE_LIMIT_COMPOUND_SELECT 4
#define SQLITE_LIMIT_VDBE_OP 5
#define SQLITE_LIMIT_FUNCTION_ARG 6
#define SQLITE_LIMIT_ATTACHED 7
#define SQLITE_LIMIT_LIKE_PATTERN_LENGTH 8
#define SQLITE_LIMIT_VARIABLE_NUMBER 9
#define SQLITE_LIMIT_TRIGGER_DEPTH 10
#define SQLITE_LIMIT_WORKER_THREADS 11

/* Trace event flags for sqlite3_trace_v2(). */
#define SQLITE_TRACE_STMT 0x01
#define SQLITE_TRACE_PROFILE 0x02
#define SQLITE_TRACE_ROW 0x04
#define SQLITE_TRACE_CLOSE 0x08

/* Authorizer return codes and action codes for sqlite3_set_authorizer(). */
#define SQLITE_DENY 1
#define SQLITE_IGNORE 2

#define SQLITE_CREATE_INDEX 1
#define SQLITE_CREATE_TABLE 2
#define SQLITE_CREATE_TEMP_INDEX 3
#define SQLITE_CREATE_TEMP_TABLE 4
#define SQLITE_CREATE_TEMP_TRIGGER 5
#define SQLITE_CREATE_TEMP_VIEW 6
#define SQLITE_CREATE_TRIGGER 7
#define SQLITE_CREATE_VIEW 8
#define SQLITE_DELETE 9
#define SQLITE_DROP_INDEX 10
#define SQLITE_DROP_TABLE 11
#define SQLITE_DROP_TEMP_INDEX 12
#define SQLITE_DROP_TEMP_TABLE 13
#define SQLITE_DROP_TEMP_TRIGGER 14
#define SQLITE_DROP_TEMP_VIEW 15
#define SQLITE_DROP_TRIGGER 16
#define SQLITE_DROP_VIEW 17
#define SQLITE_INSERT 18
#define SQLITE_PRAGMA 19
#define SQLITE_READ 20
#define SQLITE_SELECT 21
#define SQLITE_TRANSACTION 22
#define SQLITE_UPDATE 23
#define SQLITE_ATTACH 24
#define SQLITE_DETACH 25
#define SQLITE_ALTER_TABLE 26
#define SQLITE_REINDEX 27
#define SQLITE_ANALYZE 28
#define SQLITE_CREATE_VTABLE 29
#define SQLITE_DROP_VTABLE 30
#define SQLITE_FUNCTION 31
#define SQLITE_SAVEPOINT 32
#define SQLITE_COPY 0
#define SQLITE_RECURSIVE 33

/* Flags for sqlite3_serialize() and sqlite3_deserialize(). */
#define SQLITE_SERIALIZE_NOCOPY 0x001
#define SQLITE_DESERIALIZE_FREEONCLOSE 1
#define SQLITE_DESERIALIZE_RESIZEABLE 2
#define SQLITE_DESERIALIZE_READONLY 4

/* Global configuration options for sqlite3_config(). */
#define SQLITE_CONFIG_SINGLETHREAD 1
#define SQLITE_CONFIG_MULTITHREAD 2
#define SQLITE_CONFIG_SERIALIZED 3

/* Mutex types for sqlite3_mutex_alloc(). */
#define SQLITE_MUTEX_FAST 0
#define SQLITE_MUTEX_RECURSIVE 1
#define SQLITE_MUTEX_STATIC_MAIN 2
#define SQLITE_MUTEX_STATIC_MEM 3
#define SQLITE_MUTEX_STATIC_OPEN 4
#define SQLITE_MUTEX_STATIC_PRNG 5
#define SQLITE_MUTEX_STATIC_LRU 6
#define SQLITE_MUTEX_STATIC_PMEM 7
#define SQLITE_MUTEX_STATIC_APP1 8
#define SQLITE_MUTEX_STATIC_APP2 9
#define SQLITE_MUTEX_STATIC_APP3 10
#define SQLITE_MUTEX_STATIC_VFS1 11
#define SQLITE_MUTEX_STATIC_VFS2 12
#define SQLITE_MUTEX_STATIC_VFS3 13

#if defined(_MSC_VER) || defined(__BORLANDC__)
typedef __int64 sqlite_int64;
typedef unsigned __int64 sqlite_uint64;
#else
typedef long long int sqlite_int64;
typedef unsigned long long int sqlite_uint64;
#endif
typedef sqlite_int64 sqlite3_int64;
typedef sqlite_uint64 sqlite3_uint64;

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
typedef struct sqlite3_value sqlite3_value;
typedef struct sqlite3_context sqlite3_context;
typedef struct sqlite3_mutex sqlite3_mutex;
typedef struct sqlite3_backup sqlite3_backup;
typedef struct sqlite3_blob sqlite3_blob;

typedef int (*sqlite3_callback)(void*, int, char**, char**);
typedef void (*sqlite3_destructor_type)(void*);

#ifdef __cplusplus
#define SQLITE_STATIC (static_cast<sqlite3_destructor_type>(nullptr))
#define SQLITE_TRANSIENT (reinterpret_cast<sqlite3_destructor_type>(static_cast<intptr_t>(-1)))
#else
#define SQLITE_STATIC ((sqlite3_destructor_type)0)
#define SQLITE_TRANSIENT ((sqlite3_destructor_type)(intptr_t)-1)
#endif

/* Library identity, lifecycle, and memory allocation. */
SQLITE_API const char* sqlite3_libversion(void);
SQLITE_API const char* sqlite3_sourceid(void);
SQLITE_API int sqlite3_libversion_number(void);
SQLITE_API int sqlite3_threadsafe(void);
SQLITE_API int sqlite3_config(int op, ...);
SQLITE_API int sqlite3_initialize(void);
SQLITE_API int sqlite3_shutdown(void);

/* Mutex interface. */
SQLITE_API sqlite3_mutex* sqlite3_mutex_alloc(int id);
SQLITE_API void sqlite3_mutex_free(sqlite3_mutex* mutex);
SQLITE_API void sqlite3_mutex_enter(sqlite3_mutex* mutex);
SQLITE_API int sqlite3_mutex_try(sqlite3_mutex* mutex);
SQLITE_API void sqlite3_mutex_leave(sqlite3_mutex* mutex);
SQLITE_API int sqlite3_mutex_held(sqlite3_mutex* mutex);
SQLITE_API int sqlite3_mutex_notheld(sqlite3_mutex* mutex);
SQLITE_API sqlite3_mutex* sqlite3_db_mutex(sqlite3* db);

SQLITE_API void* sqlite3_malloc(int n);
SQLITE_API void* sqlite3_malloc64(sqlite3_uint64 n);
SQLITE_API void* sqlite3_realloc(void* ptr, int n);
SQLITE_API void* sqlite3_realloc64(void* ptr, sqlite3_uint64 n);
SQLITE_API void sqlite3_free(void* ptr);
SQLITE_API sqlite3_uint64 sqlite3_msize(void* ptr);
SQLITE_API sqlite3_int64 sqlite3_memory_used(void);
SQLITE_API sqlite3_int64 sqlite3_memory_highwater(int reset_flag);

/* Database connection lifecycle and state. */
SQLITE_API int sqlite3_open(const char* filename, sqlite3** ppDb);
SQLITE_API int sqlite3_open16(const void* filename, sqlite3** ppDb);
SQLITE_API int sqlite3_open_v2(const char* filename, sqlite3** ppDb, int flags, const char* zVfs);
SQLITE_API int sqlite3_close(sqlite3* db);
SQLITE_API int sqlite3_close_v2(sqlite3* db);

SQLITE_API int sqlite3_errcode(sqlite3* db);
SQLITE_API int sqlite3_extended_errcode(sqlite3* db);
SQLITE_API const char* sqlite3_errmsg(sqlite3* db);
SQLITE_API const void* sqlite3_errmsg16(sqlite3* db);
SQLITE_API const char* sqlite3_errstr(int rc);
SQLITE_API int sqlite3_extended_result_codes(sqlite3* db, int onoff);

SQLITE_API int sqlite3_changes(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_changes64(sqlite3* db);
SQLITE_API int sqlite3_total_changes(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_total_changes64(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_last_insert_rowid(sqlite3* db);
SQLITE_API void sqlite3_set_last_insert_rowid(sqlite3* db, sqlite3_int64 rowid);

SQLITE_API int sqlite3_get_autocommit(sqlite3* db);
SQLITE_API int sqlite3_txn_state(sqlite3* db, const char* zSchema);
SQLITE_API int sqlite3_db_readonly(sqlite3* db, const char* zDbName);
SQLITE_API const char* sqlite3_db_filename(sqlite3* db, const char* zDbName);
SQLITE_API int sqlite3_db_config(sqlite3* db, int op, ...);

SQLITE_API void sqlite3_interrupt(sqlite3* db);
SQLITE_API int sqlite3_is_interrupted(sqlite3* db);
SQLITE_API int sqlite3_busy_timeout(sqlite3* db, int ms);
SQLITE_API int sqlite3_busy_handler(sqlite3* db, int (*callback)(void*, int), void* arg);

/* Convenience query execution. */
SQLITE_API int sqlite3_exec(sqlite3* db, const char* sql, sqlite3_callback callback, void* arg,
                            char** errmsg);
SQLITE_API int sqlite3_get_table(sqlite3* db, const char* zSql, char*** pazResult, int* pnRow,
                                 int* pnColumn, char** pzErrmsg);
SQLITE_API void sqlite3_free_table(char** result);

/* Prepared statements. */
SQLITE_API int sqlite3_prepare(sqlite3* db, const char* zSql, int nByte, sqlite3_stmt** ppStmt,
                               const char** pzTail);
SQLITE_API int sqlite3_prepare_v2(sqlite3* db, const char* zSql, int nByte, sqlite3_stmt** ppStmt,
                                  const char** pzTail);
SQLITE_API int sqlite3_prepare_v3(sqlite3* db, const char* zSql, int nByte, unsigned int prepFlags,
                                  sqlite3_stmt** ppStmt, const char** pzTail);
SQLITE_API int sqlite3_prepare16(sqlite3* db, const void* zSql, int nByte, sqlite3_stmt** ppStmt,
                                 const void** pzTail);
SQLITE_API int sqlite3_prepare16_v2(sqlite3* db, const void* zSql, int nByte, sqlite3_stmt** ppStmt,
                                    const void** pzTail);
SQLITE_API int sqlite3_prepare16_v3(sqlite3* db, const void* zSql, int nByte,
                                    unsigned int prepFlags, sqlite3_stmt** ppStmt,
                                    const void** pzTail);

SQLITE_API int sqlite3_step(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_reset(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_finalize(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_clear_bindings(sqlite3_stmt* pStmt);

SQLITE_API const char* sqlite3_sql(sqlite3_stmt* pStmt);
SQLITE_API char* sqlite3_expanded_sql(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_stmt_readonly(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_stmt_isexplain(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_stmt_busy(sqlite3_stmt* pStmt);
SQLITE_API sqlite3* sqlite3_db_handle(sqlite3_stmt* pStmt);
SQLITE_API sqlite3_stmt* sqlite3_next_stmt(sqlite3* pDb, sqlite3_stmt* pStmt);

/* Parameter binding. */
SQLITE_API int sqlite3_bind_parameter_count(sqlite3_stmt* pStmt);
SQLITE_API const char* sqlite3_bind_parameter_name(sqlite3_stmt* pStmt, int idx);
SQLITE_API int sqlite3_bind_parameter_index(sqlite3_stmt* pStmt, const char* zName);

SQLITE_API int sqlite3_bind_null(sqlite3_stmt* pStmt, int idx);
SQLITE_API int sqlite3_bind_int(sqlite3_stmt* pStmt, int idx, int value);
SQLITE_API int sqlite3_bind_int64(sqlite3_stmt* pStmt, int idx, sqlite3_int64 value);
SQLITE_API int sqlite3_bind_double(sqlite3_stmt* pStmt, int idx, double value);
SQLITE_API int sqlite3_bind_text(sqlite3_stmt* pStmt, int idx, const char* value, int nByte,
                                 sqlite3_destructor_type destructor);
SQLITE_API int sqlite3_bind_text16(sqlite3_stmt* pStmt, int idx, const void* value, int nByte,
                                   sqlite3_destructor_type destructor);
SQLITE_API int sqlite3_bind_text64(sqlite3_stmt* pStmt, int idx, const char* value,
                                   sqlite3_uint64 nByte, sqlite3_destructor_type destructor,
                                   unsigned char encoding);
SQLITE_API int sqlite3_bind_blob(sqlite3_stmt* pStmt, int idx, const void* value, int nByte,
                                 sqlite3_destructor_type destructor);
SQLITE_API int sqlite3_bind_blob64(sqlite3_stmt* pStmt, int idx, const void* value,
                                   sqlite3_uint64 nByte, sqlite3_destructor_type destructor);
SQLITE_API int sqlite3_bind_zeroblob(sqlite3_stmt* pStmt, int idx, int n);
SQLITE_API int sqlite3_bind_zeroblob64(sqlite3_stmt* pStmt, int idx, sqlite3_uint64 n);
SQLITE_API int sqlite3_bind_value(sqlite3_stmt* pStmt, int idx, const sqlite3_value* value);

/* Result column inspection. */
SQLITE_API int sqlite3_column_count(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_data_count(sqlite3_stmt* pStmt);
SQLITE_API const char* sqlite3_column_name(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const void* sqlite3_column_name16(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const char* sqlite3_column_decltype(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const void* sqlite3_column_decltype16(sqlite3_stmt* pStmt, int iCol);

SQLITE_API int sqlite3_column_type(sqlite3_stmt* pStmt, int iCol);
SQLITE_API int sqlite3_column_bytes(sqlite3_stmt* pStmt, int iCol);
SQLITE_API int sqlite3_column_bytes16(sqlite3_stmt* pStmt, int iCol);
SQLITE_API int sqlite3_column_int(sqlite3_stmt* pStmt, int iCol);
SQLITE_API sqlite3_int64 sqlite3_column_int64(sqlite3_stmt* pStmt, int iCol);
SQLITE_API double sqlite3_column_double(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const unsigned char* sqlite3_column_text(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const void* sqlite3_column_text16(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const void* sqlite3_column_blob(sqlite3_stmt* pStmt, int iCol);
SQLITE_API sqlite3_value* sqlite3_column_value(sqlite3_stmt* pStmt, int iCol);

/* Custom SQL functions and contexts. */
SQLITE_API int sqlite3_create_function(sqlite3* db, const char* zFunctionName, int nArg,
                                       int eTextRep, void* pApp,
                                       void (*xFunc)(sqlite3_context*, int, sqlite3_value**),
                                       void (*xStep)(sqlite3_context*, int, sqlite3_value**),
                                       void (*xFinal)(sqlite3_context*));
SQLITE_API int sqlite3_create_function16(sqlite3* db, const void* zFunctionName, int nArg,
                                         int eTextRep, void* pApp,
                                         void (*xFunc)(sqlite3_context*, int, sqlite3_value**),
                                         void (*xStep)(sqlite3_context*, int, sqlite3_value**),
                                         void (*xFinal)(sqlite3_context*));
SQLITE_API int sqlite3_create_function_v2(sqlite3* db, const char* zFunctionName, int nArg,
                                          int eTextRep, void* pApp,
                                          void (*xFunc)(sqlite3_context*, int, sqlite3_value**),
                                          void (*xStep)(sqlite3_context*, int, sqlite3_value**),
                                          void (*xFinal)(sqlite3_context*),
                                          void (*xDestroy)(void*));
SQLITE_API int sqlite3_create_window_function(
    sqlite3* db, const char* zFunctionName, int nArg, int eTextRep, void* pApp,
    void (*xStep)(sqlite3_context*, int, sqlite3_value**), void (*xFinal)(sqlite3_context*),
    void (*xValue)(sqlite3_context*), void (*xInverse)(sqlite3_context*, int, sqlite3_value**),
    void (*xDestroy)(void*));

SQLITE_API int sqlite3_value_type(sqlite3_value* value);
SQLITE_API int sqlite3_value_numeric_type(sqlite3_value* value);
SQLITE_API int sqlite3_value_bytes(sqlite3_value* value);
SQLITE_API int sqlite3_value_bytes16(sqlite3_value* value);
SQLITE_API int sqlite3_value_int(sqlite3_value* value);
SQLITE_API sqlite3_int64 sqlite3_value_int64(sqlite3_value* value);
SQLITE_API double sqlite3_value_double(sqlite3_value* value);
SQLITE_API const unsigned char* sqlite3_value_text(sqlite3_value* value);
SQLITE_API const void* sqlite3_value_text16(sqlite3_value* value);
SQLITE_API const void* sqlite3_value_text16le(sqlite3_value* value);
SQLITE_API const void* sqlite3_value_text16be(sqlite3_value* value);
SQLITE_API const void* sqlite3_value_blob(sqlite3_value* value);
SQLITE_API unsigned int sqlite3_value_subtype(sqlite3_value* value);
SQLITE_API sqlite3_value* sqlite3_value_dup(const sqlite3_value* value);
SQLITE_API void sqlite3_value_free(sqlite3_value* value);

SQLITE_API void sqlite3_result_null(sqlite3_context* ctx);
SQLITE_API void sqlite3_result_int(sqlite3_context* ctx, int value);
SQLITE_API void sqlite3_result_int64(sqlite3_context* ctx, sqlite3_int64 value);
SQLITE_API void sqlite3_result_double(sqlite3_context* ctx, double value);
SQLITE_API void sqlite3_result_text(sqlite3_context* ctx, const char* value, int nByte,
                                    sqlite3_destructor_type destructor);
SQLITE_API void sqlite3_result_text16(sqlite3_context* ctx, const void* value, int nByte,
                                      sqlite3_destructor_type destructor);
SQLITE_API void sqlite3_result_text16le(sqlite3_context* ctx, const void* value, int nByte,
                                        sqlite3_destructor_type destructor);
SQLITE_API void sqlite3_result_text16be(sqlite3_context* ctx, const void* value, int nByte,
                                        sqlite3_destructor_type destructor);
SQLITE_API void sqlite3_result_text64(sqlite3_context* ctx, const char* value, sqlite3_uint64 nByte,
                                      sqlite3_destructor_type destructor, unsigned char encoding);
SQLITE_API void sqlite3_result_blob(sqlite3_context* ctx, const void* value, int nByte,
                                    sqlite3_destructor_type destructor);
SQLITE_API void sqlite3_result_blob64(sqlite3_context* ctx, const void* value, sqlite3_uint64 nByte,
                                      sqlite3_destructor_type destructor);
SQLITE_API void sqlite3_result_zeroblob(sqlite3_context* ctx, int n);
SQLITE_API int sqlite3_result_zeroblob64(sqlite3_context* ctx, sqlite3_uint64 n);
SQLITE_API void sqlite3_result_value(sqlite3_context* ctx, sqlite3_value* value);
SQLITE_API void sqlite3_result_subtype(sqlite3_context* ctx, unsigned int subtype);
SQLITE_API void sqlite3_result_error(sqlite3_context* ctx, const char* msg, int nByte);
SQLITE_API void sqlite3_result_error16(sqlite3_context* ctx, const void* msg, int nByte);
SQLITE_API void sqlite3_result_error_code(sqlite3_context* ctx, int code);
SQLITE_API void sqlite3_result_error_nomem(sqlite3_context* ctx);
SQLITE_API void sqlite3_result_error_toobig(sqlite3_context* ctx);

SQLITE_API void* sqlite3_user_data(sqlite3_context* ctx);
SQLITE_API sqlite3* sqlite3_context_db_handle(sqlite3_context* ctx);
SQLITE_API void* sqlite3_aggregate_context(sqlite3_context* ctx, int nBytes);
SQLITE_API void* sqlite3_get_auxdata(sqlite3_context* ctx, int iArg);
SQLITE_API void sqlite3_set_auxdata(sqlite3_context* ctx, int iArg, void* pAux,
                                    void (*xDelete)(void*));

/* Custom collations. */
SQLITE_API int sqlite3_create_collation(sqlite3* db, const char* zName, int eTextRep, void* pArg,
                                        int (*xCompare)(void*, int, const void*, int, const void*));
SQLITE_API int sqlite3_create_collation16(sqlite3* db, const void* zName, int eTextRep, void* pArg,
                                          int (*xCompare)(void*, int, const void*, int,
                                                          const void*));
SQLITE_API int sqlite3_create_collation_v2(sqlite3* db, const char* zName, int eTextRep, void* pArg,
                                           int (*xCompare)(void*, int, const void*, int,
                                                           const void*),
                                           void (*xDestroy)(void*));

/* WAL checkpointing and utilities. */
SQLITE_API int sqlite3_wal_checkpoint(sqlite3* db, const char* zDb);
SQLITE_API int sqlite3_wal_checkpoint_v2(sqlite3* db, const char* zDb, int eMode, int* pnLog,
                                         int* pnCkpt);
SQLITE_API int sqlite3_wal_autocheckpoint(sqlite3* db, int N);
SQLITE_API void* sqlite3_wal_hook(sqlite3* db, int (*callback)(void*, sqlite3*, const char*, int),
                                  void* arg);

/* Hooks, tracing, authorizer, progress handler, and limits. */
SQLITE_API int sqlite3_trace_v2(sqlite3* db, unsigned uMask,
                                int (*xCallback)(unsigned, void*, void*, void*), void* pCtx);
SQLITE_API void sqlite3_progress_handler(sqlite3* db, int nOps, int (*xProgress)(void*),
                                         void* pArg);
SQLITE_API int sqlite3_set_authorizer(sqlite3* db,
                                      int (*xAuth)(void*, int, const char*, const char*,
                                                   const char*, const char*),
                                      void* pUserData);
SQLITE_API void* sqlite3_commit_hook(sqlite3* db, int (*callback)(void*), void* arg);
SQLITE_API void* sqlite3_rollback_hook(sqlite3* db, void (*callback)(void*), void* arg);
SQLITE_API void* sqlite3_update_hook(
    sqlite3* db, void (*callback)(void*, int, const char*, const char*, sqlite3_int64), void* arg);
SQLITE_API int sqlite3_limit(sqlite3* db, int id, int newVal);

/* Online backup API. */
SQLITE_API sqlite3_backup* sqlite3_backup_init(sqlite3* pDest, const char* zDestName,
                                               sqlite3* pSource, const char* zSourceName);
SQLITE_API int sqlite3_backup_step(sqlite3_backup* p, int nPage);
SQLITE_API int sqlite3_backup_finish(sqlite3_backup* p);
SQLITE_API int sqlite3_backup_remaining(sqlite3_backup* p);
SQLITE_API int sqlite3_backup_pagecount(sqlite3_backup* p);

/* Incremental BLOB I/O API. */
SQLITE_API int sqlite3_blob_open(sqlite3* db, const char* zDb, const char* zTable,
                                 const char* zColumn, sqlite3_int64 iRow, int flags,
                                 sqlite3_blob** ppBlob);
SQLITE_API int sqlite3_blob_reopen(sqlite3_blob* pBlob, sqlite3_int64 iRow);
SQLITE_API int sqlite3_blob_close(sqlite3_blob* pBlob);
SQLITE_API int sqlite3_blob_bytes(sqlite3_blob* pBlob);
SQLITE_API int sqlite3_blob_read(sqlite3_blob* pBlob, void* Z, int N, int iOffset);
SQLITE_API int sqlite3_blob_write(sqlite3_blob* pBlob, const void* z, int n, int iOffset);

/* In-memory database serialization and deserialization. */
SQLITE_API unsigned char* sqlite3_serialize(sqlite3* db, const char* zSchema, sqlite3_int64* piSize,
                                            unsigned int mFlags);
SQLITE_API int sqlite3_deserialize(sqlite3* db, const char* zSchema, unsigned char* pData,
                                   sqlite3_int64 szDb, sqlite3_int64 szBuf, unsigned mFlags);

/* Loadable extensions and sleep utility. */
SQLITE_API int sqlite3_enable_load_extension(sqlite3* db, int onoff);
SQLITE_API int sqlite3_load_extension(sqlite3* db, const char* zFile, const char* zProc,
                                      char** pzErrMsg);
SQLITE_API int sqlite3_sleep(int ms);

SQLITE_API int sqlite3_complete(const char* sql);
SQLITE_API int sqlite3_compileoption_used(const char* zOptName);
SQLITE_API const char* sqlite3_compileoption_get(int N);
SQLITE_API int sqlite3_keyword_count(void);
SQLITE_API int sqlite3_keyword_name(int index, const char** pzName, int* pnName);
SQLITE_API int sqlite3_keyword_check(const char* zName, int nName);
SQLITE_API int sqlite3_stricmp(const char* left, const char* right);
SQLITE_API int sqlite3_strnicmp(const char* left, const char* right, int n);
SQLITE_API char* sqlite3_vmprintf(const char* fmt, va_list ap);
SQLITE_API char* sqlite3_mprintf(const char* fmt, ...);
SQLITE_API char* sqlite3_vsnprintf(int n, char* buf, const char* fmt, va_list ap);
SQLITE_API char* sqlite3_snprintf(int n, char* buf, const char* fmt, ...);

/* Virtual table conflict resolution modes (SQLITE_IGNORE = 2, SQLITE_ABORT = 4 defined above). */
#define SQLITE_ROLLBACK 1
#define SQLITE_FAIL 3
#define SQLITE_REPLACE 5

/* Virtual table index constraint operators. */
#define SQLITE_INDEX_CONSTRAINT_EQ 2
#define SQLITE_INDEX_CONSTRAINT_GT 4
#define SQLITE_INDEX_CONSTRAINT_LE 8
#define SQLITE_INDEX_CONSTRAINT_LT 16
#define SQLITE_INDEX_CONSTRAINT_GE 32
#define SQLITE_INDEX_CONSTRAINT_MATCH 64
#define SQLITE_INDEX_CONSTRAINT_LIKE 65
#define SQLITE_INDEX_CONSTRAINT_GLOB 66
#define SQLITE_INDEX_CONSTRAINT_REGEXP 67
#define SQLITE_INDEX_CONSTRAINT_NE 68
#define SQLITE_INDEX_CONSTRAINT_ISNOT 69
#define SQLITE_INDEX_CONSTRAINT_ISNOTNULL 70
#define SQLITE_INDEX_CONSTRAINT_ISNULL 71
#define SQLITE_INDEX_CONSTRAINT_IS 72
#define SQLITE_INDEX_CONSTRAINT_LIMIT 73
#define SQLITE_INDEX_CONSTRAINT_OFFSET 74
#define SQLITE_INDEX_CONSTRAINT_FUNCTION 150
#define SQLITE_INDEX_SCAN_UNIQUE 1

typedef struct sqlite3_vtab sqlite3_vtab;
typedef struct sqlite3_vtab_cursor sqlite3_vtab_cursor;
typedef struct sqlite3_index_info sqlite3_index_info;
typedef struct sqlite3_module sqlite3_module;

typedef struct sqlite3_index_constraint {
  int iColumn;
  unsigned char op;
  unsigned char usable;
  int iTermOffset;
} sqlite3_index_constraint;

typedef struct sqlite3_index_orderby {
  int iColumn;
  unsigned char desc;
} sqlite3_index_orderby;

typedef struct sqlite3_index_constraint_usage {
  int argvIndex;
  unsigned char omit;
} sqlite3_index_constraint_usage;

struct sqlite3_index_info {
#ifdef __cplusplus
  using sqlite3_index_constraint = ::sqlite3_index_constraint;
  using sqlite3_index_orderby = ::sqlite3_index_orderby;
  using sqlite3_index_constraint_usage = ::sqlite3_index_constraint_usage;
#endif
  int nConstraint;
  sqlite3_index_constraint* aConstraint;
  int nOrderBy;
  sqlite3_index_orderby* aOrderBy;
  sqlite3_index_constraint_usage* aConstraintUsage;
  int idxNum;
  char* idxStr;
  int needToFreeIdxStr;
  int orderByConsumed;
  double estimatedCost;
  sqlite3_int64 estimatedRows;
  int idxFlags;
  sqlite3_uint64 colUsed;
};

struct sqlite3_vtab {
  const sqlite3_module* pModule;
  int nRef;
  char* zErrMsg;
};

struct sqlite3_vtab_cursor {
  sqlite3_vtab* pVtab;
};

struct sqlite3_module {
  int iVersion;
  int (*xCreate)(sqlite3*, void* pAux, int argc, const char* const* argv, sqlite3_vtab** ppVTab,
                 char** pzErr);
  int (*xConnect)(sqlite3*, void* pAux, int argc, const char* const* argv, sqlite3_vtab** ppVTab,
                  char** pzErr);
  int (*xBestIndex)(sqlite3_vtab* pVTab, sqlite3_index_info* pIdxInfo);
  int (*xDisconnect)(sqlite3_vtab* pVTab);
  int (*xDestroy)(sqlite3_vtab* pVTab);
  int (*xOpen)(sqlite3_vtab* pVTab, sqlite3_vtab_cursor** ppCursor);
  int (*xClose)(sqlite3_vtab_cursor* pCursor);
  int (*xFilter)(sqlite3_vtab_cursor* pCursor, int idxNum, const char* idxStr, int argc,
                 sqlite3_value** argv);
  int (*xNext)(sqlite3_vtab_cursor* pCursor);
  int (*xEof)(sqlite3_vtab_cursor* pCursor);
  int (*xColumn)(sqlite3_vtab_cursor* pCursor, sqlite3_context* pCtx, int iCol);
  int (*xRowid)(sqlite3_vtab_cursor* pCursor, sqlite3_int64* pRowid);
  int (*xUpdate)(sqlite3_vtab* pVTab, int argc, sqlite3_value** argv, sqlite3_int64* pRowid);
  int (*xBegin)(sqlite3_vtab* pVTab);
  int (*xSync)(sqlite3_vtab* pVTab);
  int (*xCommit)(sqlite3_vtab* pVTab);
  int (*xRollback)(sqlite3_vtab* pVTab);
  int (*xFindFunction)(sqlite3_vtab* pVTab, int nArg, const char* zName,
                       void (**pxFunc)(sqlite3_context*, int, sqlite3_value**), void** ppArg);
  int (*xRename)(sqlite3_vtab* pVTab, const char* zNew);
  int (*xSavepoint)(sqlite3_vtab* pVTab, int iSavepoint);
  int (*xRelease)(sqlite3_vtab* pVTab, int iSavepoint);
  int (*xRollbackTo)(sqlite3_vtab* pVTab, int iSavepoint);
  int (*xShadowName)(const char* zName);
  int (*xIntegrity)(sqlite3_vtab* pVTab, const char* zSchema, const char* zTabName, int mFlags,
                    char** pzErr);
};

SQLITE_API int sqlite3_create_module(sqlite3* db, const char* zName, const sqlite3_module* p,
                                     void* pClientData);
SQLITE_API int sqlite3_create_module_v2(sqlite3* db, const char* zName, const sqlite3_module* p,
                                        void* pClientData, void (*xDestroy)(void*));
SQLITE_API int sqlite3_drop_modules(sqlite3* db, const char** azKeep);
SQLITE_API int sqlite3_declare_vtab(sqlite3* db, const char* zSQL);
SQLITE_API int sqlite3_vtab_on_conflict(sqlite3* db);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MODERN_SQLITE_API_SQLITE3_H_ */
