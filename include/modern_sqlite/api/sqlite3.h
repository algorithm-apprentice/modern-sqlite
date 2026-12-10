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

#ifndef SQLITE_CDECL
#if defined(_WIN32)
#define SQLITE_CDECL __cdecl
#else
#define SQLITE_CDECL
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
#define SQLITE_OK_LOAD_PERMANENTLY 256
#define SQLITE_IOERR_READ 266
#define SQLITE_IOERR_SHORT_READ 522
#define SQLITE_IOERR_WRITE 778
#define SQLITE_IOERR_FSYNC 1034
#define SQLITE_IOERR_DIR_FSYNC 1290
#define SQLITE_IOERR_TRUNCATE 1546
#define SQLITE_IOERR_FSTAT 1802
#define SQLITE_IOERR_UNLOCK 2058
#define SQLITE_IOERR_RDLOCK 2314
#define SQLITE_IOERR_DELETE 2570
#define SQLITE_IOERR_BLOCKED 2826
#define SQLITE_IOERR_NOMEM 3082
#define SQLITE_IOERR_ACCESS 3338
#define SQLITE_IOERR_CHECKRESERVEDLOCK 3594
#define SQLITE_IOERR_LOCK 3850
#define SQLITE_IOERR_CLOSE 4106
#define SQLITE_IOERR_DIR_CLOSE 4362
#define SQLITE_IOERR_SHMOPEN 4618
#define SQLITE_IOERR_SHMSIZE 4874
#define SQLITE_IOERR_SHMLOCK 5130
#define SQLITE_IOERR_SHMMAP 5386
#define SQLITE_IOERR_SEEK 5642
#define SQLITE_IOERR_DELETE_NOENT 5898
#define SQLITE_IOERR_MMAP 6154
#define SQLITE_IOERR_GETTEMPPATH 6410
#define SQLITE_IOERR_CONVPATH 6666
#define SQLITE_IOERR_VNODE 6922
#define SQLITE_IOERR_AUTH 7178
#define SQLITE_IOERR_BEGIN_ATOMIC 7434
#define SQLITE_IOERR_COMMIT_ATOMIC 7690
#define SQLITE_IOERR_ROLLBACK_ATOMIC 7946
#define SQLITE_IOERR_DATA 8202
#define SQLITE_IOERR_CORRUPTFS 8458
#define SQLITE_IOERR_IN_PAGE 8714
#define SQLITE_LOCKED_SHAREDCACHE 262
#define SQLITE_LOCKED_VTAB 518
#define SQLITE_BUSY_RECOVERY 261
#define SQLITE_BUSY_SNAPSHOT 517
#define SQLITE_BUSY_TIMEOUT 773
#define SQLITE_CANTOPEN_NOTEMPDIR 270
#define SQLITE_CANTOPEN_ISDIR 526
#define SQLITE_CANTOPEN_FULLPATH 782
#define SQLITE_CANTOPEN_CONVPATH 1038
#define SQLITE_CANTOPEN_DIRTYWAL 1294
#define SQLITE_CANTOPEN_SYMLINK 1550
#define SQLITE_CORRUPT_VTAB 267
#define SQLITE_CORRUPT_SEQUENCE 523
#define SQLITE_CORRUPT_INDEX 779
#define SQLITE_READONLY_RECOVERY 264
#define SQLITE_READONLY_CANTLOCK 520
#define SQLITE_READONLY_ROLLBACK 776
#define SQLITE_READONLY_DBMOVED 1032
#define SQLITE_READONLY_CANTINIT 1288
#define SQLITE_READONLY_DIRECTORY 1544
#define SQLITE_ABORT_ROLLBACK 516
#define SQLITE_CONSTRAINT_CHECK 275
#define SQLITE_CONSTRAINT_COMMITHOOK 531
#define SQLITE_CONSTRAINT_FOREIGNKEY 787
#define SQLITE_CONSTRAINT_FUNCTION 1043
#define SQLITE_CONSTRAINT_NOTNULL 1299
#define SQLITE_CONSTRAINT_PRIMARYKEY 1555
#define SQLITE_CONSTRAINT_TRIGGER 1811
#define SQLITE_CONSTRAINT_UNIQUE 2067
#define SQLITE_CONSTRAINT_VTAB 2323
#define SQLITE_CONSTRAINT_ROWID 2579
#define SQLITE_CONSTRAINT_PINNED 2835
#define SQLITE_CONSTRAINT_DATATYPE 3091
#define SQLITE_NOTICE_RECOVER_WAL 283
#define SQLITE_NOTICE_RECOVER_ROLLBACK 539
#define SQLITE_NOTICE_RBU 795
#define SQLITE_WARNING_AUTOINDEX 284
#define SQLITE_AUTH_USER 279
#define SQLITE_OK_SYMLINK 512
#define SQLITE_ERROR_MISSING_COLLSEQ 257
#define SQLITE_ERROR_RETRY 513
#define SQLITE_ERROR_SNAPSHOT 769

/* Fundamental datatypes. */
#define SQLITE_INTEGER 1
#define SQLITE_FLOAT 2
#define SQLITE_TEXT 3
#define SQLITE_BLOB 4
#define SQLITE_NULL 5
#define SQLITE3_TEXT 3

/* Flags for sqlite3_open_v2() and sqlite3_vfs::xOpen(). */
#define SQLITE_OPEN_READONLY 0x00000001
#define SQLITE_OPEN_READWRITE 0x00000002
#define SQLITE_OPEN_CREATE 0x00000004
#define SQLITE_OPEN_DELETEONCLOSE 0x00000008
#define SQLITE_OPEN_EXCLUSIVE 0x00000010
#define SQLITE_OPEN_AUTOPROXY 0x00000020
#define SQLITE_OPEN_URI 0x00000040
#define SQLITE_OPEN_MEMORY 0x00000080
#define SQLITE_OPEN_MAIN_DB 0x00000100
#define SQLITE_OPEN_TEMP_DB 0x00000200
#define SQLITE_OPEN_TRANSIENT_DB 0x00000400
#define SQLITE_OPEN_MAIN_JOURNAL 0x00000800
#define SQLITE_OPEN_TEMP_JOURNAL 0x00001000
#define SQLITE_OPEN_SUBJOURNAL 0x00002000
#define SQLITE_OPEN_SUPER_JOURNAL 0x00004000
#define SQLITE_OPEN_MASTER_JOURNAL 0x00004000
#define SQLITE_OPEN_NOMUTEX 0x00008000
#define SQLITE_OPEN_FULLMUTEX 0x00010000
#define SQLITE_OPEN_SHAREDCACHE 0x00020000
#define SQLITE_OPEN_PRIVATECACHE 0x00040000
#define SQLITE_OPEN_WAL 0x00080000
#define SQLITE_OPEN_NOFOLLOW 0x01000000
#define SQLITE_OPEN_EXRESCODE 0x02000000

/* Device characteristics flags for sqlite3_io_methods::xDeviceCharacteristics(). */
#define SQLITE_IOCAP_ATOMIC 0x00000001
#define SQLITE_IOCAP_ATOMIC512 0x00000002
#define SQLITE_IOCAP_ATOMIC1K 0x00000004
#define SQLITE_IOCAP_ATOMIC2K 0x00000008
#define SQLITE_IOCAP_ATOMIC4K 0x00000010
#define SQLITE_IOCAP_ATOMIC8K 0x00000020
#define SQLITE_IOCAP_ATOMIC16K 0x00000040
#define SQLITE_IOCAP_ATOMIC32K 0x00000080
#define SQLITE_IOCAP_ATOMIC64K 0x00000100
#define SQLITE_IOCAP_SAFE_APPEND 0x00000200
#define SQLITE_IOCAP_SEQUENTIAL 0x00000400
#define SQLITE_IOCAP_UNDELETABLE_WHEN_OPEN 0x00000800
#define SQLITE_IOCAP_POWERSAFE_OVERWRITE 0x00001000
#define SQLITE_IOCAP_IMMUTABLE 0x00002000
#define SQLITE_IOCAP_BATCH_ATOMIC 0x00004000
#define SQLITE_IOCAP_SUBPAGE_READ 0x00008000

/* File locking levels for sqlite3_io_methods::xLock() / xUnlock(). */
#define SQLITE_LOCK_NONE 0
#define SQLITE_LOCK_SHARED 1
#define SQLITE_LOCK_RESERVED 2
#define SQLITE_LOCK_PENDING 3
#define SQLITE_LOCK_EXCLUSIVE 4

/* Synchronization flags for sqlite3_io_methods::xSync(). */
#define SQLITE_SYNC_NORMAL 0x00002
#define SQLITE_SYNC_FULL 0x00003
#define SQLITE_SYNC_DATAONLY 0x00010

/* Access flags for sqlite3_vfs::xAccess(). */
#define SQLITE_ACCESS_EXISTS 0
#define SQLITE_ACCESS_READWRITE 1
#define SQLITE_ACCESS_READ 2

/* Shared memory lock flags for sqlite3_io_methods::xShmLock(). */
#define SQLITE_SHM_UNLOCK 1
#define SQLITE_SHM_LOCK 2
#define SQLITE_SHM_SHARED 4
#define SQLITE_SHM_EXCLUSIVE 8
#define SQLITE_SHM_NLOCK 8

/* Standard file control opcodes for sqlite3_file_control(). */
#define SQLITE_FCNTL_LOCKSTATE 1
#define SQLITE_FCNTL_GET_LOCKPROXYFILE 2
#define SQLITE_FCNTL_SET_LOCKPROXYFILE 3
#define SQLITE_FCNTL_LAST_ERRNO 4
#define SQLITE_FCNTL_SIZE_HINT 5
#define SQLITE_FCNTL_CHUNK_SIZE 6
#define SQLITE_FCNTL_FILE_POINTER 7
#define SQLITE_FCNTL_SYNC_OMITTED 8
#define SQLITE_FCNTL_WIN32_AV_RETRY 9
#define SQLITE_FCNTL_PERSIST_WAL 10
#define SQLITE_FCNTL_OVERWRITE 11
#define SQLITE_FCNTL_VFSNAME 12
#define SQLITE_FCNTL_POWERSAFE_OVERWRITE 13
#define SQLITE_FCNTL_PRAGMA 14
#define SQLITE_FCNTL_BUSYHANDLER 15
#define SQLITE_FCNTL_TEMPFILENAME 16
#define SQLITE_FCNTL_MMAP_SIZE 18
#define SQLITE_FCNTL_TRACE 19
#define SQLITE_FCNTL_HAS_MOVED 20
#define SQLITE_FCNTL_SYNC 21
#define SQLITE_FCNTL_COMMIT_PHASETWO 22
#define SQLITE_FCNTL_WIN32_SET_HANDLE 23
#define SQLITE_FCNTL_WAL_BLOCK 24
#define SQLITE_FCNTL_ZIPVFS 25
#define SQLITE_FCNTL_RBU 26
#define SQLITE_FCNTL_VFS_POINTER 27
#define SQLITE_FCNTL_JOURNAL_POINTER 28
#define SQLITE_FCNTL_WIN32_GET_HANDLE 29
#define SQLITE_FCNTL_PDB 30
#define SQLITE_FCNTL_BEGIN_ATOMIC_WRITE 31
#define SQLITE_FCNTL_COMMIT_ATOMIC_WRITE 32
#define SQLITE_FCNTL_ROLLBACK_ATOMIC_WRITE 33
#define SQLITE_FCNTL_LOCK_TIMEOUT 34
#define SQLITE_FCNTL_DATA_VERSION 35
#define SQLITE_FCNTL_SIZE_LIMIT 36
#define SQLITE_FCNTL_CKPT_DONE 37
#define SQLITE_FCNTL_RESERVE_BYTES 38
#define SQLITE_FCNTL_CKPT_START 39
#define SQLITE_FCNTL_EXTERNAL_READER 40
#define SQLITE_FCNTL_CKSM_FILE 41
#define SQLITE_FCNTL_RESET_CACHE 42
#define SQLITE_FCNTL_NULL_IO 43
#define SQLITE_FCNTL_BLOCK_ON_CONNECT 44
#define SQLITE_FCNTL_FILESTAT 45

/* Status parameters for sqlite3_status() / sqlite3_status64(). */
#define SQLITE_STATUS_MEMORY_USED 0
#define SQLITE_STATUS_PAGECACHE_USED 1
#define SQLITE_STATUS_PAGECACHE_OVERFLOW 2
#define SQLITE_STATUS_SCRATCH_USED 3
#define SQLITE_STATUS_SCRATCH_OVERFLOW 4
#define SQLITE_STATUS_MALLOC_SIZE 5
#define SQLITE_STATUS_PARSER_STACK 6
#define SQLITE_STATUS_PAGECACHE_SIZE 7
#define SQLITE_STATUS_SCRATCH_SIZE 8
#define SQLITE_STATUS_MALLOC_COUNT 9

/* Database status parameters for sqlite3_db_status(). */
#define SQLITE_DBSTATUS_LOOKASIDE_USED 0
#define SQLITE_DBSTATUS_CACHE_USED 1
#define SQLITE_DBSTATUS_SCHEMA_USED 2
#define SQLITE_DBSTATUS_STMT_USED 3
#define SQLITE_DBSTATUS_LOOKASIDE_HIT 4
#define SQLITE_DBSTATUS_LOOKASIDE_MISS_SIZE 5
#define SQLITE_DBSTATUS_LOOKASIDE_MISS_FULL 6
#define SQLITE_DBSTATUS_CACHE_HIT 7
#define SQLITE_DBSTATUS_CACHE_MISS 8
#define SQLITE_DBSTATUS_CACHE_WRITE 9
#define SQLITE_DBSTATUS_DEFERRED_FKS 10
#define SQLITE_DBSTATUS_CACHE_USED_SHARED 11
#define SQLITE_DBSTATUS_CACHE_SPILL 12
#define SQLITE_DBSTATUS_TEMPBUF_SPILL 13
#define SQLITE_DBSTATUS_MAX 13

/* Prepared statement status parameters for sqlite3_stmt_status(). */
#define SQLITE_STMTSTATUS_FULLSCAN_STEP 1
#define SQLITE_STMTSTATUS_SORT 2
#define SQLITE_STMTSTATUS_AUTOINDEX 3
#define SQLITE_STMTSTATUS_VM_STEP 4
#define SQLITE_STMTSTATUS_REPREPARE 5
#define SQLITE_STMTSTATUS_RUN 6
#define SQLITE_STMTSTATUS_FILTER_MISS 7
#define SQLITE_STMTSTATUS_FILTER_HIT 8
#define SQLITE_STMTSTATUS_MEMUSED 99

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
#define SQLITE_CONFIG_URI 17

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
typedef struct sqlite3_file sqlite3_file;
typedef struct sqlite3_io_methods sqlite3_io_methods;
typedef struct sqlite3_vfs sqlite3_vfs;
typedef const char* sqlite3_filename;
typedef void (*sqlite3_syscall_ptr)(void);

struct sqlite3_file {
  const struct sqlite3_io_methods* pMethods;
};

struct sqlite3_io_methods {
  int iVersion;
  int (*xClose)(sqlite3_file*);
  int (*xRead)(sqlite3_file*, void*, int iAmt, sqlite3_int64 iOfst);
  int (*xWrite)(sqlite3_file*, const void*, int iAmt, sqlite3_int64 iOfst);
  int (*xTruncate)(sqlite3_file*, sqlite3_int64 size);
  int (*xSync)(sqlite3_file*, int flags);
  int (*xFileSize)(sqlite3_file*, sqlite3_int64* pSize);
  int (*xLock)(sqlite3_file*, int);
  int (*xUnlock)(sqlite3_file*, int);
  int (*xCheckReservedLock)(sqlite3_file*, int* pResOut);
  int (*xFileControl)(sqlite3_file*, int op, void* pArg);
  int (*xSectorSize)(sqlite3_file*);
  int (*xDeviceCharacteristics)(sqlite3_file*);
  /* Version 2 methods */
  int (*xShmMap)(sqlite3_file*, int iPg, int pgsz, int, void volatile**);
  int (*xShmLock)(sqlite3_file*, int offset, int n, int flags);
  void (*xShmBarrier)(sqlite3_file*);
  int (*xShmUnmap)(sqlite3_file*, int deleteFlag);
  /* Version 3 methods */
  int (*xFetch)(sqlite3_file*, sqlite3_int64 iOfst, int iAmt, void** pp);
  int (*xUnfetch)(sqlite3_file*, sqlite3_int64 iOfst, void* p);
};

struct sqlite3_vfs {
  int iVersion;
  int szOsFile;
  int mxPathname;
  sqlite3_vfs* pNext;
  const char* zName;
  void* pAppData;
  int (*xOpen)(sqlite3_vfs*, sqlite3_filename zName, sqlite3_file*, int flags, int* pOutFlags);
  int (*xDelete)(sqlite3_vfs*, const char* zName, int syncDir);
  int (*xAccess)(sqlite3_vfs*, const char* zName, int flags, int* pResOut);
  int (*xFullPathname)(sqlite3_vfs*, const char* zName, int nOut, char* zOut);
  void* (*xDlOpen)(sqlite3_vfs*, const char* zFilename);
  void (*xDlError)(sqlite3_vfs*, int nByte, char* zErrMsg);
  void (*(*xDlSym)(sqlite3_vfs*, void*, const char* zSymbol))(void);
  void (*xDlClose)(sqlite3_vfs*, void*);
  int (*xRandomness)(sqlite3_vfs*, int nByte, char* zOut);
  int (*xSleep)(sqlite3_vfs*, int microseconds);
  int (*xCurrentTime)(sqlite3_vfs*, double*);
  int (*xGetLastError)(sqlite3_vfs*, int, char*);
  /* Version 2 methods */
  int (*xCurrentTimeInt64)(sqlite3_vfs*, sqlite3_int64*);
  /* Version 3 methods */
  int (*xSetSystemCall)(sqlite3_vfs*, const char* zName, sqlite3_syscall_ptr);
  sqlite3_syscall_ptr (*xGetSystemCall)(sqlite3_vfs*, const char* zName);
  const char* (*xNextSystemCall)(sqlite3_vfs*, const char* zName);
};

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
SQLITE_API void* sqlite3_trace(sqlite3* db, void (*xTrace)(void*, const char*), void* pArg);
SQLITE_API void* sqlite3_profile(sqlite3* db, void (*xProfile)(void*, const char*, sqlite3_uint64),
                                 void* pArg);
SQLITE_API int sqlite3_trace_v2(sqlite3* db, unsigned uMask,
                                int (*xCallback)(unsigned, void*, void*, void*), void* pCtx);
SQLITE_API int sqlite3_collation_needed(sqlite3* db, void* pArg,
                                        void (*xCallback)(void*, sqlite3*, int eTextRep,
                                                          const char*));
SQLITE_API int sqlite3_collation_needed16(sqlite3* db, void* pArg,
                                          void (*xCallback)(void*, sqlite3*, int eTextRep,
                                                            const void*));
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

/* Column origin metadata (SQLITE_ENABLE_COLUMN_METADATA). */
SQLITE_API const char* sqlite3_column_database_name(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const void* sqlite3_column_database_name16(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const char* sqlite3_column_table_name(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const void* sqlite3_column_table_name16(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const char* sqlite3_column_origin_name(sqlite3_stmt* pStmt, int iCol);
SQLITE_API const void* sqlite3_column_origin_name16(sqlite3_stmt* pStmt, int iCol);
SQLITE_API int sqlite3_table_column_metadata(sqlite3* db, const char* zDbName,
                                             const char* zTableName, const char* zColumnName,
                                             const char** pzDataType, const char** pzCollSeq,
                                             int* pNotNull, int* pPrimaryKey, int* pAutoinc);

/* Driver status, diagnostics, memory limits, and file control. */
SQLITE_API int sqlite3_status(int op, int* pCurrent, int* pHighwater, int resetFlag);
SQLITE_API int sqlite3_status64(int op, sqlite3_int64* pCurrent, sqlite3_int64* pHighwater,
                                int resetFlag);
SQLITE_API int sqlite3_db_status(sqlite3* db, int op, int* pCur, int* pHiwtr, int resetFlg);
SQLITE_API int sqlite3_stmt_status(sqlite3_stmt* pStmt, int op, int resetFlg);
SQLITE_API const char* sqlite3_db_name(sqlite3* db, int N);
SQLITE_API int sqlite3_db_cacheflush(sqlite3* db);
SQLITE_API int sqlite3_db_release_memory(sqlite3* db);
SQLITE_API int sqlite3_release_memory(int N);
SQLITE_API sqlite3_int64 sqlite3_soft_heap_limit64(sqlite3_int64 N);
SQLITE_API sqlite3_int64 sqlite3_hard_heap_limit64(sqlite3_int64 N);
SQLITE_API int sqlite3_error_offset(sqlite3* db);
SQLITE_API int sqlite3_system_errno(sqlite3* db);
SQLITE_API void sqlite3_randomness(int N, void* P);
SQLITE_API int sqlite3_file_control(sqlite3* db, const char* zDbName, int op, void* pArg);
SQLITE_API const char* sqlite3_normalized_sql(sqlite3_stmt* pStmt);
SQLITE_API int sqlite3_value_frombind(sqlite3_value* value);
SQLITE_API int sqlite3_value_nochange(sqlite3_value* value);
SQLITE_API int sqlite3_value_encoding(sqlite3_value* value);

/* URI filename parameter helpers. */
SQLITE_API const char* sqlite3_uri_parameter(sqlite3_filename zFilename, const char* zParam);
SQLITE_API int sqlite3_uri_boolean(sqlite3_filename zFilename, const char* zParam, int bDefault);
SQLITE_API sqlite3_int64 sqlite3_uri_int64(sqlite3_filename zFilename, const char* zParam,
                                           sqlite3_int64 bDefault);
SQLITE_API const char* sqlite3_uri_key(sqlite3_filename zFilename, int N);
SQLITE_API const char* sqlite3_filename_database(sqlite3_filename zFilename);
SQLITE_API const char* sqlite3_filename_journal(sqlite3_filename zFilename);
SQLITE_API const char* sqlite3_filename_wal(sqlite3_filename zFilename);

/* Virtual table configuration opcodes (sqlite3_vtab_config). */
#define SQLITE_VTAB_CONSTRAINT_SUPPORT 1
#define SQLITE_VTAB_INNOCUOUS 2
#define SQLITE_VTAB_DIRECTONLY 3
#define SQLITE_VTAB_USES_ALL_SCHEMAS 4

/* Ownership flags for sqlite3_result_str(). */
#define SQLITE_XFER 1
#define SQLITE_FINISH 2

typedef struct sqlite3_str sqlite3_str;
typedef struct sqlite3_api_routines sqlite3_api_routines;

/* Dynamic extension & auto-extension API. */
SQLITE_API int sqlite3_auto_extension(void (*xEntryPoint)(void));
SQLITE_API int sqlite3_cancel_auto_extension(void (*xEntryPoint)(void));
SQLITE_API void sqlite3_reset_auto_extension(void);

/* Dynamic string builder API (sqlite3_str_*). */
SQLITE_API sqlite3_str* sqlite3_str_new(sqlite3* db);
SQLITE_API char* sqlite3_str_finish(sqlite3_str* str);
SQLITE_API void SQLITE_CDECL sqlite3_str_appendf(sqlite3_str* str, const char* zFormat, ...);
SQLITE_API void sqlite3_str_vappendf(sqlite3_str* str, const char* zFormat, va_list ap);
SQLITE_API void sqlite3_str_append(sqlite3_str* str, const char* zIn, int N);
SQLITE_API void sqlite3_str_appendall(sqlite3_str* str, const char* zIn);
SQLITE_API void sqlite3_str_appendchar(sqlite3_str* str, int N, char C);
SQLITE_API void sqlite3_str_reset(sqlite3_str* str);
SQLITE_API int sqlite3_str_errcode(sqlite3_str* str);
SQLITE_API int sqlite3_str_length(sqlite3_str* str);
SQLITE_API char* sqlite3_str_value(sqlite3_str* str);
SQLITE_API void sqlite3_str_truncate(sqlite3_str* str, int N);
SQLITE_API void sqlite3_str_free(sqlite3_str* str);
SQLITE_API void sqlite3_result_str(sqlite3_context* ctx, sqlite3_str* str, int eOwn);

/* Pointer passing interface. */
SQLITE_API int sqlite3_bind_pointer(sqlite3_stmt* stmt, int idx, void* ptr, const char* zPType,
                                    void (*xDestroy)(void*));
SQLITE_API void sqlite3_result_pointer(sqlite3_context* ctx, void* ptr, const char* zPType,
                                       void (*xDestroy)(void*));
SQLITE_API void* sqlite3_value_pointer(sqlite3_value* val, const char* zPType);

/* Virtual table extension helpers. */
SQLITE_API int SQLITE_CDECL sqlite3_vtab_config(sqlite3* db, int op, ...);
SQLITE_API int sqlite3_vtab_nochange(sqlite3_context* ctx);
SQLITE_API const char* sqlite3_vtab_collation(sqlite3_index_info* pIdxInfo, int iCons);
SQLITE_API int sqlite3_vtab_distinct(sqlite3_index_info* pIdxInfo);
SQLITE_API int sqlite3_vtab_rhs_value(sqlite3_index_info* pIdxInfo, int iCons,
                                      sqlite3_value** ppVal);
SQLITE_API int sqlite3_vtab_in(sqlite3_index_info* pIdxInfo, int iCons, int bHandle);
SQLITE_API int sqlite3_vtab_in_first(sqlite3_value* pVal, sqlite3_value** ppOut);
SQLITE_API int sqlite3_vtab_in_next(sqlite3_value* pVal, sqlite3_value** ppOut);
SQLITE_API int sqlite3_overload_function(sqlite3* db, const char* zFuncName, int nArg);

/* Extension utility & connection client-data helpers. */
SQLITE_API int sqlite3_strglob(const char* zGlob, const char* zStr);
SQLITE_API int sqlite3_strlike(const char* zGlob, const char* zStr, unsigned int cEsc);
SQLITE_API void SQLITE_CDECL sqlite3_log(int iErrCode, const char* zFormat, ...);
SQLITE_API void* sqlite3_get_clientdata(sqlite3* db, const char* zName);
SQLITE_API int sqlite3_set_clientdata(sqlite3* db, const char* zName, void* pData,
                                      void (*xDestroy)(void*));
SQLITE_API int sqlite3_set_errmsg(sqlite3* db, int errcode, const char* zErrMsg);

/* Virtual File System (VFS) registration. */
SQLITE_API sqlite3_vfs* sqlite3_vfs_find(const char* zVfsName);
SQLITE_API int sqlite3_vfs_register(sqlite3_vfs* pVfs, int makeDflt);
SQLITE_API int sqlite3_vfs_unregister(sqlite3_vfs* pVfs);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MODERN_SQLITE_API_SQLITE3_H_ */
