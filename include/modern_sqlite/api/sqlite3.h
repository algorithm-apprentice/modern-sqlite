#ifndef MODERN_SQLITE_API_SQLITE3_H_
#define MODERN_SQLITE_API_SQLITE3_H_

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SQLITE_API
#define SQLITE_API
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
SQLITE_API int sqlite3_initialize(void);
SQLITE_API int sqlite3_shutdown(void);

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
SQLITE_API int sqlite3_open_v2(const char* filename, sqlite3** ppDb, int flags, const char* zVfs);
SQLITE_API int sqlite3_close(sqlite3* db);
SQLITE_API int sqlite3_close_v2(sqlite3* db);

SQLITE_API int sqlite3_errcode(sqlite3* db);
SQLITE_API int sqlite3_extended_errcode(sqlite3* db);
SQLITE_API const char* sqlite3_errmsg(sqlite3* db);
SQLITE_API const char* sqlite3_errstr(int rc);
SQLITE_API int sqlite3_extended_result_codes(sqlite3* db, int onoff);

SQLITE_API int sqlite3_changes(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_changes64(sqlite3* db);
SQLITE_API int sqlite3_total_changes(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_total_changes64(sqlite3* db);
SQLITE_API sqlite3_int64 sqlite3_last_insert_rowid(sqlite3* db);

SQLITE_API int sqlite3_get_autocommit(sqlite3* db);
SQLITE_API int sqlite3_db_readonly(sqlite3* db, const char* zDbName);
SQLITE_API const char* sqlite3_db_filename(sqlite3* db, const char* zDbName);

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

SQLITE_API int sqlite3_step(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_reset(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_finalize(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_clear_bindings(sqlite3_stmt* pStmt);

SQLITE_API const char* sqlite3_sql(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_stmt_readonly(sqlite3_stmt* pStmt);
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
SQLITE_API const char* sqlite3_column_decltype(sqlite3_stmt* pStmt, int iCol);

SQLITE_API int sqlite3_column_type(sqlite3_stmt* pStmt, int iCol);
SQLITE_API int sqlite3_column_bytes(sqlite3_stmt* pStmt, int iCol);
SQLITE_API int sqlite3_column_int(sqlite3_stmt* pStmt, int iCol);
SQLITE_API sqlite3_int64 sqlite3_column_int64(sqlite3_stmt* pStmt, int iCol);
SQLITE_API double sqlite3_column_double(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const unsigned char* sqlite3_column_text(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const void* sqlite3_column_blob(sqlite3_stmt* pStmt, int iCol);
SQLITE_API sqlite3_value* sqlite3_column_value(sqlite3_stmt* pStmt, int iCol);

/* Custom SQL functions and contexts. */
SQLITE_API int sqlite3_create_function(sqlite3* db, const char* zFunctionName, int nArg,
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

SQLITE_API int sqlite3_value_type(sqlite3_value* value);
SQLITE_API int sqlite3_value_numeric_type(sqlite3_value* value);
SQLITE_API int sqlite3_value_bytes(sqlite3_value* value);
SQLITE_API int sqlite3_value_int(sqlite3_value* value);
SQLITE_API sqlite3_int64 sqlite3_value_int64(sqlite3_value* value);
SQLITE_API double sqlite3_value_double(sqlite3_value* value);
SQLITE_API const unsigned char* sqlite3_value_text(sqlite3_value* value);
SQLITE_API const void* sqlite3_value_blob(sqlite3_value* value);
SQLITE_API sqlite3_value* sqlite3_value_dup(const sqlite3_value* value);
SQLITE_API void sqlite3_value_free(sqlite3_value* value);

SQLITE_API void sqlite3_result_null(sqlite3_context* ctx);
SQLITE_API void sqlite3_result_int(sqlite3_context* ctx, int value);
SQLITE_API void sqlite3_result_int64(sqlite3_context* ctx, sqlite3_int64 value);
SQLITE_API void sqlite3_result_double(sqlite3_context* ctx, double value);
SQLITE_API void sqlite3_result_text(sqlite3_context* ctx, const char* value, int nByte,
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
SQLITE_API void sqlite3_result_error(sqlite3_context* ctx, const char* msg, int nByte);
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
SQLITE_API int sqlite3_create_collation_v2(sqlite3* db, const char* zName, int eTextRep, void* pArg,
                                           int (*xCompare)(void*, int, const void*, int,
                                                           const void*),
                                           void (*xDestroy)(void*));

/* WAL checkpointing and utilities. */
SQLITE_API int sqlite3_wal_checkpoint(sqlite3* db, const char* zDb);
SQLITE_API int sqlite3_wal_checkpoint_v2(sqlite3* db, const char* zDb, int eMode, int* pnLog,
                                         int* pnCkpt);
SQLITE_API int sqlite3_wal_autocheckpoint(sqlite3* db, int N);

SQLITE_API int sqlite3_complete(const char* sql);
SQLITE_API int sqlite3_stricmp(const char* left, const char* right);
SQLITE_API int sqlite3_strnicmp(const char* left, const char* right, int n);
SQLITE_API char* sqlite3_vmprintf(const char* fmt, va_list ap);
SQLITE_API char* sqlite3_mprintf(const char* fmt, ...);
SQLITE_API char* sqlite3_vsnprintf(int n, char* buf, const char* fmt, va_list ap);
SQLITE_API char* sqlite3_snprintf(int n, char* buf, const char* fmt, ...);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MODERN_SQLITE_API_SQLITE3_H_ */
