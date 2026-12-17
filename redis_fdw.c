/*-------------------------------------------------------------------------
 *
 *		  foreign-data wrapper for Redis
 *
 * Copyright (c) 2011 - 2025, PostgreSQL Global Development Group
 *
 * This software is released under the PostgreSQL Licence
 *
 * Authors: Dave Page <dpage@pgadmin.org>
 *			Andrew Dunstan <andrew@dunslane.net>
 *
 * IDENTIFICATION
 *		  redis_fdw/redis_fdw.c
 *
 *-------------------------------------------------------------------------
 */

/* Debug mode */
/* #define DEBUG */

#include "postgres.h"
#include <hiredis/hiredis.h>

/* check that we are compiling for the right postgres version */
#if PG_VERSION_NUM < 140000
#error Selected Postgresql version is very old for this branch, try to use some older branch.
#endif

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>


#include "funcapi.h"
#include "access/genam.h"
#include "access/htup_details.h"
#include "access/reloptions.h"
#include "access/sysattr.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/indexing.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_foreign_server.h"
#include "catalog/pg_foreign_table.h"
#include "catalog/pg_user_mapping.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "executor/executor.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#else
#include "commands/explain.h"
#endif
#include "foreign/fdwapi.h"
#include "foreign/foreign.h"
#include "miscadmin.h"
#include "mb/pg_wchar.h"
#include "nodes/pathnodes.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/parsenodes.h"
#include "nodes/pg_list.h"
#include "optimizer/appendinfo.h"
#if PG_VERSION_NUM >= 160000
#include "optimizer/inherit.h"
#endif
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/planmain.h"
#include "optimizer/restrictinfo.h"
#include "parser/parsetree.h"
#include "storage/fd.h"
#include "common/cryptohash.h"
#include "common/hashfn.h"
#include "common/sha2.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "storage/ipc.h"

/*
 * The release (distribution) version, returned by redis_fdw_release() and,
 * on PostgreSQL 18 and later, by pg_get_loaded_modules().  It must equal the
 * "version" in META.json, which CI checks.  The SQL extension version is not
 * kept in C: redis_fdw_version() and redis_fdw_sql_version() read the
 * installed one from pg_extension.
 */
#define REDIS_FDW_RELEASE "3.0.0"

#if PG_VERSION_NUM >= 180000
PG_MODULE_MAGIC_EXT(.name = "redis_fdw", .version = REDIS_FDW_RELEASE);
#else
PG_MODULE_MAGIC;
#endif

#define PROCID_TEXTEQ 67

/*
 * The largest batch_size this FDW will accept.
 *
 * The constraint is not Redis's: a batch is one SET per row, and the protocol
 * limit of 1024*1024 arguments applies to a single command, not to how many
 * commands a pipeline may hold. The constraint is what the executor spends on
 * a batch before it knows how many rows the statement has. For every INSERT
 * against a table that batches, nodeModifyTable.c allocates two arrays of
 * ri_BatchSize tuple-slot pointers as soon as the first row arrives, however
 * few rows follow: batch_size 100000000 is 1.6GB of address space for a
 * one-row insert, and anything from MaxAllocSize/8 (134217728) up asks palloc
 * for more than it will give, failing with "invalid memory alloc request
 * size" - an error naming neither batch_size nor the statement that set it.
 *
 * 10000 is chosen for what a pipelined round trip can usefully carry rather
 * than for what fits: the gain over 1000 is already within measurement noise,
 * while the cost scales linearly in the slot arrays, in hiredis's output
 * buffer, which holds the whole batch before any of it is flushed, and in the
 * replies, which are all materialized before any is examined. At the bound
 * that is 160kB of slot pointers per INSERT statement.
 *
 * postgres_fdw clamps instead of rejecting, at PQ_QUERY_PARAM_MAX_LIMIT
 * divided by the parameters per row, because its limit is a protocol limit on
 * bind parameters it discovers only once it knows the row shape. This FDW's
 * limit is a constant, so it can be checked when the option is set, which
 * complains at CREATE/ALTER time rather than on somebody's first insert.
 */
#define REDIS_MAX_BATCH_SIZE 10000

/*
 * Describes the valid options for objects that use this wrapper.
 */
struct RedisFdwOption
{
	const char *optname;
	Oid			optcontext;		/* Oid of catalog in which option may appear */
};

/*
 * Valid options for redis_fdw.
 *
 */
static struct RedisFdwOption valid_options[] =
{
	/* Connection options */
	{"address", ForeignServerRelationId},
	{"port", ForeignServerRelationId},
	{"username", UserMappingRelationId},
	{"password", UserMappingRelationId},

	/* table options */
	{"database", ForeignTableRelationId},
	{"singleton_key", ForeignTableRelationId},
	{"tablekeyprefix", ForeignTableRelationId},
	{"tablekeyset", ForeignTableRelationId},
	{"tabletype", ForeignTableRelationId},

	/* rows per pipelined INSERT round trip; a table's overrides its server's */
	{"batch_size", ForeignServerRelationId},
	{"batch_size", ForeignTableRelationId},

	/* return each listed key at most once; a table's overrides its server's */
	{"dedup", ForeignServerRelationId},
	{"dedup", ForeignTableRelationId},

	/*
	 * Redis text is already in the database encoding, so pass it through
	 * unconverted (the default is to convert to and from UTF-8); table wins
	 */
	{"use_database_encoding", ForeignServerRelationId},
	{"use_database_encoding", ForeignTableRelationId},

	/* Sentinel */
	{NULL, InvalidOid}
};

typedef enum
{
	PG_REDIS_SCALAR_TABLE = 0,
	PG_REDIS_HASH_TABLE,
	PG_REDIS_LIST_TABLE,
	PG_REDIS_SET_TABLE,
	PG_REDIS_ZSET_TABLE,
	PG_REDIS_GEO_TABLE
} redis_table_type;

/*
 * Column type categories for efficient data extraction.
 * REDIS_VAL_TEXT and REDIS_VAL_BYTEA can use VARDATA_ANY directly.
 * REDIS_VAL_OTHER requires OutputFunctionCall conversion.
 */
typedef enum
{
	REDIS_VAL_OTHER = 0,		/* use OutputFunctionCall */
	REDIS_VAL_TEXT,				/* text/varchar - use VARDATA_ANY */
	REDIS_VAL_BYTEA				/* bytea - use VARDATA_ANY */
} redis_val_type;

typedef struct redisTableOptions
{
	char	   *address;
	int			port;
	char	   *username;
	char	   *password;
	int			database;
	char	   *keyprefix;
	char	   *keyset;
	char	   *singleton_key;
	redis_table_type table_type;
	bool		geo_ewkt;		/* geo shape: (text, text) EWKT point vs
								 * (text, double precision, double
								 * precision) lat/long */
	int			batch_size;		/* rows per batched INSERT, 1 = no batching */
	int			dedup;			/* dedup option: -1 unset, 0 off, 1 on */
	int			convert_utf8;	/* -1 unset (then 1), 0 off, 1 on; the
								 * inverse of use_database_encoding */
} redisTableOptions;

typedef struct
{
	char	   *svr_address;
	int			svr_port;
	char	   *svr_password;
	int			svr_database;
} RedisFdwPlanState;

/*
 * FDW-specific information for ForeignScanState.fdw_state.
 */

typedef struct RedisFdwExecutionState
{
	AttInMetadata *attinmeta;
	redisContext *context;

	/*
	 * reply is what the scan iterates over; owned_reply is what has to be
	 * handed back to hiredis. They are the same object for a singleton key,
	 * but a cursor scan replies with [cursor, [keys...]] and only the second
	 * element is iterated, so reply points into owned_reply there. Always
	 * free owned_reply - freeing reply would ask hiredis to release a subtree
	 * its parent still points at, and would leak the parent.
	 */
	redisReply *reply;
	redisReply *owned_reply;

	/*
	 * A geo table's positions: GEOPOS's reply for the members in reply, one
	 * entry per member, in the same order. Owned like owned_reply.
	 */
	redisReply *geo_positions;
	long long	row;
	char	   *address;
	int			port;
	char	   *password;
	int			database;
	char	   *keyprefix;
	size_t		keyprefix_len;
	char	   *keyset;
	char	   *qual_value;
	char	   *singleton_key;
	redis_table_type table_type;
	bool		geo_ewkt;
	char	   *cursor_search_string;
	char	   *cursor_id;
	MemoryContext mctxt;
	redisReply **prefetch;		/* value replies for a window of the current
								 * batch of keys, fetched in one pipelined
								 * round trip; entry i belongs to
								 * reply->element[prefetch_base + i], or
								 * entry 0 to a pushed-down key */
	long long	prefetch_n;		/* number of entries in prefetch */
	long long	prefetch_base;	/* index of the window's first key */
	long long	prefetch_window;	/* keys to fetch in the next window */
	MemoryContextCallback reset_cb; /* frees the replies above if the scan
									 * never reaches redisEndForeignScan */
	redis_val_type *val_types;	/* column value type categories */
	int			natts;			/* number of attributes */
	TupleDesc	tupdesc;		/* cached tuple descriptor */
	Oid			array_elem_type;	/* element type if value column is array */
	Oid			scores_elem_type;	/* element type of the scores column */
	bool		with_scores;	/* non-singleton zset table has a 3rd
								 * (scores array) column */
	bool		dedup;			/* drop keys a SCAN/SSCAN lists again */
	bool		convert_utf8;	/* Redis text is UTF-8: convert it */
	bool		repeated;		/* test_repeat_scan has gone round again */
	MemoryContext dedup_cxt;	/* holds seen_keys; NULL unless dedup */
	HTAB	   *seen_keys;		/* RedisSeenKey of every key listed so far */
} RedisFdwExecutionState;

/*
 * A key a dedup scan has already listed, compared by its bytes: a Redis key
 * may contain NUL, so two keys equal as C strings can differ. The bytes are
 * copied into the scan's dedup_cxt, since the reply they came from is freed
 * when the next batch arrives.
 */
typedef struct RedisSeenKey
{
	const char *data;
	size_t		len;
} RedisSeenKey;

typedef struct RedisFdwModifyState
{
	redisContext *context;
	char	   *address;
	int			port;
	char	   *password;
	int			database;
	char	   *keyprefix;
	size_t		keyprefix_len;
	char	   *keyset;
	char	   *qual_value;
	char	   *singleton_key;
	size_t		singleton_key_len;
	Relation	rel;
	redis_table_type table_type;
	bool		geo_ewkt;
	List	   *target_attrs;
	int		   *targetDims;
	int			p_nums;
	int			keyAttno;
	Oid			array_elem_type;
	bool		with_scores;	/* non-singleton zset table with a 3rd
								 * scores-array column */
	Oid			scores_elem_type;	/* element type of that scores array */
	int			scores_pidx;	/* its index in p_flinfo/val_types, or -1 */
	FmgrInfo   *p_flinfo;
	redis_val_type *val_types;	/* column value type categories */
	int			batch_size;		/* batch_size option, 1 if unset */
	bool		convert_utf8;	/* Redis text is UTF-8: convert it */
} RedisFdwModifyState;

/* initial cursor */
#define ZERO "0"

/*
 * How much of the keyspace each SCAN/SSCAN call covers. COUNT bounds the
 * buckets Redis visits per call, not the keys it returns, so a sparse MATCH
 * over a large database pays a whole round trip to look at COUNT buckets and
 * often comes back with almost nothing. The cost of a scan is therefore the
 * number of calls, and COUNT is what divides it.
 *
 * Measured on Valkey 8.1.1 over a 200,000-key database, walking the cursor to
 * completion with a MATCH that one key satisfies:
 *
 *		COUNT     calls   total     worst single call
 *		  1000      200    398ms                 2ms
 *		  5000       40     88ms                   -
 *		 10000       20     47ms                   -
 *		 20000       10     24ms                 2ms
 *		 50000        4     11ms                 2ms
 *		100000        2      7ms                 3ms
 *
 * A dense MATCH over the same database went from 658ms at 1000 to 101ms at
 * 20000. The curve does not flatten, because what is being saved is round
 * trips - but the reply does grow with COUNT, and in the dense case it holds
 * every matched key of the batch: about 20,000 key names here, against
 * 100,000 at COUNT 100000. 20000 buys most of the improvement while keeping
 * that reply around a megabyte and the per-call stall where it already was.
 *
 * Raising this reduces the number of SCAN batch boundaries, which is what the
 * truncation test in joins_and_cursors needs in order to trigger at all - see
 * the comment there before changing it again.
 */
#define COUNT " COUNT 20000"

/*
 * A scan fetches values a window of keys at a time. The window starts at one
 * key, so that a query which stops at its first row (LIMIT 1, EXISTS) sends
 * what it always did, and quadruples up to the size of a SCAN batch.
 */
#define PREFETCH_WINDOW_MIN 1
#define PREFETCH_WINDOW_MAX 1024

/*
 * ... and the window holds every reply of it at once, so a key count is only
 * half a bound. 1,024 keys is nothing for scalar values of a few bytes, and
 * gigabytes for collections of a few MB - none of it charged to work_mem or
 * visible in EXPLAIN. Measured here on 2,000 list keys of ~100 KB, a scan took
 * the backend's peak RSS from 22 MB to 134 MB.
 *
 * So the window also stops growing once the bytes it would hold exceed this
 * budget. What that costs is round trips - the window is what turns one round
 * trip per row into one per window - and at 4 MB it costs none of them until
 * the values are large:
 *
 *	value size   steady window   bytes held   round trips per 1,000 rows
 *	 a few bytes          1024        75 KB                          1.0
 *	        1 KB          1024       1.07 MB                         1.0
 *	        4 KB          1006       4.00 MB                         1.0
 *	       16 KB           254       3.99 MB                         3.9
 *	      100 KB            40       3.91 MB                        25.0
 *	        1 MB             3       3.00 MB                       333.3
 *	        4 MB             1       4.00 MB                     1,000.0
 *
 * 4 MB keeps essentially the whole 1,024-key window for everything up to a
 * 4 KB value, which is the common case and where all of the speed came from;
 * puts 100 KB values in the low tens, still a 40x cut in round trips against
 * fetching one at a time; and gives a multi-MB value a window of one, which is
 * the only sane answer. It is also the right order of magnitude against the
 * other thing a scan already holds: the reply to a SCAN at COUNT 20000 is
 * about a megabyte of key names (see COUNT above), so at this budget the
 * window no longer dominates a scan's memory.
 *
 * A constant rather than an option, on the same YAGNI grounds as COUNT. It
 * bounds memory the user cannot see from SQL in the first place, so there is
 * nothing to tune against until a workload turns up that argues for a
 * different number.
 */
#define PREFETCH_BYTE_BUDGET (4 * 1024 * 1024)

/*
 * Prefix for the staging key an UPDATE of a set, list, hash or zset row
 * rebuilds into before swapping it in with RENAME (see
 * redisExecForeignUpdate).  The backend pid is folded into the key (built at
 * the use site) so concurrent updates of the same row use different staging
 * keys rather than racing to reuse one.
 *
 * The prefix goes in front rather than behind the real key name so it can
 * never satisfy a tablekeyprefix- or tablekeyset-restricted scan for that
 * key.  It is not hidden from a plain, unrestricted scan: a table with
 * neither option walks the whole keyspace with SCAN, and the staging key is
 * a real key of the table's type, so such a scan can return it as a row for
 * the moment it exists.
 */
#define REBUILD_PREFIX "\x01redis_fdw_zset_rebuild\x01"

/*
 * Connection cache structures
 */
#define REDIS_CONN_CACHE_SIZE 32

/*
 * The username and password go into the key as a SHA-256 digest, not as
 * text: copied into fixed-size fields they would be truncated, and two user
 * mappings that differed only past that point would share an entry - and the
 * second be handed the connection the first's password opened. A digest
 * takes the whole of both, in fixed space, and a collision cannot be found.
 * The address needs no such treatment: no host name that can be connected to
 * is longer than 253 bytes.
 */
typedef struct RedisConnCacheKey
{
	char		address[256];
	int			port;
	int			database;
	uint8		credentials[PG_SHA256_DIGEST_LENGTH];
} RedisConnCacheKey;

typedef struct RedisConnCacheEntry
{
	RedisConnCacheKey key;		/* Must be first for hash lookup */
	redisContext *context;
	bool		used_in_xact;	/* checked out in the current transaction */
	bool		invalidated;	/* discard at end of transaction */
	bool		unproven;		/* checked out with no round trip, and no
								 * reply read since: see redis_get_reply */
	StringInfo	replay;			/* while unproven, every command appended
								 * since checkout, formatted; in
								 * TopTransactionContext */

	/*
	 * What the connection was opened with, for redis_get_reply to open it
	 * again: the key holds only a digest of them. In CacheMemoryContext;
	 * NULL when not given.
	 */
	char	   *username;
	char	   *password;
} RedisConnCacheEntry;

/* Connection cache - shared within backend */
static HTAB *RedisConnCache = NULL;
static bool RedisConnCacheInitialized = false;

/*
 * Connections discarded because their socket failed. Freeing one at the point
 * of discard would leave a concurrent holder with a dangling pointer -- two
 * scans in one query can share a cache entry -- so the redisFree is deferred
 * to end of transaction, by which time no executor state holds a reference.
 */
static List *RedisDeadContexts = NIL;

/* How many entries are unproven, so redis_get_reply can skip the lookup */
static int	RedisUnprovenCount = 0;

/*
 * redis_fdw.skip_connection_check, for the regression tests only: accept a
 * cached connection on checkout without polling it. A close the check would
 * have seen then looks exactly like one that had not yet arrived - the case
 * the check cannot see, which otherwise only a race can reproduce.
 */
static bool redis_skip_connection_check = false;

/*
 * redis_fdw.test_repeat_scan, for the regression tests only: when a
 * key-listing scan first reaches cursor 0, go round the keyspace once more,
 * so every key is listed twice. SCAN and SSCAN repeat keys for real only
 * while the server's hash table resizes mid-scan, which a test can't arrange.
 */
static bool redis_test_repeat_scan = false;

/*
 * SQL functions
 */
extern Datum redis_fdw_handler(PG_FUNCTION_ARGS);
extern Datum redis_fdw_validator(PG_FUNCTION_ARGS);
extern Datum redis_fdw_version(PG_FUNCTION_ARGS);
extern Datum redis_fdw_hiredis_version(PG_FUNCTION_ARGS);
extern Datum redis_fdw_sql_version(PG_FUNCTION_ARGS);
extern Datum redis_fdw_release(PG_FUNCTION_ARGS);

PG_FUNCTION_INFO_V1(redis_fdw_handler);
PG_FUNCTION_INFO_V1(redis_fdw_validator);
PG_FUNCTION_INFO_V1(redis_fdw_version);
PG_FUNCTION_INFO_V1(redis_fdw_hiredis_version);
PG_FUNCTION_INFO_V1(redis_fdw_sql_version);
PG_FUNCTION_INFO_V1(redis_fdw_release);

/*
 * FDW callback routines
 */
static void redisGetForeignRelSize(PlannerInfo *root,
					   RelOptInfo *baserel,
					   Oid foreigntableid);
static void redisGetForeignPaths(PlannerInfo *root,
					 RelOptInfo *baserel,
					 Oid foreigntableid);
static ForeignScan *redisGetForeignPlan(PlannerInfo *root,
					RelOptInfo *baserel,
					Oid foreigntableid,
					ForeignPath *best_path,
					List *tlist,
					List *scan_clauses,
					Plan *outer_plan);

static void redisExplainForeignScan(ForeignScanState *node, ExplainState *es);
static void redisBeginForeignScan(ForeignScanState *node, int eflags);
static TupleTableSlot *redisIterateForeignScan(ForeignScanState *node);
static inline TupleTableSlot *redisIterateForeignScanMulti(ForeignScanState *node);
static inline TupleTableSlot *redisIterateForeignScanSingleton(ForeignScanState *node);
static void redisReScanForeignScan(ForeignScanState *node);
static void redisEndForeignScan(ForeignScanState *node);
static void redis_start_scan(RedisFdwExecutionState *festate);
static char *redis_next_cursor(RedisFdwExecutionState *festate,
							   redisReply *cursor);
static void redis_reset_seen_keys(RedisFdwExecutionState *festate);
static void redis_dedup_batch(RedisFdwExecutionState *festate);
static bool redis_key_restricted(RelOptInfo *baserel, Oid foreigntableid);
static bool redis_pushdown_collation_ok(Oid collid);
static int	redis_append_value_command(RedisFdwExecutionState *festate,
									   const char *key, size_t key_len);
static void redis_prefetch_values(RedisFdwExecutionState *festate);
static size_t redis_reply_size(const redisReply *reply);
static void redis_bound_prefetch_window(RedisFdwExecutionState *festate,
										redisReply **values, long long n);
static bool redis_value_reply_skippable(redisReply *reply);
static void redis_check_value_reply(redisReply *reply, const char *key,
									bool convert);
static void redis_free_prefetch(RedisFdwExecutionState *festate);
static void redis_scan_reset_callback(void *arg);


static List *redisPlanForeignModify(PlannerInfo *root,
					   ModifyTable *plan,
					   Index resultRelation,
					   int subplan_index);

static void redisBeginForeignModify(ModifyTableState *mtstate,
						ResultRelInfo *rinfo,
						List *fdw_private,
						int subplan_index,
						int eflags);

static TupleTableSlot *redisExecForeignInsert(EState *estate,
					   ResultRelInfo *rinfo,
					   TupleTableSlot *slot,
					   TupleTableSlot *planSlot);
static int	redisGetForeignModifyBatchSize(ResultRelInfo *rinfo);
static TupleTableSlot **redisExecForeignBatchInsert(EState *estate,
													ResultRelInfo *rinfo,
													TupleTableSlot **slots,
													TupleTableSlot **planSlots,
													int *numSlots);

static void redisEndForeignModify(EState *estate,
								  ResultRelInfo *rinfo);

static void redisAddForeignUpdateTargets(PlannerInfo *root,
										 Index rtindex,
										 RangeTblEntry *target_rte,
										 Relation target_relation);

static TupleTableSlot *redisExecForeignDelete(EState *estate,
					   ResultRelInfo *rinfo,
					   TupleTableSlot *slot,
					   TupleTableSlot *planSlot);

static TupleTableSlot *redisExecForeignUpdate(EState *estate,
					   ResultRelInfo *rinfo,
					   TupleTableSlot *slot,
					   TupleTableSlot *planSlot);

/*
 * Helper functions
 */
static bool redisIsValidOption(const char *option, Oid context);
static void redisGetOptions(Oid foreigntableid, redisTableOptions *options);
static void redisGetQual(Node *node, TupleDesc tupdesc, PlanState *planstate,
						 char **key, char **value, bool *pushdown);
static bool redis_depends_on_row(Node *node, void *context);
static char *redis_escape_glob(const char *str);

/*
 * Allowed-reply-type mask for check_reply. Every caller states the type(s)
 * the command it issued is contracted to return, so that a reply which is
 * well-formed but of the wrong shape is rejected before anything indexes
 * into it. RTYPE_ANY is for genuinely unconstrained replies - not for
 * "we don't read this one yet", since the reply a caller ignores today is
 * the one it dereferences tomorrow.
 */
#define RTYPE(t)	(1 << (t))
#define RTYPE_ANY	0

static char *redis_array_to_text(redisReply *reply, int offset, int stride,
								 bool convert);
static Datum process_redis_array(redisReply *reply, Oid elem_type,
								 int offset, int stride, bool convert);
static void check_reply(redisReply *reply, redisContext *context,
						int allowed, int error_code, const char *message,
						const char *arg);
static redisReply *redis_command_impl(redisContext *context,
						const char *cmd, size_t cmd_len,
						const char *key, size_t key_len,
						const char *extra_arg, size_t extra_len,
						const char *data, size_t data_len);
static redisReply *redis_command1_impl(redisContext *context,
						const char *cmd, size_t cmd_len,
						const char *arg1, size_t arg1_len);
static redisReply *redis_command2_impl(redisContext *context,
						const char *cmd, size_t cmd_len,
						const char *arg1, size_t arg1_len,
						const char *arg2, size_t arg2_len);
#define redis_command1(ctx, cmd, arg1, arg1_len) \
	redis_command1_impl(ctx, cmd, sizeof(cmd) - 1, arg1, arg1_len)
#define redis_command2(ctx, cmd, arg1, arg1_len, arg2, arg2_len) \
	redis_command2_impl(ctx, cmd, sizeof(cmd) - 1, arg1, arg1_len, arg2, arg2_len)
static inline redis_val_type classify_type(Oid typid);
static char *redis_text_in(char *s, int len, bool convert);
static char *redis_text_out(char *s, int len, bool convert);
static char *redis_output_string(FmgrInfo *flinfo, Datum datum, bool convert);
static const char *redis_message_text(const char *s, bool convert);
static inline bool redis_zset_has_scores_column(redis_table_type table_type,
									const char *singleton_key, int natts);
static void get_datum_as_string(Datum datum, redis_val_type valtype, bool convert,
						FmgrInfo *flinfo, const char **data, size_t *len);
static void redis_geo_fill_missing_coords(redisContext *context,
						RedisFdwModifyState *fmstate,
						const char *member_data, size_t member_len,
						char *keyval,
						const char **lat, size_t *lat_len,
						const char **lon, size_t *lon_len);
static char *redis_format_ewkt_point(const char *long_str, const char *lat_str);
static void redis_fetch_geo_positions(RedisFdwExecutionState *festate);
static void redis_parse_ewkt_point(const char *text,
								   const char **lon, size_t *lon_len,
								   const char **lat, size_t *lat_len);
static void redis_check_geo_coords(const char *lon, size_t lon_len,
								   const char *lat, size_t lat_len);

/* Connection cache functions */
static void redis_conn_cache_init(void);
static void redis_conn_cache_cleanup(int code, Datum arg);
static void redis_conn_cache_invalidate_callback(Datum arg, int cacheid, uint32 hashvalue);
static void redis_build_cache_key(RedisConnCacheKey *key, redisTableOptions *options);
static bool redis_validate_connection(redisContext *context);
static redisReply *redis_authenticate(redisContext *context,
						const char *username, const char *password);
static redisContext *redis_get_connection(redisTableOptions *options);
static RedisConnCacheEntry *redis_find_cache_entry(redisContext *context);
static void redis_forget_entry(RedisConnCacheEntry *entry);
static void redis_hash_credentials(uint8 *digest, const char *username,
								   const char *password);
static redisContext *redis_open_connection(redisTableOptions *options,
										   char **err);
static void redis_defer_free(redisContext *context);
static bool redis_start_session(redisContext *context, const char *username,
								const char *password, int database,
								char **session_err);
static void redis_set_unproven(RedisConnCacheEntry *entry, bool unproven);
static RedisConnCacheEntry *redis_unproven_entry(redisContext *context);
static int	redis_append(redisContext *context, const char *format,...);
static int	redis_append_argv(redisContext *context, int argc,
							  const char **argv, const size_t *argvlen);
static int	redis_get_reply(redisContext *context, void **reply);
static void *redis_exec(redisContext *context, const char *format,...);
static void *redis_exec_argv(redisContext *context, int argc,
							 const char **argv, const size_t *argvlen);
static void redis_discard_connection(redisContext *context);
static void redis_conn_cache_end_xact(void);
static void redis_xact_callback(XactEvent event, void *arg);

/*
 * Name we will use for the junk attribute that holds the redis key
 * for update and delete operations.
 */
#define REDISMODKEYNAME "__redis_mod_key_name"

/*
 * redis_fdw_handler
 *		Foreign-data wrapper handler function: return a struct with pointers
 *		to my callback routines.
 */
Datum
redis_fdw_handler(PG_FUNCTION_ARGS)
{
	FdwRoutine *fdwroutine = makeNode(FdwRoutine);

#ifdef DEBUG
	elog(NOTICE, "redis_fdw_handler");
#endif

	fdwroutine->GetForeignRelSize = redisGetForeignRelSize;
	fdwroutine->GetForeignPaths = redisGetForeignPaths;
	fdwroutine->GetForeignPlan = redisGetForeignPlan;
	/* can't ANALYSE redis */
	fdwroutine->AnalyzeForeignTable = NULL;
	fdwroutine->ExplainForeignScan = redisExplainForeignScan;
	fdwroutine->BeginForeignScan = redisBeginForeignScan;
	fdwroutine->IterateForeignScan = redisIterateForeignScan;
	fdwroutine->ReScanForeignScan = redisReScanForeignScan;
	fdwroutine->EndForeignScan = redisEndForeignScan;

	fdwroutine->PlanForeignModify = redisPlanForeignModify;		/* I U D */
	fdwroutine->BeginForeignModify = redisBeginForeignModify;	/* I U D */
	fdwroutine->ExecForeignInsert = redisExecForeignInsert;		/* I */
	fdwroutine->GetForeignModifyBatchSize = redisGetForeignModifyBatchSize;	/* I */
	fdwroutine->ExecForeignBatchInsert = redisExecForeignBatchInsert;	/* I */
	fdwroutine->EndForeignModify = redisEndForeignModify;		/* I U D */

	fdwroutine->ExecForeignUpdate = redisExecForeignUpdate;		/* U */
	fdwroutine->ExecForeignDelete = redisExecForeignDelete;		/* D */
	fdwroutine->AddForeignUpdateTargets = redisAddForeignUpdateTargets; /* U D */

	PG_RETURN_POINTER(fdwroutine);
}

/*
 * redis_conn_cache_init
 *		Initialize the connection cache hash table.
 */
static void
redis_conn_cache_init(void)
{
	HASHCTL		hash_ctl;

	if (RedisConnCacheInitialized)
		return;

	memset(&hash_ctl, 0, sizeof(hash_ctl));
	hash_ctl.keysize = sizeof(RedisConnCacheKey);
	hash_ctl.entrysize = sizeof(RedisConnCacheEntry);
	hash_ctl.hcxt = CacheMemoryContext;

	RedisConnCache = hash_create("redis_fdw connection cache",
								 REDIS_CONN_CACHE_SIZE,
								 &hash_ctl,
								 HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	on_proc_exit(redis_conn_cache_cleanup, 0);

	RedisConnCacheInitialized = true;
}

/*
 * redis_conn_cache_cleanup
 *		Clean up all cached connections on backend exit.
 */
static void
redis_conn_cache_cleanup(int code, Datum arg)
{
	ListCell   *lc;

	if (RedisConnCacheInitialized && RedisConnCache)
	{
		HASH_SEQ_STATUS scan;
		RedisConnCacheEntry *entry;

		hash_seq_init(&scan, RedisConnCache);
		while ((entry = hash_seq_search(&scan)) != NULL)
		{
			if (entry->context)
			{
				redisFree(entry->context);
				entry->context = NULL;
			}
		}
	}

	foreach(lc, RedisDeadContexts)
		redisFree((redisContext *) lfirst(lc));

	RedisDeadContexts = NIL;
}

/*
 * redis_conn_cache_invalidate_callback
 *		Syscache callback for FOREIGNSERVEROID/USERMAPPINGOID.
 *
 *		This is not what makes an option change take effect. The cache is
 *		keyed by the connection option values themselves, so an ALTER SERVER
 *		or ALTER USER MAPPING that changes any of them produces a different
 *		key: the next lookup misses and connects to the new target whether
 *		or not this callback ran. Correctness does not depend on it.
 *
 *		What it does is reclaim the superseded entry. Without it the old key
 *		keeps its context - and its socket - for the life of the backend,
 *		because nothing will ever look that key up again. Marking every
 *		entry invalidated is blunt, and it fires for changes to any foreign
 *		server or user mapping in the database, including those belonging to
 *		other FDWs; that is acceptable only because this cache is
 *		per-backend, small, and cheap to repopulate.
 *
 *		An entry in use in the current transaction is not disturbed here -
 *		redis_conn_cache_end_xact() drops it at end of transaction.
 */
static void
redis_conn_cache_invalidate_callback(Datum arg, int cacheid, uint32 hashvalue)
{
	HASH_SEQ_STATUS scan;
	RedisConnCacheEntry *entry;

	if (!RedisConnCacheInitialized || !RedisConnCache)
		return;

	hash_seq_init(&scan, RedisConnCache);
	while ((entry = hash_seq_search(&scan)) != NULL)
		entry->invalidated = true;
}

/*
 * redis_conn_cache_end_xact
 *		End-of-transaction cleanup for the connection cache.
 *
 *		Cached connections are held for the duration of a transaction, so this
 *		is where they are released: clear the per-transaction mark on every
 *		entry, drop any entry a syscache invalidation marked stale, and free
 *		the contexts discarded during the transaction.
 *
 *		Entries are left in the hash with a NULL context rather than removed,
 *		as postgres_fdw does; the key is small and will very likely be reused.
 */
static void
redis_conn_cache_end_xact(void)
{
	ListCell   *lc;

	if (RedisConnCacheInitialized && RedisConnCache)
	{
		HASH_SEQ_STATUS scan;
		RedisConnCacheEntry *entry;

		hash_seq_init(&scan, RedisConnCache);
		while ((entry = hash_seq_search(&scan)) != NULL)
		{
			entry->used_in_xact = false;
			entry->unproven = false;
			entry->replay = NULL;	/* TopTransactionContext is going */

			if (entry->invalidated && entry->context)
			{
				redisFree(entry->context);
				entry->context = NULL;
				entry->invalidated = false;
			}
		}
	}

	RedisUnprovenCount = 0;

	foreach(lc, RedisDeadContexts)
		redisFree((redisContext *) lfirst(lc));

	list_free(RedisDeadContexts);
	RedisDeadContexts = NIL;
}

/*
 * redis_xact_callback
 *		Transaction callback: the executor End nodes do not run when a
 *		statement aborts, so end of transaction is the only point at which
 *		connection cleanup is guaranteed to happen on both the success and the
 *		failure path. This mirrors postgres_fdw's pgfdw_xact_callback.
 *
 *		No subtransaction callback is needed: nothing is released at
 *		subtransaction boundaries, so a subtransaction abort has nothing to
 *		reconcile.
 */
static void
redis_xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_ABORT:
		case XACT_EVENT_PREPARE:
		case XACT_EVENT_PARALLEL_COMMIT:
		case XACT_EVENT_PARALLEL_ABORT:
			redis_conn_cache_end_xact();
			break;
		default:
			break;
	}
}

/*
 * _PG_init
 *		Module load callback: register for invalidation of cached
 *		connections when a foreign server or user mapping changes.
 */
void
_PG_init(void)
{
	CacheRegisterSyscacheCallback(FOREIGNSERVEROID,
								   redis_conn_cache_invalidate_callback,
								   (Datum) 0);
	CacheRegisterSyscacheCallback(USERMAPPINGOID,
								   redis_conn_cache_invalidate_callback,
								   (Datum) 0);

	RegisterXactCallback(redis_xact_callback, NULL);

	DefineCustomBoolVariable("redis_fdw.skip_connection_check",
							 "Accept cached connections without checking them. For testing only.",
							 NULL,
							 &redis_skip_connection_check,
							 false,
							 PGC_SUSET,
							 GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("redis_fdw.test_repeat_scan",
							 "List every key twice in a key-listing scan. For testing only.",
							 NULL,
							 &redis_test_repeat_scan,
							 false,
							 PGC_SUSET,
							 GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE,
							 NULL, NULL, NULL);

#if PG_VERSION_NUM >= 150000
	MarkGUCPrefixReserved("redis_fdw");
#endif
}

/*
 * redis_build_cache_key
 *		Build a cache key from connection options.
 */
static void
redis_build_cache_key(RedisConnCacheKey *key, redisTableOptions *options)
{
	memset(key, 0, sizeof(RedisConnCacheKey));

	if (options->address)
		strlcpy(key->address, options->address, sizeof(key->address));
	else
		strlcpy(key->address, "127.0.0.1", sizeof(key->address));

	key->port = options->port ? options->port : 6379;

	key->database = options->database;

	redis_hash_credentials(key->credentials, options->username,
						   options->password);
}

/*
 * redis_hash_credentials
 *		SHA-256 of a username and password, for the connection cache key.
 *
 *		Each value is hashed as a presence byte, then its length and bytes,
 *		so that no two different pairs give the same input: not "ab" and "c"
 *		against "a" and "bc", nor a missing password against an empty one,
 *		which is still sent.
 */
static void
redis_hash_credentials(uint8 *digest, const char *username,
					   const char *password)
{
	const char *values[2] = {username, password};
	pg_cryptohash_ctx *ctx;
	bool		ok;

	ctx = pg_cryptohash_create(PG_SHA256);
	ok = ctx != NULL && pg_cryptohash_init(ctx) == 0;

	for (int i = 0; ok && i < 2; i++)
	{
		uint8		present = values[i] != NULL;
		uint32		len = present ? (uint32) strlen(values[i]) : 0;

		ok = pg_cryptohash_update(ctx, &present, sizeof(present)) == 0 &&
			pg_cryptohash_update(ctx, (const uint8 *) &len, sizeof(len)) == 0 &&
			(len == 0 ||
			 pg_cryptohash_update(ctx, (const uint8 *) values[i], len) == 0);
	}

	ok = ok && pg_cryptohash_final(ctx, digest, PG_SHA256_DIGEST_LENGTH) == 0;

	pg_cryptohash_free(ctx);

	if (!ok)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_ESTABLISH_CONNECTION),
				 errmsg("could not hash the Redis connection credentials")));
}

/*
 * redis_validate_connection
 *		Check, without a round trip, that a cached connection can be used.
 *
 *		An idle connection has nothing to read: Redis only ever answers a
 *		command. So the socket is polled, with no wait, and the connection is
 *		usable when it is not readable. Readable means either the server has
 *		closed it - a restart, or its idle timeout - or a reply is waiting
 *		that nobody read, which the next command would take for its own; a
 *		reply already buffered by hiredis is the same. In every such case
 *		the caller reconnects.
 *
 *		This replaces a PING that cost one network round trip on the first
 *		checkout in every transaction - every statement, in autocommit. It
 *		cannot see a close that has not reached this host yet, which the PING
 *		would have failed on in place of the first real command; so the
 *		connection is marked unproven, and redis_get_reply resends that first
 *		command on the connection reopened. Like the PING, nothing can see a
 *		peer that vanished without closing the connection; the command then
 *		fails, or times out, on the reopened connection too.
 */
static bool
redis_validate_connection(redisContext *context)
{
	struct pollfd pfd;
	int			rc;

	if (!context || context->err || context->fd < 0)
		return false;

	if (context->reader && context->reader->len > context->reader->pos)
		return false;

	pfd.fd = context->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;

	do
		rc = poll(&pfd, 1, 0);
	while (rc < 0 && errno == EINTR);

	if (rc < 0)
		return false;

	return (pfd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) == 0;
}

/*
 * redis_authenticate
 *		Send the Redis AUTH command, binary-safely. Uses the ACL
 *		"AUTH username password" form when a username is supplied,
 *		otherwise falls back to the legacy "AUTH password" form.
 *
 *		This calls hiredis directly, not redis_exec_argv: it runs on a
 *		connection being opened, which is never unproven, and on the one
 *		redis_get_reply is reopening, which must not retry in turn.
 */
static redisReply *
redis_authenticate(redisContext *context, const char *username, const char *password)
{
	const char *argv[3];
	size_t		argvlen[3];
	int			argc = 0;

	argv[argc] = "AUTH";
	argvlen[argc++] = sizeof("AUTH") - 1;
	if (username)
	{
		argv[argc] = username;
		argvlen[argc++] = strlen(username);
	}
	argv[argc] = password;
	argvlen[argc++] = strlen(password);

	return redisCommandArgv(context, argc, argv, argvlen);
}

/*
 * redis_start_session
 *		Authenticate, if a password is given, and select the database, on a
 *		connection just opened or just reopened.
 *
 *		On failure, sets *session_err to the whole message and returns false; the
 *		caller decides what to do with the connection. Like
 *		redis_authenticate, this calls hiredis directly.
 */
static bool
redis_start_session(redisContext *context, const char *username,
					const char *password, int database, char **session_err)
{
	redisReply *reply;

	if (password)
	{
		reply = redis_authenticate(context, username, password);

		if (!reply || reply->type == REDIS_REPLY_ERROR)
		{
			*session_err = psprintf("failed to authenticate to Redis: %s",
							   reply ? reply->str : context->errstr);
			if (reply)
				freeReplyObject(reply);
			return false;
		}

		freeReplyObject(reply);
	}

	reply = redisCommand(context, "SELECT %d", database);

	if (!reply || reply->type == REDIS_REPLY_ERROR)
	{
		*session_err = psprintf("failed to select database %d: %s", database,
						   reply ? reply->str : context->errstr);
		if (reply)
			freeReplyObject(reply);
		return false;
	}

	freeReplyObject(reply);
	return true;
}

/*
 * redis_get_connection
 *		Get a connection from cache or create a new one.
 *		The connection is held until end of transaction and released by
 *		redis_conn_cache_end_xact; callers must not free or release it.
 */
static redisContext *
redis_get_connection(redisTableOptions *options)
{
	RedisConnCacheKey key;
	RedisConnCacheEntry *entry;
	bool		found;
	redisContext *context;
	char	   *err;

	redis_conn_cache_init();

	redis_build_cache_key(&key, options);

	entry = hash_search(RedisConnCache, &key, HASH_ENTER, &found);

	if (!found)
	{
		entry->context = NULL;
		entry->used_in_xact = false;
		entry->invalidated = false;
		entry->unproven = false;
		entry->replay = NULL;
		entry->username = NULL;
		entry->password = NULL;
	}

	if (found && entry->context)
	{
		/*
		 * A connection is held for the whole transaction, so it only needs
		 * validating on its first checkout in each one.
		 *
		 * This deliberately tests used_in_xact before invalidated: an entry
		 * can only be both at once when a syscache invalidation marked it
		 * while the socket still works, and in that case the teardown belongs
		 * at end of transaction rather than in the middle of a statement. The
		 * I/O-failure path clears used_in_xact, so it never reaches here.
		 */
		if (entry->used_in_xact)
			return entry->context;

		if (!entry->invalidated &&
			(redis_skip_connection_check ||
			 redis_validate_connection(entry->context)))
		{
			entry->used_in_xact = true;
			redis_set_unproven(entry, true);
			return entry->context;
		}

		redis_discard_connection(entry->context);
	}

	context = redis_open_connection(options, &err);

	if (!context)
	{
		redis_forget_entry(entry);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_ESTABLISH_CONNECTION),
				 errmsg("%s", err)));
	}

	if (entry->username)
		pfree(entry->username);
	if (entry->password)
		pfree(entry->password);
	entry->username = options->username ?
		MemoryContextStrdup(CacheMemoryContext, options->username) : NULL;
	entry->password = options->password ?
		MemoryContextStrdup(CacheMemoryContext, options->password) : NULL;

	entry->context = context;
	entry->used_in_xact = true;
	entry->invalidated = false;

	return context;
}

/*
 * redis_open_connection
 *		Connect, authenticate and select the database.
 *
 *		Returns the new connection, or NULL with *err set to the whole message.
 */
static redisContext *
redis_open_connection(redisTableOptions *options, char **err)
{
	redisContext *context;
	struct timeval timeout = {1, 500000};

	context = redisConnectWithTimeout(
		options->address ? options->address : "127.0.0.1",
		options->port ? options->port : 6379,
		timeout);

	if (context->err)
	{
		*err = psprintf("failed to connect to Redis: %s", context->errstr);
		redisFree(context);
		return NULL;
	}

	if (!redis_start_session(context, options->username, options->password,
							 options->database, err))
	{
		redisFree(context);
		return NULL;
	}

	return context;
}

/*
 * redis_defer_free
 *		Free a connection at end of transaction, with the discarded ones.
 */
static void
redis_defer_free(redisContext *context)
{
	MemoryContext oldcxt = MemoryContextSwitchTo(CacheMemoryContext);

	RedisDeadContexts = lappend(RedisDeadContexts, context);
	MemoryContextSwitchTo(oldcxt);
}

/*
 * redis_forget_entry
 *		Remove a cache entry that holds no connection, after a failed connect.
 */
static void
redis_forget_entry(RedisConnCacheEntry *entry)
{
	if (entry->username)
		pfree(entry->username);
	if (entry->password)
		pfree(entry->password);
	hash_search(RedisConnCache, &entry->key, HASH_REMOVE, NULL);
}

/*
 * redis_find_cache_entry
 *		Find the cache entry currently holding the given connection, if any.
 */
static RedisConnCacheEntry *
redis_find_cache_entry(redisContext *context)
{
	HASH_SEQ_STATUS scan;
	RedisConnCacheEntry *entry;

	if (!context || !RedisConnCacheInitialized || !RedisConnCache)
		return NULL;

	hash_seq_init(&scan, RedisConnCache);
	while ((entry = hash_seq_search(&scan)) != NULL)
	{
		if (entry->context == context)
		{
			hash_seq_term(&scan);
			return entry;
		}
	}

	return NULL;
}

/*
 * redis_discard_connection
 *		Drop a connection whose socket has failed, so that the next checkout
 *		reconnects.
 *
 *		The context is not freed here. A concurrent holder may still point at
 *		it -- two scans in one query can share a cache entry -- so the free is
 *		deferred to end of transaction, where nothing holds a reference. A
 *		stale holder is left pointing at valid memory backing a dead socket,
 *		so it gets an error rather than a crash. The deferral also covers
 *		this function's own callers: several of them read context->err or
 *		context->errstr for an error message immediately after calling this,
 *		which is only safe because the context they are still holding has not
 *		actually been freed yet.
 *
 *		Unlike postgres_fdw, this reconnects mid-transaction rather than
 *		poisoning the connection until the transaction ends. postgres_fdw must
 *		refuse, because reconnecting would abandon an open remote transaction
 *		and its uncommitted writes; Redis has no transaction to abandon, and
 *		refusing would strand the user partway through writes that have
 *		already been applied and that no rollback will undo.
 */
static void
redis_discard_connection(redisContext *context)
{
	RedisConnCacheEntry *entry = redis_find_cache_entry(context);

	if (!entry || !entry->context)
		return;

	redis_defer_free(entry->context);

	redis_set_unproven(entry, false);
	entry->context = NULL;
	entry->invalidated = false;
	entry->used_in_xact = false;
}

/*
 * redis_set_unproven
 *		Mark a cache entry unproven, or proven again, keeping
 *		RedisUnprovenCount in step.
 *
 *		A connection is unproven from a checkout that made no round trip until
 *		the first reply is read from it. Going proven drops the commands kept
 *		for replay.
 */
static void
redis_set_unproven(RedisConnCacheEntry *entry, bool unproven)
{
	if (entry->unproven == unproven)
		return;

	entry->unproven = unproven;

	if (unproven)
	{
		RedisUnprovenCount++;
		entry->replay = NULL;
	}
	else
	{
		RedisUnprovenCount--;
		if (entry->replay)
		{
			pfree(entry->replay->data);
			pfree(entry->replay);
			entry->replay = NULL;
		}
	}
}

/*
 * redis_unproven_entry
 *		The cache entry holding this connection, if it is unproven; else NULL.
 *
 *		Nearly always nothing is unproven, and then this costs nothing.
 */
static RedisConnCacheEntry *
redis_unproven_entry(redisContext *context)
{
	RedisConnCacheEntry *entry;

	if (RedisUnprovenCount == 0)
		return NULL;

	entry = redis_find_cache_entry(context);

	return (entry && entry->unproven) ? entry : NULL;
}

/*
 * redis_keep_for_replay
 *		Append a formatted command to the connection's output buffer and, the
 *		connection being unproven, to its replay buffer too. Frees cmd.
 */
static int
redis_keep_for_replay(RedisConnCacheEntry *entry, redisContext *context,
					  char *cmd, long long len)
{
	int			rc;

	if (!entry->replay)
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(TopTransactionContext);

		entry->replay = makeStringInfo();
		MemoryContextSwitchTo(oldcxt);
	}

	appendBinaryStringInfo(entry->replay, cmd, (int) len);

	rc = redisAppendFormattedCommand(context, cmd, (size_t) len);
	redisFreeCommand(cmd);

	return rc;
}

/*
 * redis_append, redis_append_argv
 *		redisAppendCommand and redisAppendCommandArgv, keeping a copy of the
 *		command for redis_get_reply to resend while the connection is
 *		unproven. Use these, never hiredis directly, for any command sent on
 *		a cached connection.
 *
 *		When the command cannot be formatted, hiredis is left to fail it, so
 *		that it sets the context's error as it would have.
 */
static int
redis_vappend(redisContext *context, const char *format, va_list ap)
{
	RedisConnCacheEntry *entry = redis_unproven_entry(context);

	if (entry)
	{
		va_list		ap2;
		char	   *cmd;
		int			len;

		va_copy(ap2, ap);
		len = redisvFormatCommand(&cmd, format, ap2);
		va_end(ap2);

		if (len >= 0)
			return redis_keep_for_replay(entry, context, cmd, len);
	}

	return redisvAppendCommand(context, format, ap);
}

static int
redis_append(redisContext *context, const char *format,...)
{
	va_list		ap;
	int			rc;

	va_start(ap, format);
	rc = redis_vappend(context, format, ap);
	va_end(ap);

	return rc;
}

static int
redis_append_argv(redisContext *context, int argc, const char **argv,
				  const size_t *argvlen)
{
	RedisConnCacheEntry *entry = redis_unproven_entry(context);

	if (entry)
	{
		char	   *cmd;
		long long	len = redisFormatCommandArgv(&cmd, argc, argv, argvlen);

		if (len >= 0)
			return redis_keep_for_replay(entry, context, cmd, len);
	}

	return redisAppendCommandArgv(context, argc, argv, argvlen);
}

/*
 * redis_get_reply
 *		redisGetReply, except that the first reply on a connection checked out
 *		with no round trip is retried once, on the same context reopened.
 *
 *		redis_validate_connection checks a cached connection without a round
 *		trip, so it passes one the server has closed when the close has not
 *		reached this host yet - delayed, or never sent, as when a NAT or
 *		firewall drops an idle connection silently. The first command then
 *		meets a dead socket. The PING this replaced made that invisible, by
 *		failing in its place and reconnecting. So, until a reply
 *		has been read from it, the connection keeps every command appended to
 *		it, and if that first read fails, it is reopened in place, by
 *		redisReconnect, and the commands are sent again.
 *
 *		Reopening in place matters: every holder of the context - two scans
 *		can share one - keeps a valid pointer, to a working connection. The
 *		session is set up again from what the entry was opened with, and
 *		failing that is an error here, the connection being of no use.
 *
 *		A command is sent at most twice. It can only run twice if the server
 *		ran it and the connection was lost before the reply was read, in the
 *		moment before a first reply: the same window in which, without the
 *		retry, an error would leave a write's effect unknown anyway. Running
 *		twice is harmless for nearly every first command: a scan's first
 *		command is a read, an UPDATE or DELETE always follows a scan, an
 *		INSERT into a singleton-key table checks for the member first, and an
 *		INSERT into a scalar table is SET NX, whose second run reports a
 *		duplicate key rather than repeating the write. The exception is an
 *		INSERT into a list table, which sends RPUSH first and could, in that
 *		window, append its element twice.
 */
static int
redis_get_reply(redisContext *context, void **reply)
{
	RedisConnCacheEntry *entry = redis_unproven_entry(context);
	StringInfo	replay;
	char	   *session_err;

	if (!entry)
		return redisGetReply(context, reply);

	replay = entry->replay;
	entry->replay = NULL;
	redis_set_unproven(entry, false);

	if (redisGetReply(context, reply) == REDIS_OK || !replay)
		goto done;

	if (redisReconnect(context) != REDIS_OK)
		goto done;				/* the caller reports context->errstr */

	if (!redis_start_session(context, entry->username, entry->password,
							 entry->key.database, &session_err))
	{
		redis_discard_connection(context);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_ESTABLISH_CONNECTION),
				 errmsg("%s", session_err)));
	}

	if (redisAppendFormattedCommand(context, replay->data, replay->len) == REDIS_OK)
		(void) redisGetReply(context, reply);

done:
	if (replay)
	{
		pfree(replay->data);
		pfree(replay);
	}

	return context->err ? REDIS_ERR : REDIS_OK;
}

/*
 * redis_exec, redis_exec_argv
 *		redisCommand and redisCommandArgv, by way of redis_append and
 *		redis_get_reply. Use these, never hiredis directly, for any command
 *		sent on a cached connection.
 */
static void *
redis_finish_exec(redisContext *context, int rc)
{
	void	   *reply = NULL;

	if (rc != REDIS_OK || redis_get_reply(context, &reply) != REDIS_OK)
		return NULL;

	return reply;
}

static void *
redis_exec(redisContext *context, const char *format,...)
{
	va_list		ap;
	int			rc;

	va_start(ap, format);
	rc = redis_vappend(context, format, ap);
	va_end(ap);

	return redis_finish_exec(context, rc);
}

static void *
redis_exec_argv(redisContext *context, int argc, const char **argv,
				const size_t *argvlen)
{
	return redis_finish_exec(context,
							 redis_append_argv(context, argc, argv, argvlen));
}

/*
 * redis_int_option
 *		Parse an integer option's value, raising an ERROR naming the option
 *		unless it is a whole decimal integer from min to max.
 */
static int
redis_int_option(const char *name, const char *val, long min, long max)
{
	char	   *end;
	long		n;

	errno = 0;
	n = strtol(val, &end, 10);

	if (*val == '\0' || *end != '\0' || errno == ERANGE || n < min || n > max)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("\"%s\" must be an integer from %ld to %ld: %s",
						name, min, max, val)));

	return (int) n;
}

/*
 * redis_fdw_validator
 *		Validate the generic options given to a FOREIGN DATA WRAPPER, SERVER,
 *		USER MAPPING or FOREIGN TABLE that uses file_fdw.
 *
 *		Raise an ERROR if the option or its value is considered invalid.
 */
Datum
redis_fdw_validator(PG_FUNCTION_ARGS)
{
	List	   *options_list = untransformRelOptions(PG_GETARG_DATUM(0));
	Oid			catalog = PG_GETARG_OID(1);
	char	   *svr_address = NULL;
	int			svr_port = 0;
	char	   *svr_username = NULL;
	char	   *svr_password = NULL;
	int			svr_database = 0;
	redis_table_type tabletype = PG_REDIS_SCALAR_TABLE;
	char	   *tablekeyprefix = NULL;
	char	   *tablekeyset = NULL;
	char	   *singletonkey = NULL;
	ListCell   *cell;

#ifdef DEBUG
	elog(NOTICE, "redis_fdw_validator");
#endif

	/*
	 * Check that only options supported by redis_fdw, and allowed for the
	 * current object type, are given.
	 */
	foreach(cell, options_list)
	{
		DefElem    *def = (DefElem *) lfirst(cell);

		if (!redisIsValidOption(def->defname, catalog))
		{
			struct RedisFdwOption *opt;
			StringInfoData buf;

			/*
			 * Unknown option specified, complain about it. Provide a hint
			 * with list of valid options for the object.
			 */
			initStringInfo(&buf);
			for (opt = valid_options; opt->optname; opt++)
			{
				if (catalog == opt->optcontext)
					appendStringInfo(&buf, "%s%s", (buf.len > 0) ? ", " : "",
									 opt->optname);
			}

			ereport(ERROR,
					(errcode(ERRCODE_FDW_INVALID_OPTION_NAME),
					 errmsg("invalid option \"%s\"", def->defname),
					 errhint("Valid options in this context are: %s",
							 buf.len ? buf.data : "<none>")
					 ));
		}

		if (strcmp(def->defname, "batch_size") == 0)
		{
			char	   *val = defGetString(def);
			char	   *end;
			long		n = strtol(val, &end, 10);

			if (*val == '\0' || *end != '\0' || n <= 0 || n > INT_MAX)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("\"batch_size\" must be a positive integer: %s", val)));

			/* see REDIS_MAX_BATCH_SIZE for why there is an upper bound */
			if (n > REDIS_MAX_BATCH_SIZE)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("\"batch_size\" must not exceed %d: %s",
								REDIS_MAX_BATCH_SIZE, val)));
		}

		if (strcmp(def->defname, "dedup") == 0)
		{
			char	   *val = defGetString(def);
			bool		b;

			if (!parse_bool(val, &b))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("\"dedup\" must be a Boolean value: %s", val)));
		}

		if (strcmp(def->defname, "use_database_encoding") == 0)
		{
			char	   *val = defGetString(def);
			bool		b;

			if (!parse_bool(val, &b))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("\"use_database_encoding\" must be a Boolean value: %s",
								val)));
		}

		if (strcmp(def->defname, "address") == 0)
		{
			if (svr_address)
				ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
								errmsg("conflicting or redundant options: "
									   "address (%s)", defGetString(def))
								));

			svr_address = defGetString(def);
		}
		else if (strcmp(def->defname, "port") == 0)
		{
			if (svr_port)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options: port (%s)",
								defGetString(def))
						 ));

			svr_port = redis_int_option("port", defGetString(def), 1, 65535);
		}
		if (strcmp(def->defname, "password") == 0)
		{
			if (svr_password)
				ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options: password")
								));

			svr_password = defGetString(def);
		}
		else if (strcmp(def->defname, "username") == 0)
		{
			if (svr_username)
				ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options: username")
								));

			svr_username = defGetString(def);
		}
		else if (strcmp(def->defname, "database") == 0)
		{
			if (svr_database)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options: database "
								"(%s)", defGetString(def))
						 ));

			svr_database = redis_int_option("database", defGetString(def),
											0, INT_MAX);
		}
		else if (strcmp(def->defname, "singleton_key") == 0)
		{
			if (tablekeyset)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting options: tablekeyset(%s) and "
								"singleton_key (%s)", tablekeyset,
								defGetString(def))
						 ));
			if (tablekeyprefix)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting options: tablekeyprefix(%s) and "
								"singleton_key (%s)", tablekeyprefix,
								defGetString(def))
						 ));
			if (singletonkey)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options: "
								"singleton_key (%s)", defGetString(def))
						 ));

			singletonkey = defGetString(def);
		}
		else if (strcmp(def->defname, "tablekeyprefix") == 0)
		{
			if (tablekeyset)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting options: tablekeyset(%s) and "
								"tablekeyprefix (%s)", tablekeyset,
								defGetString(def))
						 ));
			if (singletonkey)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting options: singleton_key(%s) and "
								"tablekeyprefix (%s)", singletonkey,
								defGetString(def))
						 ));
			if (tablekeyprefix)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options: "
								"tablekeyprefix (%s)", defGetString(def))
						 ));

			tablekeyprefix = defGetString(def);
		}
		else if (strcmp(def->defname, "tablekeyset") == 0)
		{
			if (tablekeyprefix)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
					   errmsg("conflicting options: tablekeyprefix (%s) and "
							  "tablekeyset (%s)", tablekeyprefix,
							  defGetString(def))
						 ));
			if (singletonkey)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting options: singleton_key(%s) and "
								"tablekeyset (%s)", singletonkey,
								defGetString(def))
						 ));
			if (tablekeyset)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options: "
								"tablekeyset (%s)", defGetString(def))
						 ));

			tablekeyset = defGetString(def);
		}
		else if (strcmp(def->defname, "tabletype") == 0)
		{
			char	   *typeval = defGetString(def);

			if (tabletype)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options: tabletype "
								"(%s)", typeval)));
			if (strcmp(typeval, "hash") == 0)
				tabletype = PG_REDIS_HASH_TABLE;
			else if (strcmp(typeval, "list") == 0)
				tabletype = PG_REDIS_LIST_TABLE;
			else if (strcmp(typeval, "set") == 0)
				tabletype = PG_REDIS_SET_TABLE;
			else if (strcmp(typeval, "zset") == 0)
				tabletype = PG_REDIS_ZSET_TABLE;
			else if (strcmp(typeval, "geo") == 0)
				tabletype = PG_REDIS_GEO_TABLE;
			else
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("invalid tabletype (%s) - must be hash, "
								"list, set, zset or geo", typeval)));
		}
	}

	/*
	 * Authentication is only attempted when a password is present, so a
	 * username on its own would be silently ignored and the connection made
	 * unauthenticated - the opposite of what setting it implies.
	 */
	if (svr_username && !svr_password)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("option \"username\" requires option \"password\"")));

	PG_RETURN_VOID();
}

/*
 * redisIsValidOption
 *		Check if the provided option is one of the valid options.
 *		context is the Oid of the catalog holding the object the option is for.
 */
static bool
redisIsValidOption(const char *option, Oid context)
{
	struct RedisFdwOption *opt;

#ifdef DEBUG
	elog(NOTICE, "redisIsValidOption");
#endif

	for (opt = valid_options; opt->optname; opt++)
	{
		if (context == opt->optcontext && strcmp(opt->optname, option) == 0)
			return true;
	}
	return false;
}

/*
 * redisGetOptions
 *		Fetch the options for a redis_fdw foreign table.
 */
static void
redisGetOptions(Oid foreigntableid, redisTableOptions *table_options)
{
	ForeignTable *table;
	ForeignServer *server;
	UserMapping *mapping;
	List	   *options;
	ListCell   *lc;

#ifdef DEBUG
	elog(NOTICE, "redisGetOptions");
#endif

	/* Set void values */
	table_options->address = NULL;
	table_options->port = 0;
	table_options->username = NULL;
	table_options->password = NULL;
	table_options->database = 0;
	table_options->keyprefix = NULL;
	table_options->keyset = NULL;
	table_options->singleton_key = NULL;
	table_options->table_type = PG_REDIS_SCALAR_TABLE;
	table_options->geo_ewkt = false;
	table_options->batch_size = 0;
	table_options->dedup = -1;
	table_options->convert_utf8 = -1;

	/*
	 * Extract options from FDW objects. We only need to worry about server
	 * options for Redis
	 */
	table = GetForeignTable(foreigntableid);
	server = GetForeignServer(table->serverid);
	mapping = GetUserMapping(GetUserId(), table->serverid);

	options = NIL;
	options = list_concat(options, table->options);
	options = list_concat(options, server->options);
	options = list_concat(options, mapping->options);

	/* Loop through the options, and get the server/port */
	foreach(lc, options)
	{
		DefElem    *def = (DefElem *) lfirst(lc);

		if (strcmp(def->defname, "address") == 0)
			table_options->address = defGetString(def);

		if (strcmp(def->defname, "port") == 0)
			table_options->port = atoi(defGetString(def));

		if (strcmp(def->defname, "password") == 0)
			table_options->password = defGetString(def);

		if (strcmp(def->defname, "username") == 0)
			table_options->username = defGetString(def);

		if (strcmp(def->defname, "database") == 0)
			table_options->database = atoi(defGetString(def));

		if (strcmp(def->defname, "tablekeyprefix") == 0)
			table_options->keyprefix = defGetString(def);

		if (strcmp(def->defname, "tablekeyset") == 0)
			table_options->keyset = defGetString(def);

		if (strcmp(def->defname, "singleton_key") == 0)
			table_options->singleton_key = defGetString(def);

		/* table options come first in the list, so the table's wins */
		if (strcmp(def->defname, "batch_size") == 0 &&
			table_options->batch_size == 0)
			table_options->batch_size = atoi(defGetString(def));

		if (strcmp(def->defname, "dedup") == 0 && table_options->dedup == -1)
		{
			bool		b = false;

			(void) parse_bool(defGetString(def), &b);
			table_options->dedup = b ? 1 : 0;
		}

		if (strcmp(def->defname, "use_database_encoding") == 0 &&
			table_options->convert_utf8 == -1)
		{
			bool		b = false;

			(void) parse_bool(defGetString(def), &b);
			table_options->convert_utf8 = b ? 0 : 1;
		}

		if (strcmp(def->defname, "tabletype") == 0)
		{
			char	   *typeval = defGetString(def);

			if (strcmp(typeval, "hash") == 0)
				table_options->table_type = PG_REDIS_HASH_TABLE;
			else if (strcmp(typeval, "list") == 0)
				table_options->table_type = PG_REDIS_LIST_TABLE;
			else if (strcmp(typeval, "set") == 0)
				table_options->table_type = PG_REDIS_SET_TABLE;
			else if (strcmp(typeval, "zset") == 0)
				table_options->table_type = PG_REDIS_ZSET_TABLE;
			else if (strcmp(typeval, "geo") == 0)
				table_options->table_type = PG_REDIS_GEO_TABLE;
			else
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("invalid tabletype (%s) - must be hash, "
								"list, set, zset or geo", typeval)));
		}
	}

	/* Default values, if required */
	if (!table_options->address)
		table_options->address = "127.0.0.1";

	if (!table_options->port)
		table_options->port = 6379;

	if (!table_options->database)
		table_options->database = 0;

	if (table_options->convert_utf8 == -1)
		table_options->convert_utf8 = 1;

	/*
	 * Refuse conversion where it cannot be done right. PostgreSQL has no
	 * conversion between UTF-8 and MULE_INTERNAL at all (which PostgreSQL 19
	 * removed). And it converts
	 * some UTF-8 characters into byte sequences that EUC_JIS_2004 (the C1
	 * controls) and EUC_TW (CNS planes 3 to 7) do not accept themselves;
	 * pg_any_to_server() does not check what a conversion produced, so such
	 * a value would reach the database as invalid text.
	 */
	if (table_options->convert_utf8)
	{
		int			enc = GetDatabaseEncoding();
		bool		no_conversion = false;

#if PG_VERSION_NUM < 190000
		no_conversion = (enc == PG_MULE_INTERNAL);
#endif

		if (no_conversion || enc == PG_EUC_JIS_2004 || enc == PG_EUC_TW)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("UTF-8 conversion is not supported in a database with encoding \"%s\"",
							GetDatabaseEncodingName()),
					 no_conversion ?
					 errdetail("PostgreSQL has no conversion between UTF-8 and this encoding.") :
					 errdetail("PostgreSQL converts some UTF-8 characters into byte sequences this encoding does not accept."),
					 errhint("Set use_database_encoding to true on the server or the table to pass bytes through unchanged.")));
	}

	/*
	 * Every string redis_fdw holds, compares or sends is in Redis's
	 * encoding, so these are converted once, here: a key prefix in the
	 * database encoding compared with a key in UTF-8 would refuse good keys
	 * and accept bad ones without a word.
	 */
	if (table_options->convert_utf8)
	{
		if (table_options->keyprefix)
			table_options->keyprefix =
				redis_text_out(table_options->keyprefix,
							   strlen(table_options->keyprefix), true);
		if (table_options->keyset)
			table_options->keyset =
				redis_text_out(table_options->keyset,
							   strlen(table_options->keyset), true);
		if (table_options->singleton_key)
			table_options->singleton_key =
				redis_text_out(table_options->singleton_key,
							   strlen(table_options->singleton_key), true);
	}

	/*
	 * Validate the declared column count against what this table type's
	 * scan/modify code expects, before it's used to size any array. The
	 * foreign table's relation is already open (and locked) by the caller
	 * in every context redisGetOptions is invoked from, so this just
	 * borrows that lock.
	 *
	 * Dropped columns are excluded from the count: ALTER TABLE leaves the
	 * attribute in the tuple descriptor, and counting it would reject a
	 * table that is once again the right shape after a column was added and
	 * dropped again.
	 *
	 * They can't simply be ignored, though. The scan fills values[] by
	 * position - values[0] is the key, values[1] the data - and
	 * BuildTupleFromCStrings indexes it by attribute number, skipping the
	 * dropped ones. A dropped column ahead of a live one therefore pushes
	 * that live column's index past the end of the array the scan
	 * allocated, which is the same overrun this check exists to prevent. So
	 * require the live columns to be the leading ones: trailing dropped
	 * attributes are harmless, interleaved ones are not.
	 */
	{
		Relation	rel = table_open(foreigntableid, NoLock);
		TupleDesc	tupdesc = RelationGetDescr(rel);
		int			natts = 0;		/* live columns only */
		bool		seen_dropped = false;
		bool		leading = true;
		bool		valid;

		for (int i = 0; i < tupdesc->natts; i++)
		{
			if (TupleDescAttr(tupdesc, i)->attisdropped)
				seen_dropped = true;
			else
			{
				natts++;
				if (seen_dropped)
					leading = false;
			}
		}

		if (table_options->table_type == PG_REDIS_ZSET_TABLE)
			valid = table_options->singleton_key ?
				(natts == 1 || natts == 2) : (natts == 2 || natts == 3);
		else if (table_options->table_type == PG_REDIS_HASH_TABLE)
			valid = (natts == 2);
		else if (table_options->table_type == PG_REDIS_GEO_TABLE)
			valid = (natts == 2 || natts == 3);
		else	/* PG_REDIS_SCALAR_TABLE, PG_REDIS_SET_TABLE, PG_REDIS_LIST_TABLE */
			valid = table_options->singleton_key ? (natts == 1) : (natts == 2);

		if (valid && leading &&
			table_options->table_type == PG_REDIS_GEO_TABLE)
		{
			/*
			 * Pick the geo shape from the declared columns: (text, text) is
			 * an EWKT point, (text, float8, float8) is separate lat/long.
			 *
			 * Indexing by position is safe here only because of the
			 * "leading &&" conjunct in the enclosing if, which skips this
			 * discrimination entirely unless the live columns are the
			 * leading ones. (The !leading ereport further down cannot
			 * provide that guarantee: it runs after this block.) That
			 * conjunct means positions 0..natts-1 are live, so their
			 * atttypid values are real - a dropped column carries
			 * InvalidOid, and reading one here would silently misclassify
			 * the table. Do not drop it from the condition.
			 */
			/*
			 * classify_type() answers REDIS_VAL_TEXT for varchar and
			 * bpchar as well as text, so those are accepted here too.
			 * The error message below names only text, since that is
			 * the shape worth documenting; the leniency is deliberate.
			 */
			/*
			 * The member column has to be text too. The error below has
			 * always advertised (text, ...), but nothing enforced it, which
			 * left a bytea member column declarable - and it would then take
			 * the bytea tuple path, which fills every column from data. A geo
			 * scan never populates data; its coordinates arrive separately.
			 */
			bool		member_ok =
				classify_type(TupleDescAttr(tupdesc, 0)->atttypid) == REDIS_VAL_TEXT;

			if (member_ok && natts == 2 &&
				classify_type(TupleDescAttr(tupdesc, 1)->atttypid) == REDIS_VAL_TEXT)
				table_options->geo_ewkt = true;
			else if (member_ok && natts == 3 &&
					 TupleDescAttr(tupdesc, 1)->atttypid == FLOAT8OID &&
					 TupleDescAttr(tupdesc, 2)->atttypid == FLOAT8OID)
				table_options->geo_ewkt = false;
			else
			{
				table_close(rel, NoLock);
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("geo tables must have columns (text, text) for an "
								"EWKT point, or (text, double precision, double "
								"precision) for latitude/longitude")));
			}
		}

		table_close(rel, NoLock);

		if (!valid)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("table has incorrect number of columns")));

		if (!leading)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("table has a dropped column among the columns this table type uses")));
	}

	if (table_options->table_type == PG_REDIS_GEO_TABLE &&
		!table_options->singleton_key)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("geo tables are only supported with singleton_key")
				 ));
}

/*
 * redisGetForeignRelSize
 *		Gets size of a foreign realtion as value from
 *		HLEN, LLEN, SCARD, ZCARD or DBSIZE Redis command
 *		returns baserel->rows
 */
/*
 * redis_escape_glob
 *		Escape the Redis pattern metacharacters in a literal string, so that
 *		it matches only itself when embedded in a KEYS or SCAN MATCH pattern.
 *
 *		Redis's matcher treats '*', '?' and '[' specially and uses '\' as its
 *		escape character, so each of those has to be backslash-escaped. A
 *		tablekeyprefix is a literal prefix rather than a pattern, so it must
 *		be escaped before the trailing '*' is appended to it.
 */
static char *
redis_escape_glob(const char *str)
{
	size_t		len = strlen(str);
	char	   *result = palloc(len * 2 + 1);
	char	   *dst = result;

	while (*str)
	{
		if (*str == '*' || *str == '?' || *str == '[' || *str == '\\')
			*dst++ = '\\';
		*dst++ = *str++;
	}
	*dst = '\0';

	return result;
}

static void
redisGetForeignRelSize(PlannerInfo *root,
					   RelOptInfo *baserel,
					   Oid foreigntableid)
{
	RedisFdwPlanState *fdw_private;
	redisTableOptions table_options;

	redisContext *context;
	redisReply *reply = NULL;

#ifdef DEBUG
	elog(NOTICE, "redisGetForeignRelSize");
#endif

	/*
	 * Fetch options. Get everything so we don't need to re-fetch it later in
	 * planning.
	 */
	fdw_private = (RedisFdwPlanState *) palloc(sizeof(RedisFdwPlanState));
	baserel->fdw_private = (void *) fdw_private;

	redisGetOptions(foreigntableid, &table_options);
	fdw_private->svr_address = table_options.address;
	fdw_private->svr_password = table_options.password;
	fdw_private->svr_port = table_options.port;
	fdw_private->svr_database = table_options.database;

	/*
	 * A key = <text> restriction is pushed down to Redis and finds at most
	 * one row, so there is no need to ask Redis how big the table is: that
	 * would cost a round trip every time such a lookup is planned.
	 */
	if (!table_options.singleton_key &&
		redis_key_restricted(baserel, foreigntableid))
	{
		baserel->rows = 1;
		return;
	}

	/* Connect to the database (via connection cache) */
	context = redis_get_connection(&table_options);

	/* Execute a query to get the table size */
#if 0

	/*
	 * KEYS is potentially expensive, so this test is disabled and we use a
	 * fairly dubious heuristic instead.
	 */
	if (table_options.keyprefix)
	{
		/* it's a pity there isn't an NKEYS command in Redis */
		char	   *escaped = redis_escape_glob(table_options.keyprefix);
		int			len = strlen(escaped) + 2;
		char	   *buff = palloc(len * sizeof(char));

		snprintf(buff, len, "%s*", escaped);
		reply = redis_exec(context, "KEYS %s", buff);
	}
	else
#endif
	if (table_options.singleton_key)
	{
		switch (table_options.table_type)
		{
			case PG_REDIS_SCALAR_TABLE:
				baserel->rows = 1;
				return;
			case PG_REDIS_HASH_TABLE:
				reply = redis_exec(context, "HLEN %s", table_options.singleton_key);
				break;
			case PG_REDIS_LIST_TABLE:
				reply = redis_exec(context, "LLEN %s", table_options.singleton_key);
				break;
			case PG_REDIS_SET_TABLE:
				reply = redis_exec(context, "SCARD %s", table_options.singleton_key);
				break;
			case PG_REDIS_ZSET_TABLE:
			case PG_REDIS_GEO_TABLE:
				/* geo sets are zsets internally, so ZCARD works for them too */
				reply = redis_exec(context, "ZCARD %s", table_options.singleton_key);
				break;
			default:
				;
		}
	}
	else if (table_options.keyset)
	{
		reply = redis_exec(context, "SCARD %s", table_options.keyset);
	}
	else
	{
		reply = redis_exec(context, "DBSIZE");
	}

	check_reply(reply, context, RTYPE(REDIS_REPLY_INTEGER),
				ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
				"failed to get the database size", NULL);

	if (table_options.keyprefix)
		baserel->rows = reply->integer / 20;
	else
		baserel->rows = reply->integer;

	freeReplyObject(reply);
}


/*
 * redis_pushdown_collation_ok
 *		True if a key = <text value> comparison carrying this collation may be
 *		pushed down to Redis as a single-key lookup.
 *
 *		Redis matches keys byte for byte, but PostgreSQL's text equality does
 *		not: under a nondeterministic collation two strings that differ in
 *		bytes can still be equal, and a case-insensitive ICU collation makes
 *		'pd_1' = 'PD_1' true while md5() of the two differs. Pushing such a
 *		comparison down asks Redis for whichever spelling the query happened
 *		to use, so a row stored under the other one is never fetched at all.
 *
 *		The qual does stay in the plan as a filter, but that is no help here,
 *		for the reason set out at length in redisGetQual(): a filter can only
 *		discard rows that were fetched. Refusing the pushdown instead falls
 *		back to walking the keyspace, which fetches every key and lets
 *		PostgreSQL's own equality decide - slower, but the right answer.
 *
 *		Only an explicitly nondeterministic collation is refused.
 *		InvalidOid means there is no collation to apply, and the database
 *		default is deterministic (PostgreSQL does not allow a database to be
 *		created with a nondeterministic default), so refusing either of those
 *		would disable the pushdown for everybody. The catalog lookup is paid
 *		once per planned lookup and once per scan start, never per row.
 *
 *		get_collation_isdeterministic() has existed since nondeterministic
 *		collations arrived in PostgreSQL 12, so this compiles on every version
 *		this FDW supports.
 */
static bool
redis_pushdown_collation_ok(Oid collid)
{
	if (!OidIsValid(collid))
		return true;

	return get_collation_isdeterministic(collid);
}

/*
 * redis_key_restricted
 *		True if the relation has a key = <text constant> restriction, the
 *		shape redisGetQual() pushes down to Redis as a single-key lookup.
 *
 *		This has to agree with redisGetQual() about what gets pushed down,
 *		including its refusal of a nondeterministic collation: a lookup that
 *		will in fact walk the whole keyspace must not be costed as finding one
 *		row, and must not skip the DBSIZE that sizes such a scan.
 */
static bool
redis_key_restricted(RelOptInfo *baserel, Oid foreigntableid)
{
	ListCell   *lc;

	foreach(lc, baserel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		OpExpr	   *op;
		Var		   *var;
		Const	   *value;
		char	   *attname;

		if (!IsA(rinfo->clause, OpExpr))
			continue;
		op = (OpExpr *) rinfo->clause;
		if (list_length(op->args) != 2 ||
			!IsA(linitial(op->args), Var) ||
			!IsA(lsecond(op->args), Const))
			continue;

		var = (Var *) linitial(op->args);
		value = (Const *) lsecond(op->args);
		set_opfuncid(op);
		if (op->opfuncid != PROCID_TEXTEQ ||
			value->consttype != TEXTOID || value->constisnull ||
			var->varno != baserel->relid ||
			!redis_pushdown_collation_ok(op->inputcollid))
			continue;

		attname = get_attname(foreigntableid, var->varattno, false);
		if (strcmp(attname, "key") == 0)
			return true;
	}
	return false;
}

/*
 * redisGetForeignPaths
 *		Create possible access paths for a scan on the foreign table
 *
 *		Currently we don't support any push-down feature, so there is only one
 *		possible access path, which simply returns all records in redis.
 */
static void
redisGetForeignPaths(PlannerInfo *root,
					 RelOptInfo *baserel,
					 Oid foreigntableid)
{
	RedisFdwPlanState *fdw_private = baserel->fdw_private;

	Cost		startup_cost,
				total_cost;

#ifdef DEBUG
	elog(NOTICE, "redisGetForeignPaths");
#endif

	if (strcmp(fdw_private->svr_address, "127.0.0.1") == 0 ||
		strcmp(fdw_private->svr_address, "localhost") == 0)
		startup_cost = 10;
	else
		startup_cost = 25;

	total_cost = startup_cost + baserel->rows;


	/* Create a ForeignPath node and add it as only possible path */
	add_path(baserel, (Path *)
			 create_foreignscan_path(root, baserel,
									 NULL,      /* default pathtarget */
									 baserel->rows,
#if PG_VERSION_NUM >= 180000
									 0,         /* no disabled nodes */
#endif
									 startup_cost,
									 total_cost,
									 NIL,		/* no pathkeys */
									 NULL,		/* no outer rel either */
									 NULL,      /* no extra plan */
#if PG_VERSION_NUM >= 170000
									 NIL,       /* no fdw_restrictinfo list */
#endif
									 NIL));		/* no fdw_private data */
}

/*
 * redisGetForeignPlan
 *		Create ForeignScan plan node which implements only possible execution
 *		"path" for Redis
 */
static ForeignScan *
redisGetForeignPlan(PlannerInfo *root,
					RelOptInfo *baserel,
					Oid foreigntableid,
					ForeignPath *best_path,
					List *tlist,
					List *scan_clauses,
					Plan *outer_plan)
{
	Index		scan_relid = baserel->relid;

#ifdef DEBUG
	elog(NOTICE, "redisGetForeignPlan");
#endif

	/*
	 * We have no native ability to evaluate restriction clauses, so we just
	 * put all the scan_clauses into the plan node's qual list for the
	 * executor to check.  So all we have to do here is strip RestrictInfo
	 * nodes from the clauses and ignore pseudoconstants (which will be
	 * handled elsewhere).
	 */
	scan_clauses = extract_actual_clauses(scan_clauses, false);

	/* Create the ForeignScan node */
	return make_foreignscan(tlist,
							scan_clauses,
							scan_relid,
							NIL,	/* no expressions to evaluate */
							NIL,	/* no private state either */
							NIL,    /* no custom tlist */
							NIL,    /* no remote quals */
							outer_plan);
}

/*
 * fileExplainForeignScan
 *		Produce extra output for EXPLAIN
 */
static void
redisExplainForeignScan(ForeignScanState *node, ExplainState *es)
{
	redisReply *reply;

	RedisFdwExecutionState *festate = (RedisFdwExecutionState *) node->fdw_state;

#ifdef DEBUG
	elog(NOTICE, "redisExplainForeignScan");
#endif

	if (!es->costs)
		return;

	/*
	 * Execute a query to get the table size
	 *
	 * See above for more details.
	 */

	if (festate->keyset)
	{
		reply = redis_exec(festate->context, "SCARD %s", festate->keyset);
	}
	else
	{
		reply = redis_exec(festate->context, "DBSIZE");
	}

	check_reply(reply, festate->context, RTYPE(REDIS_REPLY_INTEGER),
				ERRCODE_FDW_UNABLE_TO_ESTABLISH_CONNECTION,
				"failed to get the table size", NULL);

	ExplainPropertyInteger("Foreign Redis Table Size", "b",
						festate->keyprefix ? reply->integer / 20 :
						reply->integer,
						es);

	freeReplyObject(reply);
}

/*
 * redisBeginForeignScan
 *		Initiate access to the database
 */
static void
redisBeginForeignScan(ForeignScanState *node, int eflags)
{
	redisTableOptions table_options;
	redisContext *context;
	char	   *qual_key = NULL;
	char	   *qual_value = NULL;
	bool		pushdown = false;
	RedisFdwExecutionState *festate;

#ifdef DEBUG
	elog(NOTICE, "BeginForeignScan");
#endif

	/* Fetch options  */
	redisGetOptions(RelationGetRelid(node->ss.ss_currentRelation),
					&table_options);

	/* Connect to the server (via connection cache) */
	context = redis_get_connection(&table_options);

	/* See if we've got a qual we can push down */
	if (node->ss.ps.plan->qual)
	{
		ListCell   *lc;

		/*
		 * A comparison value that is not a constant can be computed now, at
		 * the start of the scan, unless this is EXPLAIN without ANALYZE:
		 * parameters may have no values then.
		 */
		PlanState  *evalstate = (eflags & EXEC_FLAG_EXPLAIN_ONLY) ?
			NULL : &node->ss.ps;

		foreach(lc, node->ss.ps.plan->qual)
		{
			/* Only the first qual can be pushed down to Redis */
			Expr  *state = lfirst(lc);

			redisGetQual((Node *) state,
						 node->ss.ss_currentRelation->rd_att,
						 evalstate,
						 &qual_key, &qual_value, &pushdown);
			if (pushdown)
				break;
		}
	}

	/* Stash away the state info we have already */
	festate = (RedisFdwExecutionState *) palloc(sizeof(RedisFdwExecutionState));
	node->fdw_state = (void *) festate;
	festate->context = context;
	festate->reply = NULL;
	festate->owned_reply = NULL;
	festate->geo_positions = NULL;
	festate->row = 0;
	festate->address = table_options.address;
	festate->port = table_options.port;
	festate->keyprefix = table_options.keyprefix;
	festate->keyprefix_len = table_options.keyprefix ? strlen(table_options.keyprefix) : 0;
	festate->keyset = table_options.keyset;
	festate->singleton_key = table_options.singleton_key;
	festate->table_type = table_options.table_type;
	festate->geo_ewkt = table_options.geo_ewkt;
	festate->dedup = (table_options.dedup == 1);
	festate->convert_utf8 = table_options.convert_utf8;
	festate->repeated = false;
	festate->dedup_cxt = NULL;
	festate->seen_keys = NULL;
	festate->cursor_id = NULL;
	festate->cursor_search_string = NULL;
	festate->prefetch = NULL;
	festate->prefetch_n = 0;
	festate->prefetch_base = 0;
	festate->prefetch_window = PREFETCH_WINDOW_MIN;

	/*
	 * A non-singleton zset table may optionally have a 3rd column holding
	 * a parallel array of scores, alongside the usual key and members-array
	 * columns.
	 */
	festate->with_scores = redis_zset_has_scores_column(festate->table_type,
														 festate->singleton_key,
														 node->ss.ss_currentRelation->rd_att->natts);

	festate->qual_value = pushdown ?
		redis_text_out(qual_value, strlen(qual_value), festate->convert_utf8) :
		NULL;

	/* OK, we connected. If this is an EXPLAIN, bail out now */
	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	/* Store the additional state info */
	festate->attinmeta =
		TupleDescGetAttInMetadata(node->ss.ss_currentRelation->rd_att);

	/* Cache tuple descriptor and build val_types array for type handling */
	festate->tupdesc = node->ss.ss_currentRelation->rd_att;
	festate->natts = festate->tupdesc->natts;
	festate->val_types = (redis_val_type *) palloc0(sizeof(redis_val_type) * festate->natts);
	for (int i = 0; i < festate->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(festate->tupdesc, i);
		festate->val_types[i] = classify_type(attr->atttypid);
	}

	/* Get array element type for value column (column 2) if it's an array */
	festate->array_elem_type = InvalidOid;
	if (festate->natts >= 2)
	{
		Form_pg_attribute attr = TupleDescAttr(festate->tupdesc, 1);
		festate->array_elem_type = get_element_type(attr->atttypid);
	}

	/*
	 * The scores column, when the table declares one. Its element type is
	 * whatever the user declared - numeric[] in the usual case - so the
	 * decoder needs it to know which input function to use.
	 */
	festate->scores_elem_type = InvalidOid;
	if (festate->with_scores && festate->natts >= 3)
	{
		Form_pg_attribute sattr = TupleDescAttr(festate->tupdesc, 2);

		festate->scores_elem_type = get_element_type(sattr->atttypid);
	}

	/*
	 * A collection table keeps its members in an array-typed value column. A
	 * scalar bytea column cannot represent them: scalar text works only
	 * because what it yields is a PostgreSQL array literal, and bytea has no
	 * array literal form. Reject the declaration rather than returning an
	 * empty bytea; the modify path already refuses this shape. The last
	 * conjunct is redundant once val_types[1] is REDIS_VAL_BYTEA -- bytea
	 * never has an element type -- but it is kept to mirror the has_bytea /
	 * has_array pairing in redisIterateForeignScanMulti, belt and braces.
	 */
	if (!festate->singleton_key &&
		festate->table_type != PG_REDIS_SCALAR_TABLE &&
		festate->natts >= 2 &&
		festate->val_types[1] == REDIS_VAL_BYTEA &&
		festate->array_elem_type == InvalidOid)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("bytea value column requires an array type for this Redis table"),
				 errhint("Declare the value column as bytea[] instead.")));

	/*
	 * We're going to use the current scan-lived context to
	 * store the pstrduped cusrsor id.
	 */
	festate->mctxt = CurrentMemoryContext;

	/*
	 * Hang the release of the scan's Redis replies off that context, so that
	 * a query which never reaches redisEndForeignScan - any error, cancel or
	 * timeout - does not leak them. festate itself lives in this context, so
	 * the callback struct embedded in it is valid for as long as the callback
	 * can fire. Registered before the scan starts, to cover redis_start_scan.
	 */
	festate->reset_cb.func = redis_scan_reset_callback;
	festate->reset_cb.arg = festate;
	MemoryContextRegisterResetCallback(festate->mctxt, &festate->reset_cb);

	redis_start_scan(festate);
}


/*
 * redis_append_value_command
 *		Queue, without sending, the command that reads one key's value for
 *		this table type. Binary-safe: the key goes by length.
 */
static int
redis_append_value_command(RedisFdwExecutionState *festate,
						   const char *key, size_t key_len)
{
	switch (festate->table_type)
	{
		case PG_REDIS_HASH_TABLE:
			return redis_append(festate->context, "HGETALL %b", key, key_len);
		case PG_REDIS_LIST_TABLE:
			return redis_append(festate->context, "LRANGE %b 0 -1", key, key_len);
		case PG_REDIS_SET_TABLE:
			return redis_append(festate->context, "SMEMBERS %b", key, key_len);
		case PG_REDIS_ZSET_TABLE:
			if (festate->with_scores)
				return redis_append(festate->context,
										  "ZRANGE %b 0 -1 WITHSCORES", key, key_len);
			return redis_append(festate->context, "ZRANGE %b 0 -1", key, key_len);
		case PG_REDIS_SCALAR_TABLE:
		default:
			return redis_append(festate->context, "GET %b", key, key_len);
	}
}

/*
 * redis_value_reply_skippable
 *		True if a reply to one of the value commands means "no row here" rather
 *		than a failure, so the scan should move on to the next key.
 *
 *		Exactly two replies qualify:
 *
 *		nil - the key is not there. It was listed by a SCAN, an SSCAN or a
 *		keyset and has been deleted since, or the keyset names a key that was
 *		never created. An ordinary deletion must not be fatal to a scan that
 *		happens to be running.
 *
 *		WRONGTYPE - the key holds a value of another Redis type. A
 *		tablekeyprefix is a prefix, not a type filter, so a database with a
 *		hash and a string under one prefix is normal and this FDW deliberately
 *		tolerates it: scalar.sql and joins_and_cursors.sql both depend on it.
 *
 *		Everything else is a failure and belongs to redis_check_value_reply:
 *		NOPERM, LOADING, MASTERDOWN, BUSY, CLUSTERDOWN and whatever Redis adds
 *		next. Skipping those reported the whole table as empty - no error, no
 *		warning.
 *
 *		MATCHING THE MESSAGE IS DELIBERATE AND IS NOT A MISTAKE TO BE TIDIED
 *		AWAY. RESP2 offers no numeric error code: the first word of the message
 *		is the code, and it is the only thing that distinguishes one error reply
 *		from another. That first word *is* part of the protocol contract; the
 *		human-readable remainder is not, so only the word is compared, and it
 *		is required to end at a space or at the end of the string so that a
 *		future WRONGTYPESOMETHING is not mistaken for it.
 *
 *		A status reply used to be skipped here too, and is not any more. None
 *		of the value commands - GET, HGETALL, LRANGE, SMEMBERS, ZRANGE - can
 *		answer with one: under RESP2 a status reply to any of them could only
 *		arrive on a connection whose replies had got out of step with its
 *		commands, as a stray +OK from AUTH or SELECT, or a +QUEUED from a MULTI
 *		this FDW never sends. That is a desynchronised connection, not an
 *		absent row, and silently returning no row for it is the same bug in a
 *		different costume - so it now raises as an unexpected reply type. It
 *		was never a case anyone had met: it arrived with the error case in
 *		0167fb9 (2011), under "avoid barfing on other datatypes".
 */
static bool
redis_value_reply_skippable(redisReply *reply)
{
	static const char wrongtype[] = "WRONGTYPE";
	const size_t codelen = sizeof(wrongtype) - 1;

	if (reply->type == REDIS_REPLY_NIL)
		return true;

	if (reply->type == REDIS_REPLY_ERROR && reply->str != NULL &&
		strncmp(reply->str, wrongtype, codelen) == 0 &&
		(reply->str[codelen] == '\0' || reply->str[codelen] == ' '))
		return true;

	return false;
}

/*
 * redis_check_value_reply
 *		Raise for a reply to a value command that is neither a value nor one of
 *		the two skippable replies above. Returns normally for a usable value.
 *
 *		Callers hold the reply after taking it out of the prefetch window, so
 *		it is freed here before raising: nothing else points to it - the window
 *		slot was cleared - so the scan's memory-context reset callback will not
 *		free it again, and the rest of the window, which that callback does
 *		own, is left for it.
 *
 *		The connection is deliberately not discarded, for the reason
 *		check_reply() does not discard it either: Redis refused or mishandled
 *		one command, the socket is still good, every reply of the window has
 *		already been read off it, and the connection cache owns it.
 */
static void
redis_check_value_reply(redisReply *reply, const char *key, bool convert)
{
	char	   *err;

	if (reply->type == REDIS_REPLY_INTEGER ||
		reply->type == REDIS_REPLY_STRING ||
		reply->type == REDIS_REPLY_ARRAY)
		return;

	if (reply->type == REDIS_REPLY_ERROR)
		err = pstrdup(reply->str != NULL ? reply->str : "(no message)");
	else
		err = psprintf("unexpected reply type %d", reply->type);

	freeReplyObject(reply);

	ereport(ERROR,
			(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
			 errmsg("failed to get the value for key \"%s\": %s", redis_message_text(key, convert), err)));
}

/*
 * redis_reply_size
 *		How much memory a reply and everything under it occupies.
 *
 *		The payload is reply->len, which hiredis sets alongside reply->str for
 *		every reply type that carries bytes. The struct is charged too, along
 *		with the pointer slot that holds it: a value command's reply here is a
 *		string for a scalar and a flat array of strings for a hash, list, set
 *		or zset, so a window of collections with many tiny members is almost
 *		entirely struct, and counting only payloads would under-count it by
 *		two orders of magnitude.
 *
 *		Those replies really are flat, but this recurses rather than assume so:
 *		nesting is a property of the command, and RESP3 reply types that do
 *		nest exist. The recursion is bounded by the reply's own depth.
 */
static size_t
redis_reply_size(const redisReply *reply)
{
	size_t		size;
	size_t		i;

	if (reply == NULL)
		return 0;

	size = sizeof(redisReply) + sizeof(redisReply *);

	if (reply->str != NULL)
		size += reply->len;

	for (i = 0; i < reply->elements; i++)
		size += redis_reply_size(reply->element[i]);

	return size;
}

/*
 * redis_bound_prefetch_window
 *		Narrow the window for the next round trip if the window just fetched
 *		says the next one would hold more than PREFETCH_BYTE_BUDGET.
 *
 *		The geometric ramp happens before the fetch, so there is nothing to
 *		bound it with except the size of what the previous window actually
 *		held: the FDW does not know how large a value is until it has read it,
 *		and asking - a STRLEN or MEMORY USAGE per key - would cost the round
 *		trip the window exists to save. So the feedback runs the other way
 *		round. Measure the window that just arrived, divide the budget by its
 *		bytes per key, and cap the next window there.
 *
 *		That predicts rather than reacts, which matters: a rule that only
 *		stopped growing once the bytes held had already exceeded the budget
 *		would have to exceed it first, and since the window quadruples, by up
 *		to 4x. Dividing instead means the first window large enough to break
 *		the budget is the one that gets capped, so with 100 KB values the ramp
 *		goes 1, 4, 16, 40 and never holds more than about 4 MB.
 *
 *		Only the cap is applied here; prefetch_window keeps quadrupling in
 *		redis_prefetch_values. So when the values get smaller the cap rises
 *		and the window grows back into it geometrically, instead of being
 *		stuck at whatever the largest value of the scan deserved.
 *
 *		This bounds the steady state, not every individual window: a run of
 *		tiny values followed by a huge one is measured only after the huge one
 *		has arrived. Bounding that would mean knowing sizes in advance, which
 *		is the round trip above. What it does rule out is the case this is
 *		about - a scan whose values are uniformly large holding a thousand of
 *		them at once.
 */
static void
redis_bound_prefetch_window(RedisFdwExecutionState *festate,
							redisReply **values, long long n)
{
	size_t		held = 0;
	long long	cap;
	long long	i;

	for (i = 0; i < n; i++)
		held += redis_reply_size(values[i]);

	if (held == 0)
		return;

	/*
	 * budget / (held / n), without the rounding of an integer average. n is
	 * at most PREFETCH_WINDOW_MAX, so the product cannot overflow.
	 */
	cap = ((long long) PREFETCH_BYTE_BUDGET * n) / (long long) held;

	if (cap < PREFETCH_WINDOW_MIN)
		cap = PREFETCH_WINDOW_MIN;

	if (festate->prefetch_window > cap)
		festate->prefetch_window = cap;
}

/*
 * redis_free_prefetch
 *		Release whatever value replies of the current batch are still held.
 */
static void
redis_free_prefetch(RedisFdwExecutionState *festate)
{
	if (festate->prefetch)
	{
		for (long long i = 0; i < festate->prefetch_n; i++)
		{
			if (festate->prefetch[i])
				freeReplyObject(festate->prefetch[i]);
		}
		pfree(festate->prefetch);
	}
	festate->prefetch = NULL;
	festate->prefetch_n = 0;
	festate->prefetch_base = 0;
}

/*
 * redis_scan_reset_callback
 *		Release the replies the scan still holds when its memory context goes
 *		away.
 *
 *		hiredis replies are malloc'd, so no memory context frees them, and
 *		redisEndForeignScan does not run when a query is aborted: an error, a
 *		cancel or a statement timeout goes straight to abort cleanup. The
 *		prefetch window makes that expensive, since it can be holding up to
 *		PREFETCH_WINDOW_MAX whole values rather than one, so without this the
 *		replies of every aborted scan stay allocated for the life of the
 *		backend. Deleting the scan's context is the one event that happens on
 *		both the normal and the aborted path, so hang the release off that.
 *
 *		Idempotent, because the normal path gets here too: redis_free_prefetch
 *		clears what it frees, and owned_reply is cleared below, so a second
 *		call after redisEndForeignScan has done the same work frees nothing
 *		twice. pfree() inside redis_free_prefetch is safe here: reset
 *		callbacks run before the context's memory is released.
 *
 *		So an error raised mid-scan must leave owned_reply alone: freeing it
 *		first, without clearing the field, has this free it a second time
 *		and abort the backend.
 */
static void
redis_scan_reset_callback(void *arg)
{
	RedisFdwExecutionState *festate = (RedisFdwExecutionState *) arg;

	redis_free_prefetch(festate);

	if (festate->owned_reply)
	{
		freeReplyObject(festate->owned_reply);
		festate->owned_reply = NULL;
		festate->reply = NULL;
	}
	if (festate->geo_positions)
	{
		freeReplyObject(festate->geo_positions);
		festate->geo_positions = NULL;
	}
}

/*
 * redis_prefetch_values
 *		Read the values of the next window of keys in the current SCAN batch,
 *		starting at festate->row, with one pipelined round trip: queue one
 *		command per key, send them together, then collect the replies in
 *		order. Fetching key by key, as the scan used to, costs one network
 *		round trip per row.
 *
 *		All replies are read before anything can raise an error, so none is
 *		left in the cached connection; if reading fails the connection is
 *		discarded instead.
 *
 *		The window quadruples here, before the fetch, and is then bounded by
 *		the bytes of what arrived - see redis_bound_prefetch_window().
 */
static void
redis_prefetch_values(RedisFdwExecutionState *festate)
{
	redisReply *keys = festate->reply;
	long long	start = festate->row;
	long long	n = keys->elements - start;
	redisReply **values;
	long long	i;

	redis_free_prefetch(festate);

	if (n <= 0)
		return;
	if (n > festate->prefetch_window)
		n = festate->prefetch_window;
	if (festate->prefetch_window < PREFETCH_WINDOW_MAX)
		festate->prefetch_window *= 4;

	values = (redisReply **) MemoryContextAllocZero(festate->mctxt,
													 sizeof(redisReply *) * n);

	for (i = 0; i < n; i++)
	{
		redisReply *k = keys->element[start + i];

		if (redis_append_value_command(festate, k->str, k->len) != REDIS_OK)
			break;
	}

	if (i == n)
	{
		for (i = 0; i < n; i++)
		{
			if (redis_get_reply(festate->context, (void **) &values[i]) != REDIS_OK)
				break;
		}
	}

	festate->prefetch = values;
	festate->prefetch_n = n;
	festate->prefetch_base = start;

	if (i < n)
	{
		char	   *err = pstrdup(festate->context->errstr);

		redis_free_prefetch(festate);
		redis_discard_connection(festate->context);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
				 errmsg("failed to get the values of the scanned keys: %s", err)));
	}

	/*
	 * The window the ramp above chose counts keys. Now that the replies are
	 * in and their size is known, bound the next one by bytes as well.
	 */
	redis_bound_prefetch_window(festate, values, n);
}

/*
 * redis_fetch_geo_positions
 *		Fetch, with one GEOPOS, the position of every member a geo table's
 *		ZRANGE listed, into festate->geo_positions. Each reply is stored in
 *		festate before it is checked, so the scan's cleanup frees it on the
 *		error path too.
 */
static void
redis_fetch_geo_positions(RedisFdwExecutionState *festate)
{
	redisReply *members = festate->reply;
	redisReply *positions;
	const char **argv;
	size_t	   *argvlen;

	if (members->type != REDIS_REPLY_ARRAY)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
				 errmsg("unexpected reply shape from ZRANGE for key %s",
						redis_message_text(festate->singleton_key, festate->convert_utf8))));
	if (members->elements == 0)
		return;

	argv = palloc(sizeof(char *) * (members->elements + 2));
	argvlen = palloc(sizeof(size_t) * (members->elements + 2));
	argv[0] = "GEOPOS";
	argvlen[0] = 6;
	argv[1] = festate->singleton_key;
	argvlen[1] = strlen(festate->singleton_key);
	for (size_t i = 0; i < members->elements; i++)
	{
		if (members->element[i]->type != REDIS_REPLY_STRING)
			ereport(ERROR,
					(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
					 errmsg("unexpected reply shape from ZRANGE for key %s",
							redis_message_text(festate->singleton_key, festate->convert_utf8))));
		argv[i + 2] = members->element[i]->str;
		argvlen[i + 2] = members->element[i]->len;
	}

	positions = redis_exec_argv(festate->context, members->elements + 2,
								argv, argvlen);
	pfree(argv);
	pfree(argvlen);

	if (!positions)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
				 errmsg("failed to get positions for key %s: %s",
						redis_message_text(festate->singleton_key, festate->convert_utf8), festate->context->errstr)));
	festate->geo_positions = positions;
	if (positions->type == REDIS_REPLY_ERROR)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
				 errmsg("failed to get positions for key %s: %s",
						redis_message_text(festate->singleton_key, festate->convert_utf8), positions->str)));
	if (positions->type != REDIS_REPLY_ARRAY ||
		positions->elements != members->elements)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
				 errmsg("unexpected reply shape from GEOPOS for key %s",
						redis_message_text(festate->singleton_key, festate->convert_utf8))));
}

/*
 * redis_start_scan
 *		Issue the commands that begin a scan: fetch a singleton table's
 *		contents, check a pushed-down key, or open a SCAN cursor. Called by
 *		redisBeginForeignScan, and again by redisReScanForeignScan, so that a
 *		rescan starts from the beginning instead of from wherever the previous
 *		pass stopped.
 */
static void
redis_start_scan(RedisFdwExecutionState *festate)
{
	redisReply *reply = NULL;
	MemoryContext oldcontext = MemoryContextSwitchTo(festate->mctxt);

	festate->row = 0;
	festate->prefetch_window = PREFETCH_WINDOW_MIN;
	redis_reset_seen_keys(festate);

	if (festate->singleton_key)
	{
		/*
		 * We're not using cursors for now for singleton key tables. The
		 * theory is that we don't expect them to be so large in normal use
		 * that we would get any significant benefit from doing so, and in any
		 * case scanning them in a single step is not going to tie things up
		 * like scannoing the whole Redis database could.
		 */

		switch (festate->table_type)
		{
			case PG_REDIS_SCALAR_TABLE:
				reply = redis_exec(festate->context, "GET %s", festate->singleton_key);
				break;
			case PG_REDIS_HASH_TABLE:
				/* the singleton case where a qual pushdown makes most sense */
				if (festate->qual_value)
					reply = redis_command2(festate->context, "HGET",
										   festate->singleton_key, strlen(festate->singleton_key),
										   festate->qual_value, strlen(festate->qual_value));
				else
					reply = redis_command1(festate->context, "HGETALL",
										   festate->singleton_key, strlen(festate->singleton_key));
				break;
			case PG_REDIS_LIST_TABLE:
				reply = redis_exec(festate->context, "LRANGE %s 0 -1", festate->singleton_key);
				break;
			case PG_REDIS_SET_TABLE:
				reply = redis_exec(festate->context, "SMEMBERS %s", festate->singleton_key);
				break;
			case PG_REDIS_ZSET_TABLE:
				reply = redis_exec(festate->context, "ZRANGEBYSCORE %s -inf inf WITHSCORES", festate->singleton_key);
				break;
			case PG_REDIS_GEO_TABLE:
				/*
				 * A geo set is a sorted set, so list its members as one,
				 * and fetch their positions below. Searching an area for
				 * them does not work: GEOSEARCH never returns a member on
				 * the maximum longitude or latitude, however large the
				 * area, though GEOADD accepts both.
				 */
				reply = redis_exec(festate->context, "ZRANGE %s 0 -1",
								   festate->singleton_key);
				break;
			default:
				;
		}
	}
	else if (festate->qual_value)
	{
		/*
		 * A pushed-down key: fetch its value straight away, pipelined with
		 * the keyset membership test when there is one, rather than checking
		 * with EXISTS first and fetching the value in a later round trip.
		 * Redis deletes a collection with its last member, so a missing key
		 * reads as nil or as an empty array, which is what EXISTS = 0 meant.
		 * A key outside tablekeyprefix is not looked up at all.
		 *
		 * Every reply is read before any of them is examined: an error raised
		 * with a reply still unread would leave it in the cached connection,
		 * for the next command to take as its own.
		 */
		size_t		qual_len = strlen(festate->qual_value);
		redisReply *sreply = NULL;
		redisReply *vreply = NULL;
		bool		ok = true;

		if (festate->keyprefix &&
			strncmp(festate->qual_value, festate->keyprefix,
					festate->keyprefix_len) != 0)
			festate->row = -1;
		else
		{
			if (festate->keyset)
				ok = redis_append(festate->context, "SISMEMBER %b %b",
										festate->keyset, strlen(festate->keyset),
										festate->qual_value, qual_len) == REDIS_OK;
			if (ok)
				ok = redis_append_value_command(festate, festate->qual_value,
												qual_len) == REDIS_OK;
			if (ok && festate->keyset)
				ok = redis_get_reply(festate->context, (void **) &sreply) == REDIS_OK;
			if (ok)
				ok = redis_get_reply(festate->context, (void **) &vreply) == REDIS_OK;
			if (!ok)
			{
				char	   *err = pstrdup(festate->context->errstr);

				if (sreply)
					freeReplyObject(sreply);
				redis_discard_connection(festate->context);
				ereport(ERROR,
						(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
						 errmsg("failed to get the value for key \"%s\": %s",
								redis_message_text(festate->qual_value, festate->convert_utf8), err)));
			}

			if (sreply)
			{
				/*
				 * check_reply() raises for every non-INTEGER reply, so the
				 * value fetched alongside it is released first rather than
				 * leaked. Clear it as well: nothing below must read it on
				 * the strength of check_reply() being fatal here today.
				 */
				if (sreply->type != REDIS_REPLY_INTEGER)
				{
					freeReplyObject(vreply);
					vreply = NULL;
				}
				check_reply(sreply, festate->context, RTYPE(REDIS_REPLY_INTEGER),
							ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
							"failed to list keys", NULL);
				if (sreply->integer != 1)
					festate->row = -1;
				freeReplyObject(sreply);
			}

			if (festate->row > -1 && vreply != NULL &&
				vreply->type != REDIS_REPLY_NIL &&
				!(vreply->type == REDIS_REPLY_ARRAY && vreply->elements == 0))
			{
				festate->prefetch = (redisReply **) palloc0(sizeof(redisReply *));
				festate->prefetch[0] = vreply;
				festate->prefetch_n = 1;
			}
			else
			{
				festate->row = -1;
				if (vreply)
					freeReplyObject(vreply);
			}
		}
	}
	else
	{
		/* no qual - do a cursor scan */
		if (festate->keyset)
		{
			festate->cursor_search_string = "SSCAN %s %s" COUNT;
			reply = redis_exec(festate->context, festate->cursor_search_string,
								 festate->keyset, ZERO);
		}
		else if (festate->keyprefix)
		{
			festate->cursor_search_string = "SCAN %s MATCH %s*" COUNT;
			reply = redis_exec(festate->context, festate->cursor_search_string,
								 ZERO, redis_escape_glob(festate->keyprefix));
		}
		else
		{
			festate->cursor_search_string = "SCAN %s" COUNT;
			reply = redis_exec(festate->context, festate->cursor_search_string, ZERO);
		}
	}

	/* a pushed-down key has been dealt with in full above */
	if (festate->qual_value && !festate->singleton_key)
	{
		MemoryContextSwitchTo(oldcontext);
		return;
	}

	if (!reply)
	{
		redis_discard_connection(festate->context);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
				 errmsg("failed to list keys: %s", festate->context->errstr)
				 ));
	}
	else if (reply->type == REDIS_REPLY_ERROR)
	{
		char	   *err = pstrdup(reply->str);

		freeReplyObject(reply);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_ESTABLISH_CONNECTION),
				 errmsg("failed somehow: %s", err)
				 ));
	}

	if (festate->singleton_key)
	{
		festate->owned_reply = reply;
		festate->reply = reply;

		if (festate->table_type == PG_REDIS_GEO_TABLE)
			redis_fetch_geo_positions(festate);
	}
	else
	{
		redisReply *cursor;

		/*
		 * SCAN and SSCAN answer with [cursor, [keys...]]. Verify that before
		 * indexing into it: a reply that is not an array has element == NULL,
		 * so reply->element[0] would dereference NULL rather than raise an
		 * error. The type mask cannot express the element count, so the arity
		 * is checked here.
		 */
		if (reply->type != REDIS_REPLY_ARRAY || reply->elements != 2)
		{
			freeReplyObject(reply);
			ereport(ERROR,
					(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
					 errmsg("unexpected reply shape from %s",
							redis_message_text(festate->cursor_search_string, festate->convert_utf8))));
		}

		cursor = reply->element[0];

		if (cursor->type == REDIS_REPLY_STRING)
			festate->cursor_id = redis_next_cursor(festate, cursor);
		else
		{
			int			replytype = cursor->type;

			freeReplyObject(reply);
			ereport(ERROR,
					(errcode(ERRCODE_FDW_UNABLE_TO_ESTABLISH_CONNECTION),
					 errmsg("wrong reply type %d", replytype)
					 ));
		}

		/* for cursors, this is the list of elements */
		festate->owned_reply = reply;
		festate->reply = reply->element[1];
		redis_dedup_batch(festate);
	}

	MemoryContextSwitchTo(oldcontext);
}

/*
 * redis_next_cursor
 *		The cursor to send for the next batch, palloc'd in the scan's
 *		context, or NULL when the server's cursor 0 says the scan is over.
 *		With redis_fdw.test_repeat_scan set, the first cursor 0 starts the
 *		scan over from "0" instead.
 */
static char *
redis_next_cursor(RedisFdwExecutionState *festate, redisReply *cursor)
{
	if (cursor->len == 1 && cursor->str[0] == '0')
	{
		if (!redis_test_repeat_scan || festate->repeated)
			return NULL;
		festate->repeated = true;
	}

	return MemoryContextStrdup(festate->mctxt, cursor->str);
}

/*
 * Hash and compare functions for seen_keys, over a RedisSeenKey's bytes
 */
static uint32
redis_seen_key_hash(const void *key, Size keysize)
{
	const RedisSeenKey *k = (const RedisSeenKey *) key;

	return hash_bytes((const unsigned char *) k->data, (int) k->len);
}

static int
redis_seen_key_compare(const void *key1, const void *key2, Size keysize)
{
	const RedisSeenKey *k1 = (const RedisSeenKey *) key1;
	const RedisSeenKey *k2 = (const RedisSeenKey *) key2;

	if (k1->len != k2->len)
		return 1;
	return memcmp(k1->data, k2->data, k1->len);
}

/*
 * redis_reset_seen_keys
 *		Start a scan with nothing seen: called each time the scan starts, a
 *		rescan included. Also lets redis_fdw.test_repeat_scan repeat again.
 *		Without dedup there is no set and nothing is allocated.
 */
static void
redis_reset_seen_keys(RedisFdwExecutionState *festate)
{
	HASHCTL		ctl;

	festate->repeated = false;

	if (!festate->dedup)
		return;

	if (festate->dedup_cxt)
		MemoryContextDelete(festate->dedup_cxt);

	festate->dedup_cxt = AllocSetContextCreate(festate->mctxt,
											   "redis_fdw dedup keys",
											   ALLOCSET_DEFAULT_SIZES);

	memset(&ctl, 0, sizeof(ctl));
	ctl.keysize = sizeof(RedisSeenKey);
	ctl.entrysize = sizeof(RedisSeenKey);
	ctl.hash = redis_seen_key_hash;
	ctl.match = redis_seen_key_compare;
	ctl.hcxt = festate->dedup_cxt;
	festate->seen_keys = hash_create("redis_fdw dedup keys", 1024, &ctl,
									 HASH_ELEM | HASH_FUNCTION |
									 HASH_COMPARE | HASH_CONTEXT);
}

/*
 * redis_dedup_batch
 *		With dedup on, drop from the batch just installed in festate->reply
 *		every key this scan has listed before, so that no value is fetched
 *		for it. The first occurrence wins. A dropped element is freed here
 *		and the survivors are moved up, so the batch's element count only
 *		covers live elements and freeing the reply later frees each once.
 *
 *		A batch can be emptied entirely. The caller's fetch loop already
 *		treats an empty batch with the cursor still open as "fetch the next
 *		one", as it must for a server that returns one.
 */
static void
redis_dedup_batch(RedisFdwExecutionState *festate)
{
	redisReply *batch = festate->reply;
	size_t		kept = 0;
	size_t		i;

	if (!festate->dedup || batch == NULL || batch->type != REDIS_REPLY_ARRAY)
		return;

	for (i = 0; i < batch->elements; i++)
	{
		redisReply *elem = batch->element[i];

		if (elem->type == REDIS_REPLY_STRING)
		{
			RedisSeenKey probe;
			RedisSeenKey *entry;
			char	   *copy;
			bool		found;

			probe.data = elem->str;
			probe.len = elem->len;
			entry = (RedisSeenKey *) hash_search(festate->seen_keys, &probe,
												 HASH_ENTER, &found);
			if (found)
			{
				freeReplyObject(elem);
				batch->element[i] = NULL;
				continue;
			}
			copy = MemoryContextAlloc(festate->dedup_cxt, Max(elem->len, 1));
			memcpy(copy, elem->str, elem->len);
			entry->data = copy;
			entry->len = elem->len;
		}

		batch->element[kept] = elem;
		if (kept != i)
			batch->element[i] = NULL;
		kept++;
	}

	batch->elements = kept;
}

/*
 * redisIterateForeignScan
 *		Read next record from the data file and store it into the
 *		ScanTupleSlot as a virtual tuple
 *
 * We have now spearated this into two streams of logic - one
 * for singleton key tables and one for multi-key tables.
 */
static TupleTableSlot *
redisIterateForeignScan(ForeignScanState *node)
{
	RedisFdwExecutionState *festate = (RedisFdwExecutionState *) node->fdw_state;

	if (festate->singleton_key)
		return redisIterateForeignScanSingleton(node);
	else
		return redisIterateForeignScanMulti(node);
}

static inline TupleTableSlot *
redisIterateForeignScanMulti(ForeignScanState *node)
{
	bool		found;
	redisReply *reply = 0;
	char	   *key;
	char	   *data = 0;
	size_t		data_len = 0;
	char	   *scores = 0;
	char	  **values;
	HeapTuple	tuple;
	bool		has_bytea = false;
	bool		has_array = false;
	Datum		array_datum = (Datum) 0;
	Datum		scores_datum = (Datum) 0;

	RedisFdwExecutionState *festate = (RedisFdwExecutionState *) node->fdw_state;
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;

#ifdef DEBUG
	elog(NOTICE, "redisIterateForeignScanMulti");
#endif

	/* Cleanup */
	ExecClearTuple(slot);

	/*
	 * Check if the value column (column 2) is bytea or an array type.
	 * For scalar tables: bytea value column (has_bytea = true)
	 * For set/zset/hash/list tables: array column (has_array = true)
	 */
	if (festate->natts >= 2)
	{
		if (festate->val_types[1] == REDIS_VAL_BYTEA)
			has_bytea = true;
		else if (festate->array_elem_type != InvalidOid)
			has_array = true;
	}

	/* Get the next record, and set found */
	found = false;

	/*
	 * Keep going until we have a row to return, or the scan is finished. A
	 * pass round this loop can come up empty without the scan being over: a
	 * batch whose trailing keys all had to be skipped - see the do loop
	 * below - leaves the batch exhausted with nothing found, and the
	 * batches after it still have to be read.
	 */
	for (;;)
	{
		/*
		 * If we're out of rows on the cursor, fetch the next set. Keep going
		 * until we get a result back that actually has some rows.
		 */
		while (festate->cursor_id != NULL &&
			   festate->row >= festate->reply->elements)
		{
			redisReply *creply;
			redisReply *cursor;

			Assert(festate->qual_value == NULL);

			if (festate->keyset)
			{
				creply = redis_exec(festate->context,
									  festate->cursor_search_string,
									  festate->keyset, festate->cursor_id);
			}
			else if (festate->keyprefix)
			{
				creply = redis_exec(festate->context,
									  festate->cursor_search_string,
									  festate->cursor_id,
									  redis_escape_glob(festate->keyprefix));
			}
			else
			{
				creply = redis_exec(festate->context,
									  festate->cursor_search_string,
									  festate->cursor_id);
			}

			if (!creply)
			{
				redis_discard_connection(festate->context);
				ereport(ERROR,
						(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
						 errmsg("failed to list keys: %s",
								festate->context->errstr)
						 ));
			}
			else if (creply->type == REDIS_REPLY_ERROR)
			{
				char	   *err = pstrdup(creply->str);

				freeReplyObject(creply);
				ereport(ERROR,
						(errcode(ERRCODE_FDW_UNABLE_TO_ESTABLISH_CONNECTION),
						 errmsg("failed somehow: %s", err)
						 ));
			}

			if (creply->type != REDIS_REPLY_ARRAY || creply->elements != 2)
			{
				freeReplyObject(creply);
				ereport(ERROR,
						(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
						 errmsg("unexpected reply shape from %s",
								redis_message_text(festate->cursor_search_string, festate->convert_utf8))));
			}

			cursor = creply->element[0];

			if (cursor->type == REDIS_REPLY_STRING)
			{
				char	   *next = redis_next_cursor(festate, cursor);

				pfree(festate->cursor_id);
				festate->cursor_id = next;
			}
			else
			{
				int			type = cursor->type;

				freeReplyObject(creply);
				ereport(ERROR,
						(errcode(ERRCODE_FDW_UNABLE_TO_ESTABLISH_CONNECTION),
						 errmsg("wrong reply type %d", type)
						 ));
			}

			/* the previous batch's reply is finished with */
			freeReplyObject(festate->owned_reply);
			festate->owned_reply = creply;
			festate->reply = creply->element[1];
			festate->row = 0;
			redis_free_prefetch(festate);
			redis_dedup_batch(festate);
		}

		/*
		 * -1 means we failed the qual test, so there are no rows or we've already
		 * processed the qual
		 */

		if (festate->row > -1 &&
			(festate->qual_value != NULL ||
			 (festate->row < festate->reply->elements)))
		{
			/*
			 * Get the row, check the result type, and handle accordingly. If it's
			 * nil, we go ahead and get the next row.
			 */
			do
			{
				long long	idx;

				/* a key skipped on the previous pass: its reply is done with */
				if (reply)
					freeReplyObject(reply);

				/* past the fetched window: fetch the next one */
				if (festate->qual_value == NULL &&
					(festate->prefetch == NULL ||
					 festate->row >= festate->prefetch_base + festate->prefetch_n))
					redis_prefetch_values(festate);

				idx = festate->qual_value != NULL ?
					0 : festate->row - festate->prefetch_base;

				key = festate->qual_value != NULL ?
					festate->qual_value :
					festate->reply->element[festate->row]->str;

				/*
				 * The value was fetched with the rest of its batch, or with the
				 * pushed-down key, when the scan started; take it over.
				 */
				if (festate->prefetch == NULL || idx < 0 ||
					idx >= festate->prefetch_n || festate->prefetch[idx] == NULL)
					ereport(ERROR, (errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
									errmsg("no value fetched for key \"%s\"", redis_message_text(key, festate->convert_utf8))));
				reply = festate->prefetch[idx];
				festate->prefetch[idx] = NULL;

				festate->row++;

			} while (redis_value_reply_skippable(reply) &&
					 festate->qual_value == NULL &&
					 festate->row < festate->reply->elements);

			/*
			 * The loop above stops on the first reply it cannot skip, which is
			 * either a value or a failure; it also stops at the end of the
			 * batch, still holding a skippable reply, and that one is not a
			 * failure and must not be reported as one. Anything else has to be
			 * raised here rather than left to fall through the switch below as
			 * a row that was never found: that is how a refused value command
			 * came to end a scan silently.
			 *
			 * This is the only classification point for a pushed-down key as
			 * well. Its single reply makes the loop's second test false, so it
			 * goes round once whatever came back - the skip loop never sees it.
			 */
			if (!redis_value_reply_skippable(reply))
				redis_check_value_reply(reply, key, festate->convert_utf8);

			if (festate->qual_value != NULL || festate->row <= festate->reply->elements)
			{
				/*
				 * Now, deal with the different data types we might have got from
				 * Redis.
				 */

				switch (reply->type)
				{
					case REDIS_REPLY_INTEGER:
						data = (char *) palloc(sizeof(char) * 64);
						data_len = snprintf(data, 64, "%lld", reply->integer);
						found = true;
						break;

					case REDIS_REPLY_STRING:
						data = reply->str;
						data_len = reply->len;
						found = true;
						break;

					case REDIS_REPLY_ARRAY:
						{
							int			stride = festate->with_scores ? 2 : 1;

							if (has_array)
								array_datum = process_redis_array(reply,
																  festate->array_elem_type,
																  0, stride,
																  festate->convert_utf8);
							else
								data = redis_array_to_text(reply, 0, stride,
														   festate->convert_utf8);

							if (festate->with_scores)
							{
								if (festate->scores_elem_type != InvalidOid)
									scores_datum = process_redis_array(reply,
																	   festate->scores_elem_type,
																	   1, 2,
																	   festate->convert_utf8);
								else
									scores = redis_array_to_text(reply, 1, 2,
																 festate->convert_utf8);
							}
						}
						found = true;
						break;
				}
			}

			/* make sure we don't try to process the qual row twice */
			if (festate->qual_value != NULL)
				festate->row = -1;
		}

		/*
		 * Row found, no rows at all (a qual that failed its pre-check), the
		 * qual row consumed, or the cursor finished: nothing more to fetch.
		 * Otherwise the batch ran out while skipping keys, so go round again
		 * and fetch the next one.
		 */
		if (found || festate->row < 0 || festate->cursor_id == NULL ||
			festate->row < festate->reply->elements)
			break;
	}

	/* Build the tuple */
	if (found)
	{
		/*
		 * Convert (or, with use_database_encoding on, check the encoding of) every
		 * string bound for a text-like column. An array value column has
		 * been converted element by element in process_redis_array. An
		 * array literal built for a text column by redis_array_to_text is
		 * converted here, once, as a whole: quoting it added only '"' and
		 * '\\' bytes, which never occur inside a multibyte UTF-8 character.
		 */
		if (festate->val_types[0] != REDIS_VAL_BYTEA)
			key = redis_text_in(key, strlen(key), festate->convert_utf8);
		if (data != NULL && !has_bytea && !has_array)
			data = redis_text_in(data, strlen(data), festate->convert_utf8);
		if (scores != NULL && festate->natts >= 3 &&
			festate->val_types[2] != REDIS_VAL_BYTEA)
			scores = redis_text_in(scores, strlen(scores),
								   festate->convert_utf8);

		if (has_bytea || has_array || festate->with_scores)
		{
			/* Use heap_form_tuple for bytea or array columns */
			Datum	   *datums;
			bool	   *nulls;

			datums = (Datum *) palloc(sizeof(Datum) * festate->natts);
			nulls = (bool *) palloc0(sizeof(bool) * festate->natts);

			/*
			 * Column 0: the key. It is usually text, but any type with an
			 * input function is accepted when the table is created, and the
			 * BuildTupleFromCStrings branch below already converts it with
			 * that function. Do the same here: a text datum stored in, say,
			 * an integer column would be read as the pointer it holds.
			 *
			 * A text-like column carrying a typmod - varchar(n), char(n) -
			 * goes through the input function too, because
			 * CStringGetTextDatum() ignores the typmod: it stored an
			 * over-long varchar(n) key as it stood, where the branch below
			 * refuses it, and left a char(n) key unpadded.
			 */
			if (festate->val_types[0] == REDIS_VAL_TEXT &&
				festate->attinmeta->atttypmods[0] == -1)
				datums[0] = CStringGetTextDatum(key);
			else
				datums[0] = InputFunctionCall(&festate->attinmeta->attinfuncs[0],
											  key,
											  festate->attinmeta->attioparams[0],
											  festate->attinmeta->atttypmods[0]);

			/* Column 1: value */
			if (has_array)
			{
				if (array_datum == (Datum) 0)
					nulls[1] = true;
				else
					datums[1] = array_datum;
			}
			else if (data == NULL)
			{
				nulls[1] = true;
			}
			else if (has_bytea)
			{
				bytea	   *bval = (bytea *) palloc(data_len + VARHDRSZ);
				SET_VARSIZE(bval, data_len + VARHDRSZ);
				memcpy(VARDATA(bval), data, data_len);
				datums[1] = PointerGetDatum(bval);
			}
			else
			{
				/*
				 * with_scores can reach here with a scalar members column,
				 * which must not be built as a bytea. Nothing requires that
				 * column to be text either, so convert it the way column 0
				 * above is converted rather than handing an integer or
				 * numeric column a text datum to read as a pointer.
				 */
				if (festate->val_types[1] == REDIS_VAL_TEXT &&
					festate->attinmeta->atttypmods[1] == -1)
					datums[1] = CStringGetTextDatum(data);
				else
					datums[1] = InputFunctionCall(&festate->attinmeta->attinfuncs[1],
												  data,
												  festate->attinmeta->attioparams[1],
												  festate->attinmeta->atttypmods[1]);
			}

			/* Column 2: scores, when the table declares one */
			if (festate->with_scores && festate->natts >= 3)
			{
				if (festate->scores_elem_type != InvalidOid)
				{
					if (scores_datum == (Datum) 0)
						nulls[2] = true;
					else
						datums[2] = scores_datum;
				}
				else if (scores == NULL)
					nulls[2] = true;
				else
				{
					/*
					 * A scalar scores column is no more required to be text
					 * than column 1 is, and was type-blind the same way.
					 */
					if (festate->val_types[2] == REDIS_VAL_TEXT &&
						festate->attinmeta->atttypmods[2] == -1)
						datums[2] = CStringGetTextDatum(scores);
					else
						datums[2] = InputFunctionCall(&festate->attinmeta->attinfuncs[2],
													  scores,
													  festate->attinmeta->attioparams[2],
													  festate->attinmeta->atttypmods[2]);
				}
			}

			tuple = heap_form_tuple(festate->tupdesc, datums, nulls);
			ExecStoreHeapTuple(tuple, slot, false);
		}
		else
		{
			/* Use BuildTupleFromCStrings for text-only scalar tables */
			values = (char **) palloc(sizeof(char *) * 2);
			values[0] = key;
			values[1] = data;
			tuple = BuildTupleFromCStrings(festate->attinmeta, values);
			ExecStoreHeapTuple(tuple, slot, false);
		}
	}

	/* Cleanup */
	if (reply)
		freeReplyObject(reply);

	return slot;
}

static inline TupleTableSlot *
redisIterateForeignScanSingleton(ForeignScanState *node)
{
	bool		found;
	char	   *key = NULL;
	char	   *data = NULL;
	size_t		key_len = 0;
	size_t		data_len = 0;
	char	   *lat_str = NULL;
	char	   *long_str = NULL;
	char	  **values;
	HeapTuple	tuple;
	bool		has_bytea = false;

	RedisFdwExecutionState *festate = (RedisFdwExecutionState *) node->fdw_state;
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;

#ifdef DEBUG
	elog(NOTICE, "redisIterateForeignScanSingleton");
#endif

	/* Cleanup */
	ExecClearTuple(slot);

	if (festate->row < 0)
		return slot;

	/* Check if any column is bytea */
	for (int i = 0; i < festate->natts; i++)
	{
		if (festate->val_types[i] == REDIS_VAL_BYTEA)
		{
			has_bytea = true;
			break;
		}
	}

	/* Get the next record, and set found */
	found = false;

	if (festate->table_type == PG_REDIS_SCALAR_TABLE)
	{
		festate->row = -1;		/* just one row for a scalar */
		switch (festate->reply->type)
		{
			case REDIS_REPLY_INTEGER:
				key = (char *) palloc(sizeof(char) * 64);
				key_len = snprintf(key, 64, "%lld", festate->reply->integer);
				found = true;
				break;

			case REDIS_REPLY_STRING:
				key = festate->reply->str;
				key_len = festate->reply->len;
				found = true;
				break;

			case REDIS_REPLY_ARRAY:
				ereport(ERROR, (errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
								errmsg("not expecting an array for a singleton scalar table")));
				break;
		}
	}
	else if (festate->table_type == PG_REDIS_HASH_TABLE && festate->qual_value)
	{
		festate->row = -1;		/* just one row for qual'd search in a hash */
		key = festate->qual_value;
		key_len = strlen(key);
		switch (festate->reply->type)
		{
			case REDIS_REPLY_INTEGER:
				data = (char *) palloc(sizeof(char) * 64);
				data_len = snprintf(data, 64, "%lld", festate->reply->integer);
				found = true;
				break;

			case REDIS_REPLY_STRING:
				data = festate->reply->str;
				data_len = festate->reply->len;
				found = true;
				break;

			case REDIS_REPLY_ARRAY:
				ereport(ERROR, (errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
								errmsg("not expecting an array for a single hash property: %s", redis_message_text(festate->qual_value, festate->convert_utf8))));
				break;
		}
	}
	else if (festate->table_type == PG_REDIS_GEO_TABLE)
	{
		/*
		 * reply holds ZRANGE's members and geo_positions GEOPOS's reply for
		 * them, which has one entry per member: [longitude, latitude], or nil
		 * for a member removed between the two commands, which is skipped.
		 * redis_fetch_geo_positions has checked the two line up.
		 *
		 * Verify each entry's shape before indexing into it: a reply that
		 * isn't an array has element == NULL, and indexing it would crash
		 * the backend instead of raising an error. The reply is freed by
		 * the scan's cleanup, so it is not freed here before the error.
		 *
		 * Requiring strings at the leaves assumes RESP2, which is what we
		 * get because we never send HELLO 3. Under RESP3 the coordinates
		 * come back as REDIS_REPLY_DOUBLE and this test has to widen.
		 */
		while (!found && festate->row < festate->reply->elements)
		{
			redisReply *member = festate->reply->element[festate->row];
			redisReply *coord = festate->geo_positions->element[festate->row];

			festate->row++;

			if (coord->type == REDIS_REPLY_NIL)
				continue;

			if (member->type != REDIS_REPLY_STRING ||
				coord->type != REDIS_REPLY_ARRAY || coord->elements != 2 ||
				coord->element[0]->type != REDIS_REPLY_STRING ||
				coord->element[1]->type != REDIS_REPLY_STRING)
				ereport(ERROR,
						(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
						 errmsg("unexpected reply shape from GEOPOS for key %s",
								redis_message_text(festate->singleton_key, festate->convert_utf8))));

			found = true;
			key = member->str;
			key_len = member->len;
			long_str = coord->element[0]->str;
			lat_str = coord->element[1]->str;
		}
	}
	else if (festate->row < festate->reply->elements)
	{
		/* everything else comes in as an array reply type */
		found = true;
		key = festate->reply->element[festate->row]->str;
		key_len = festate->reply->element[festate->row]->len;
		festate->row++;
		if (festate->table_type == PG_REDIS_HASH_TABLE ||
			festate->table_type == PG_REDIS_ZSET_TABLE)
		{
			redisReply *dreply = festate->reply->element[festate->row];

			switch (dreply->type)
			{
				case REDIS_REPLY_INTEGER:
					data = (char *) palloc(sizeof(char) * 64);
					data_len = snprintf(data, 64, "%lld", dreply->integer);
					break;

				case REDIS_REPLY_STRING:
					data = dreply->str;
					data_len = dreply->len;
					break;

				case REDIS_REPLY_ARRAY:
					ereport(ERROR, (errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
									errmsg("not expecting array for a hash value or zset score")
									));
					break;
			}
			festate->row++;
		}
	}

	/* Build the tuple */
	if (found)
	{
		/*
		 * Convert (or, with use_database_encoding on, check the encoding of) every
		 * string bound for a text-like column:
		 * key fills column 0 and data column 1. A geo table's coordinates
		 * are numbers formatted by Redis.
		 */
		if (key != NULL && festate->val_types[0] != REDIS_VAL_BYTEA)
			key = redis_text_in(key, strlen(key), festate->convert_utf8);
		if (data != NULL && festate->natts > 1 &&
			festate->val_types[1] != REDIS_VAL_BYTEA)
			data = redis_text_in(data, strlen(data), festate->convert_utf8);

		if (has_bytea)
		{
			/* Use heap_form_tuple for bytea columns to preserve binary data */
			Datum	   *datums;
			bool	   *nulls;

			datums = (Datum *) palloc(sizeof(Datum) * festate->natts);
			nulls = (bool *) palloc0(sizeof(bool) * festate->natts);

			for (int i = 0; i < festate->natts; i++)
			{
				char	   *val;
				size_t		val_len;

				if (i == 0)
				{
					val = key;
					val_len = key_len;
				}
				else
				{
					val = data;
					val_len = data_len;
				}

				if (val == NULL)
				{
					nulls[i] = true;
				}
				else if (festate->val_types[i] == REDIS_VAL_BYTEA)
				{
					/* Construct bytea datum directly from binary data */
					bytea	   *bval = (bytea *) palloc(val_len + VARHDRSZ);
					SET_VARSIZE(bval, val_len + VARHDRSZ);
					memcpy(VARDATA(bval), val, val_len);
					datums[i] = PointerGetDatum(bval);
				}
				else if (festate->val_types[i] == REDIS_VAL_TEXT)
				{
					datums[i] = CStringGetTextDatum(val);
				}
				else
				{
					/* Use InputFunctionCall for other column types */
					datums[i] = InputFunctionCall(&festate->attinmeta->attinfuncs[i],
												  val,
												  festate->attinmeta->attioparams[i],
												  festate->attinmeta->atttypmods[i]);
				}
			}

			tuple = heap_form_tuple(festate->tupdesc, datums, nulls);
			ExecStoreHeapTuple(tuple, slot, false);
		}
		else if (festate->table_type == PG_REDIS_GEO_TABLE && !festate->geo_ewkt)
		{
			values = (char **) palloc(sizeof(char *) * 3);
			values[0] = key;
			values[1] = lat_str;
			values[2] = long_str;
			tuple = BuildTupleFromCStrings(festate->attinmeta, values);
			ExecStoreHeapTuple(tuple, slot, false);
		}
		else if (festate->table_type == PG_REDIS_GEO_TABLE && festate->geo_ewkt)
		{
			values = (char **) palloc(sizeof(char *) * 2);
			values[0] = key;
			values[1] = redis_format_ewkt_point(long_str, lat_str);
			tuple = BuildTupleFromCStrings(festate->attinmeta, values);
			ExecStoreHeapTuple(tuple, slot, false);
		}
		else
		{
			/* Use BuildTupleFromCStrings for text-only tables */
			values = (char **) palloc(sizeof(char *) * 2);
			values[0] = key;
			values[1] = data;
			tuple = BuildTupleFromCStrings(festate->attinmeta, values);
			ExecStoreHeapTuple(tuple, slot, false);
		}
	}

	return slot;
}

/*
 * redisEndForeignScan
 *		Finish scanning foreign table and dispose objects used for this scan
 */
static void
redisEndForeignScan(ForeignScanState *node)
{
	RedisFdwExecutionState *festate = (RedisFdwExecutionState *) node->fdw_state;

#ifdef DEBUG
	elog(NOTICE, "redisEndForeignScan");
#endif

	/* if festate is NULL, we are in EXPLAIN; nothing to do */
	if (festate)
	{
		/*
		 * Clear what we free: redis_scan_reset_callback runs later, when the
		 * scan's context is deleted, and must not free any of this twice.
		 */
		if (festate->owned_reply)
		{
			freeReplyObject(festate->owned_reply);
			festate->owned_reply = NULL;
			festate->reply = NULL;
		}
		if (festate->geo_positions)
		{
			freeReplyObject(festate->geo_positions);
			festate->geo_positions = NULL;
		}
		redis_free_prefetch(festate);
	}
}

/*
 * redisReScanForeignScan
 *		Rescan table, possibly with new parameters
 */
static void
redisReScanForeignScan(ForeignScanState *node)
{
	RedisFdwExecutionState *festate = (RedisFdwExecutionState *) node->fdw_state;

#ifdef DEBUG
	elog(NOTICE, "redisReScanForeignScan");
#endif

	/*
	 * Start over. Resetting the row counter is not enough: a cursor scan has
	 * moved on to later batches, and a scalar, a pushed-down key or a
	 * singleton hash lookup has marked its one row as consumed.
	 */
	if (festate->owned_reply)
	{
		freeReplyObject(festate->owned_reply);
		festate->owned_reply = NULL;
	}
	festate->reply = NULL;
	if (festate->geo_positions)
	{
		freeReplyObject(festate->geo_positions);
		festate->geo_positions = NULL;
	}
	if (festate->cursor_id)
	{
		pfree(festate->cursor_id);
		festate->cursor_id = NULL;
	}
	redis_free_prefetch(festate);

	redis_start_scan(festate);
}

/*
 * redis_depends_on_row
 *		True if an expression cannot be computed once, before the scan reads
 *		any row: it refers to a column, to a parameter that can change between
 *		rescans (PARAM_EXEC, as a nested loop supplies), or to a subquery.
 *		Walker for expression_tree_walker.
 *
 *		This list is allow-by-default: a node type named below is refused, and
 *		anything else is accepted if nothing in its subtree is refused. That is
 *		only tolerable because expression_tree_walker() ends in an elog() for a
 *		node type it does not recognize, so a new one fails closed rather than
 *		being waved through -- and because the whole right-hand side is
 *		initialized and evaluated as one unit, so a node that is meaningful
 *		only relative to its parent (CaseTestExpr, say) always has its parent.
 *
 *		Aggref, GroupingFunc and WindowFunc are refused outright rather than
 *		left to the walk over their arguments, which would accept a
 *		row-independent count(*). Reaching here with one looks impossible --
 *		the parser bars aggregates and window functions from WHERE, a HAVING
 *		qual belongs to the Agg node, and an outer-level Aggref in a sublink
 *		becomes a PARAM_EXEC -- but this function is the entire safety
 *		argument for the pushdown, and it should read as a closed list rather
 *		than as one that happens to be complete because of facts proved
 *		elsewhere in the backend.
 */
static bool
redis_depends_on_row(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, Var))
		return true;
	if (IsA(node, Param))
		return ((Param *) node)->paramkind != PARAM_EXTERN;
	if (IsA(node, SubPlan) || IsA(node, AlternativeSubPlan) || IsA(node, SubLink))
		return true;
	if (IsA(node, Aggref) || IsA(node, GroupingFunc) || IsA(node, WindowFunc))
		return true;
	return expression_tree_walker(node, redis_depends_on_row, context);
}

/*
 * redisGetQual
 *		Decide whether a scan qual can be pushed down to Redis, and with what
 *		key: it must be key = <text value>, using TEXTEQ at a deterministic
 *		collation - see redis_pushdown_collation_ok().
 *
 *		The value can be a constant, or, when planstate is given, any
 *		expression that redis_depends_on_row() accepts and that is not
 *		volatile - an external parameter, as a prepared statement's generic
 *		plan or a PL/pgSQL variable supplies, or an expression over
 *		parameters and constants.
 *
 *		What makes that safe is that such a value is provably the same for
 *		every row the scan could return, so the one lookup made with it
 *		fetches exactly the rows the qual would have accepted. It is computed
 *		here, once, for that reason and no other.
 *
 *		The qual does also stay in the plan as a filter, but do not mistake
 *		that for the safety argument: a filter can only discard rows that
 *		were fetched, so it removes false positives and can do nothing
 *		whatever about a row the narrowed lookup never asked Redis for.
 *		Pushing a key down is exactly the direction in which rows go missing,
 *		and the filter would simply agree that the rows it never saw are
 *		absent. redis_depends_on_row() is therefore load-bearing for
 *		correctness on its own, and anything that widens what it accepts has
 *		to be judged on that basis.
 */
static void
redisGetQual(Node *node, TupleDesc tupdesc, PlanState *planstate,
			 char **key, char **value, bool *pushdown)
{
	*key = NULL;
	*value = NULL;
	*pushdown = false;

	if (!node)
		return;

	if (IsA(node, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) node;
		Node	   *left,
				   *right;
		Index		varattno;

		if (list_length(op->args) != 2)
			return;

		left = list_nth(op->args, 0);

		if (!IsA(left, Var))
			return;

		varattno = ((Var *) left)->varattno;

		right = list_nth(op->args, 1);

		/*
		 * Both of the paths below end in a byte-exact key lookup, the Const
		 * one and the evaluated-expression one, so the collation check has to
		 * sit ahead of both rather than inside either. inputcollid is the
		 * collation the equality operator itself will use, which is the one
		 * that decides whether equal values are necessarily equal bytes.
		 * See redis_pushdown_collation_ok() for why that matters.
		 */
		if (!redis_pushdown_collation_ok(op->inputcollid))
			return;

		if (IsA(right, Const))
		{
			if (((Const *) right)->consttype == TEXTOID) {
				/* And get the column and value... */
				*key = NameStr(TupleDescAttr(tupdesc, varattno - 1)->attname);
				*value = TextDatumGetCString(((Const *) right)->constvalue);

				/*
				 * We can push down this qual if: - The operatory is TEXTEQ - The
				 * qual is on the key column
				 */
				if (op->opfuncid == PROCID_TEXTEQ && strcmp(*key, "key") == 0)
					*pushdown = true;

				return;
			}
		}
		else if (planstate != NULL &&
				 op->opfuncid == PROCID_TEXTEQ &&
				 exprType(right) == TEXTOID &&
				 !redis_depends_on_row(right, NULL) &&
				 !contain_volatile_functions(right))
		{
			ExprState  *exprstate;
			Datum		datum;
			bool		isnull;

			*key = NameStr(TupleDescAttr(tupdesc, varattno - 1)->attname);
			if (strcmp(*key, "key") != 0)
				return;

			exprstate = ExecInitExpr((Expr *) right, planstate);
			datum = ExecEvalExpr(exprstate, planstate->ps_ExprContext, &isnull);

			/* key = NULL matches nothing; leave it to the filter */
			if (isnull)
				return;

			*value = TextDatumGetCString(datum);
			*pushdown = true;
			return;
		}
	}
	return;
}

/*
 * redis_text_in
 *		Turn a Redis string bound for a text-like column into the database
 *		encoding.
 *
 *		Redis stores bytes, and redis_fdw takes the text in it to be UTF-8:
 *		with convert on, the string is converted from UTF-8, which also
 *		rejects a string that is not valid UTF-8, or that holds a character
 *		the database encoding has no equivalent for. With convert
 *		off, it is passed through as before, only checked to be valid in the
 *		database encoding: the text input functions, and CStringGetTextDatum,
 *		take a C string as it is, so a value that is not valid would otherwise
 *		reach a text column unchecked. Values that are not text belong in a
 *		bytea column, which never comes here.
 *
 *		The result is NUL-terminated and may be s itself. Both checks reject
 *		a NUL byte, so its strlen() is its length. The scalar callers pass
 *		strlen(str), not the length Redis reported, because what they store
 *		stops at the first NUL byte; the array callers pass the Redis length,
 *		because cstring_to_text_with_len() would store all of it.
 */
static char *
redis_text_in(char *s, int len, bool convert)
{
	char	   *res;

	if (convert)
		res = pg_any_to_server(s, len, PG_UTF8);
	else
	{
		pg_verifymbstr(s, len, false);
		res = s;
	}

	if (res == s && s[len] != '\0')
		res = pnstrdup(s, len);

	return res;
}

/*
 * redis_text_out
 *		Turn a string in the database encoding into the bytes sent to Redis:
 *		UTF-8 with convert on, unchanged with it off. The result may be s
 *		itself; it is NUL-terminated if s was, or if it was converted.
 */
static char *
redis_text_out(char *s, int len, bool convert)
{
	if (!convert)
		return s;

	return pg_server_to_any(s, len, PG_UTF8);
}

/*
 * redis_output_string
 *		A column value as the C string sent to Redis: its output function's
 *		result, in Redis's encoding.
 */
static char *
redis_output_string(FmgrInfo *flinfo, Datum datum, bool convert)
{
	char	   *str = OutputFunctionCall(flinfo, datum);

	return redis_text_out(str, strlen(str), convert);
}

/*
 * redis_message_text
 *		A string in Redis's encoding - a key, a qual value, a prefix - made
 *		safe to quote in a message, which PostgreSQL takes to be in the
 *		database encoding.
 *
 *		With conversion off, or in a UTF-8 database, the two encodings are
 *		the same and s is returned as it is. Otherwise s is UTF-8 that the
 *		database encoding may not be able to hold, and converting it could
 *		fail while an error is being reported; so every non-ASCII byte is
 *		written as \xNN instead, which every server encoding can hold.
 */
static const char *
redis_message_text(const char *s, bool convert)
{
	StringInfoData buf;

	if (!convert || GetDatabaseEncoding() == PG_UTF8)
		return s;

	initStringInfo(&buf);
	for (const unsigned char *p = (const unsigned char *) s; *p; p++)
	{
		if (*p >= 0x80)
			appendStringInfo(&buf, "\\x%02x", *p);
		else
			appendStringInfoChar(&buf, (char) *p);
	}

	return buf.data;
}

/*
 * append_quoted_array_element
 *		Append str (of length len) to buf as a double-quoted,
 *		backslash-escaped PostgreSQL array literal element.
 */
static void
append_quoted_array_element(StringInfo buf, const char *str, int len,
							bool convert)
{
	char	   *quoted;
	char	   *crs;

	/*
	 * Check each element in full here, in the encoding it is in, because the
	 * literal is built as a C string and an element with a NUL byte would
	 * cut it short unseen; both checks reject one. The whole literal is
	 * converted later, by the caller of redis_array_to_text.
	 */
	if (convert)
		pg_verify_mbstr(PG_UTF8, str, len, false);
	else
		pg_verifymbstr(str, len, false);
	quoted = palloc(len * 2 + 3);
	crs = quoted;
	*crs++ = '"';
	for (int j = 0; j < len; j++)
	{
		if (str[j] == '"' || str[j] == '\\')
			*crs++ = '\\';
		*crs++ = str[j];
	}
	*crs++ = '"';
	*crs = '\0';
	appendStringInfoString(buf, quoted);
	pfree(quoted);
}

/*
 * redis_array_to_text
 *		Convert a Redis array reply to a PostgreSQL array literal string.
 *		Used for scalar text columns that receive array data from Redis.
 */
static char *
redis_array_to_text(redisReply *reply, int offset, int stride, bool convert)
{
	StringInfo	res = makeStringInfo();
	bool		need_sep = false;

	appendStringInfoChar(res, '{');
	for (int i = offset; i < reply->elements; i += stride)
	{
		redisReply *ir = reply->element[i];

		if (need_sep)
			appendStringInfoChar(res, ',');
		need_sep = true;

		if (ir->type == REDIS_REPLY_ARRAY)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("nested array returns not yet supported")));

		switch (ir->type)
		{
			case REDIS_REPLY_STATUS:
			case REDIS_REPLY_STRING:
				append_quoted_array_element(res, ir->str, ir->len, convert);
				break;
			case REDIS_REPLY_INTEGER:
				appendStringInfo(res, "%lld", ir->integer);
				break;
			case REDIS_REPLY_NIL:
				appendStringInfoString(res, "NULL");
				break;
			default:
				break;
		}
	}
	appendStringInfoChar(res, '}');

	return res->data;
}

/*
 * process_redis_array
 *		Build a text[] or bytea[] datum from a Redis array reply.
 *		For bytea, this preserves binary data including embedded NUL bytes.
 *		For text, converts from UTF-8 when convert is on (see redis_text_in).
 */
static Datum
process_redis_array(redisReply *reply, Oid elem_type, int offset, int stride,
					bool convert)
{
	Datum	   *elems;
	int			nelems = (reply->elements > offset)
		? ((reply->elements - offset + stride - 1) / stride)
		: 0;
	int			n = 0;
	ArrayType  *result;
	bool		is_bytea = (elem_type == BYTEAOID);
	bool		is_text = (elem_type == TEXTOID ||
						   elem_type == VARCHAROID ||
						   elem_type == BPCHAROID);
	Oid			typinput = InvalidOid;
	Oid			typioparam = InvalidOid;
	FmgrInfo	inputproc;
	int16		typlen;
	bool		typbyval;
	char		typalign;

	/*
	 * Redis hands every value back as text. text and bytea are converted
	 * directly; any other element type has no route in but its own input
	 * function, so look that up once rather than per element.
	 */
	if (!is_bytea && !is_text)
	{
		getTypeInputInfo(elem_type, &typinput, &typioparam);
		fmgr_info(typinput, &inputproc);
	}

	elems = (Datum *) palloc(sizeof(Datum) * nelems);

	for (int i = offset; i < reply->elements; i += stride, n++)
	{
		redisReply *ir = reply->element[i];

		if (ir->type == REDIS_REPLY_ARRAY)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("nested array returns not yet supported")));

		switch (ir->type)
		{
			case REDIS_REPLY_STATUS:
			case REDIS_REPLY_STRING:
				if (is_bytea)
				{
					bytea	   *bval = (bytea *) palloc(ir->len + VARHDRSZ);

					SET_VARSIZE(bval, ir->len + VARHDRSZ);
					memcpy(VARDATA(bval), ir->str, ir->len);
					elems[n] = PointerGetDatum(bval);
				}
				else if (is_text)
				{
					char	   *val = redis_text_in(ir->str, ir->len, convert);

					elems[n] = PointerGetDatum(cstring_to_text(val));
				}
				else
				{
					/*
					 * Converted when convert is on; with it off, passed to
					 * the input function unchecked, as before.
					 */
					char	   *val = convert ?
						redis_text_in(ir->str, ir->len, true) :
						pnstrdup(ir->str, ir->len);

					elems[n] = InputFunctionCall(&inputproc, val, typioparam, -1);
				}
				break;
			case REDIS_REPLY_INTEGER:
				{
					char		buf[64];
					int			len;

					len = snprintf(buf, sizeof(buf), "%lld", ir->integer);
					if (is_bytea)
					{
						bytea	   *bval = (bytea *) palloc(len + VARHDRSZ);

						SET_VARSIZE(bval, len + VARHDRSZ);
						memcpy(VARDATA(bval), buf, len);
						elems[n] = PointerGetDatum(bval);
					}
					else if (is_text)
					{
						elems[n] = PointerGetDatum(cstring_to_text_with_len(buf, len));
					}
					else
					{
						elems[n] = InputFunctionCall(&inputproc, buf, typioparam, -1);
					}
				}
				break;
			case REDIS_REPLY_NIL:
			default:
				/* Create an empty value for NULL/unknown types */
				if (is_bytea)
				{
					bytea	   *bval = (bytea *) palloc(VARHDRSZ);

					SET_VARSIZE(bval, VARHDRSZ);
					elems[n] = PointerGetDatum(bval);
				}
				else if (is_text)
				{
					elems[n] = PointerGetDatum(cstring_to_text(""));
				}
				else
					ereport(ERROR,
							(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
							 errmsg("unexpected NULL element in a Redis array reply")));
				break;
		}
	}

	get_typlenbyvalalign(elem_type, &typlen, &typbyval, &typalign);
	result = construct_array(elems, nelems, elem_type, typlen, typbyval, typalign);
	return PointerGetDatum(result);
}

static void
redisAddForeignUpdateTargets(PlannerInfo *root,
							 Index rtindex,
							 RangeTblEntry *target_rte,
							 Relation target_relation)
{
	Var		   *var;

	/* assumes that this isn't attisdropped */
	Form_pg_attribute attr =
		TupleDescAttr(RelationGetDescr(target_relation), 0);

#ifdef DEBUG
	elog(NOTICE, "redisAddForeignUpdateTargets");
#endif

	/*
	 * Code adapted from  postgres_fdw
	 *
	 * In Redis, we need the key name. It's the first column in the table
	 * regardless of the table type. Knowing the key, we can update or delete
	 * it.
	 */

	/* Make a Var representing the desired value */
	var = makeVar(rtindex,
				  1,
				  attr->atttypid,
				  attr->atttypmod,
				  attr->attcollation,
				  0);
	/* register it as a row-identity column needed by this target rel */
	add_row_identity_var(root, var, rtindex, REDISMODKEYNAME);
}

/*
 * redisPlanForeignModify
 *		Plan an insert/update/delete operation on a foreign table
 */
static List *
redisPlanForeignModify(PlannerInfo *root,
					   ModifyTable *plan,
					   Index resultRelation,
					   int subplan_index)
{
	CmdType		operation = plan->operation;
	RangeTblEntry *rte = planner_rt_fetch(resultRelation, root);
	Relation	rel;
	List	   *targetAttrs = NIL;
	List	   *array_elem_list = NIL;
	TupleDesc	tupdesc;
	Oid			array_element_type = InvalidOid;

#ifdef DEBUG
	elog(NOTICE, "redisPlanForeignModify");
#endif

	/*
	 * RETURNING list not supported
	 */
	if (plan->returningLists)
		elog(ERROR, "RETURNING is not supported by this FDW");

	rel = table_open(rte->relid, NoLock);
	tupdesc = RelationGetDescr(rel);

	/* if the second attribute exists and it's an array, get the element type */
	if (tupdesc->natts > 1)
	{
		Form_pg_attribute attr = TupleDescAttr(tupdesc, 1);

		array_element_type = get_element_type(attr->atttypid);
	}

	array_elem_list = lappend_oid(array_elem_list, array_element_type);


	if (operation == CMD_INSERT)
	{
		int			attnum;

		for (attnum = 1; attnum <= tupdesc->natts; attnum++)
		{
			Form_pg_attribute attr = TupleDescAttr(tupdesc, attnum - 1);

			if (!attr->attisdropped)
				targetAttrs = lappend_int(targetAttrs, attnum);
		}
	}
	else if (operation == CMD_UPDATE)
	{
#if PG_VERSION_NUM >= 160000
		/* code borrowed from mysql fdw */
		RelOptInfo *rrel = find_base_rel(root, resultRelation);
		Bitmapset  *tmpset = get_rel_all_updated_cols(root, rrel);
		int	colidx = -1;
#else
		/* modifiedCols in pg < 9.5 */
		Bitmapset  *tmpset = bms_copy(rte->updatedCols);
		AttrNumber	col;
#endif
#if PG_VERSION_NUM >= 160000
		while ((colidx = bms_next_member(tmpset, colidx)) >= 0)
#else
		while ((col = bms_first_member(tmpset)) >= 0)
#endif
		{
#if PG_VERSION_NUM >= 160000
			AttrNumber col = colidx + FirstLowInvalidHeapAttributeNumber;
#else
			col += FirstLowInvalidHeapAttributeNumber;
#endif
			if (col <= InvalidAttrNumber)		/* shouldn't happen */
				elog(ERROR, "system-column update is not supported");

			targetAttrs = lappend_int(targetAttrs, col);
		}
	}

	/* nothing extra needed for DELETE - all it needs is the resjunk column */
	table_close(rel, NoLock);

	return list_make2(targetAttrs, array_elem_list);
}

/*
 * redisBeginForeignModify
 *		Begin an insert/update/delete operation on a foreign table
 */
static void
redisBeginForeignModify(ModifyTableState *mtstate,
						ResultRelInfo *rinfo,
						List *fdw_private,
						int subplan_index,
						int eflags)
{
	redisTableOptions table_options;
	redisContext *context;
	RedisFdwModifyState *fmstate;
	Relation	rel = rinfo->ri_RelationDesc;
	ListCell   *lc;
	Oid			typefnoid;
	bool		isvarlena;
	CmdType		op = mtstate->operation;
	int			n_attrs;
	List	   *array_elem_list;

#ifdef DEBUG
	elog(NOTICE, "redisBeginForeignModify");
#endif

	/* Fetch options  */
	redisGetOptions(RelationGetRelid(rel),
					&table_options);

	fmstate = (RedisFdwModifyState *) palloc0(sizeof(RedisFdwModifyState));
	rinfo->ri_FdwState = fmstate;
	fmstate->rel = rel;
	fmstate->address = table_options.address;
	fmstate->port = table_options.port;
	fmstate->keyprefix = table_options.keyprefix;
	fmstate->keyprefix_len = table_options.keyprefix ? strlen(table_options.keyprefix) : 0;
	fmstate->keyset = table_options.keyset;
	fmstate->singleton_key = table_options.singleton_key;
	fmstate->batch_size = table_options.batch_size > 0 ? table_options.batch_size : 1;
	fmstate->convert_utf8 = table_options.convert_utf8;
	fmstate->singleton_key_len = table_options.singleton_key ? strlen(table_options.singleton_key) : 0;
	fmstate->table_type = table_options.table_type;
	fmstate->geo_ewkt = table_options.geo_ewkt;
	fmstate->target_attrs = (List *) list_nth(fdw_private, 0);

	n_attrs = list_length(fmstate->target_attrs);
	fmstate->p_flinfo = (FmgrInfo *) palloc0(sizeof(FmgrInfo) * (n_attrs + 1));
	fmstate->targetDims = (int *) palloc0(sizeof(int) * (n_attrs + 1));
	fmstate->val_types = (redis_val_type *) palloc0(sizeof(redis_val_type) * (n_attrs + 1));

	array_elem_list = (List *) list_nth(fdw_private, 1);
	fmstate->array_elem_type = list_nth_oid(array_elem_list, 0);
	fmstate->with_scores =
		redis_zset_has_scores_column(fmstate->table_type,
									 fmstate->singleton_key,
									 RelationGetDescr(rel)->natts);
	fmstate->scores_elem_type = InvalidOid;
	fmstate->scores_pidx = -1;

	/*
	 * The scores column's shape is known from the relation descriptor
	 * alone, so check it here rather than per row: a scalar column would
	 * otherwise reach DatumGetArrayTypeP() as though it were an array.
	 */
	if (fmstate->with_scores &&
		TupleDescAttr(RelationGetDescr(rel), 2)->attndims == 0)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("scores column must be an array")
				 ));

	fmstate->p_nums = 0;

	if (op == CMD_UPDATE || op == CMD_DELETE)
	{
		Plan	   *subplan = outerPlanState(mtstate)->plan;
		Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(rel), 0);		/* key is first */

		fmstate->keyAttno = ExecFindJunkAttributeInTlist(subplan->targetlist,
														 REDISMODKEYNAME);

		/*
		 * Classify key column type - needed for DELETE and UPDATE
		 * operations on singleton SET/ZSET tables with bytea members.
		 */
		fmstate->val_types[0] = classify_type(attr->atttypid);

		/*
		 * bytea key column not allowed for non-singleton tables. The
		 * INSERT/UPDATE loop below also checks this for its own target
		 * columns, but that loop doesn't run for DELETE, and a bytea key
		 * sent through the escaped-text OutputFunctionCall path (instead
		 * of the real binary bytes) would make DEL silently no-op while
		 * PostgreSQL reports success.
		 */
		if (fmstate->val_types[0] == REDIS_VAL_BYTEA && !fmstate->singleton_key)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("bytea key column not supported")));

		getTypeOutputInfo(attr->atttypid, &typefnoid, &isvarlena);
		fmgr_info(typefnoid, &fmstate->p_flinfo[fmstate->p_nums]);
		fmstate->p_nums++;
	}

	if (op == CMD_UPDATE || op == CMD_INSERT)
	{
		fmstate->targetDims = (int *) palloc0(sizeof(int) * (n_attrs + 1));

		foreach(lc, fmstate->target_attrs)
		{
			int			attnum = lfirst_int(lc);
			Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(rel), attnum - 1);
			Oid			elem = attr->attndims ?
			get_element_type(attr->atttypid) :
			attr->atttypid;

			/*
			 * most non-singleton table types require an array, not text as
			 * value
			 */
			if (op == CMD_UPDATE && attnum > 1 &&
				attr->attndims == 0 && !fmstate->singleton_key &&
				fmstate->table_type != PG_REDIS_SCALAR_TABLE)
			{
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				  errmsg("value update not supported for this type of table")
						 ));
			}

			/*
			 * Check for bytea columns and validate they're used appropriately.
			 * Bytea is supported for:
			 * - Scalar tables: value column (singleton or non-singleton)
			 * - Hash singleton tables: value column only (not the field/key column)
			 * - Set singleton tables: member column
			 * - Zset singleton tables: member column (not the score column)
			 * - List singleton tables: value column
			 */
			fmstate->val_types[fmstate->p_nums] = classify_type(attr->atttypid);
			if (fmstate->val_types[fmstate->p_nums] == REDIS_VAL_BYTEA)
			{
				/*
				 * bytea key column not allowed for non-singleton tables.
				 * For CMD_UPDATE this is already checked above (key
				 * classification runs for both CMD_UPDATE and CMD_DELETE);
				 * only CMD_INSERT still needs it here.
				 */
				if (attnum == 1 && !fmstate->singleton_key && op == CMD_INSERT)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("bytea key column not supported")));

				/* For hash singleton: field column (attnum 1) must be text */
				if (fmstate->singleton_key &&
					fmstate->table_type == PG_REDIS_HASH_TABLE &&
					attnum == 1)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("bytea not supported for hash field column")));
			}

			/*
			 * If the item is an array, store the output details for its
			 * element type, otherwise for the actual type. This saves us
			 * doing lookups later on.
			 */
			fmstate->targetDims[fmstate->p_nums] = attr->attndims;
			getTypeOutputInfo(elem, &typefnoid, &isvarlena);
			fmgr_info(typefnoid, &fmstate->p_flinfo[fmstate->p_nums]);

			if (fmstate->with_scores && attnum == 3)
			{
				fmstate->scores_pidx = fmstate->p_nums;
				fmstate->scores_elem_type = elem;
			}

			fmstate->p_nums++;
		}
	}

	/*
	 * Now do some sanity checking on the number of table attributes. Since we
	 * do these here we can assume everthing is OK when we do the per row
	 * functions.
	 */

	if (op == CMD_INSERT)
	{
		if (table_options.singleton_key)
		{
			int			expected_cols;

			if (table_options.table_type == PG_REDIS_ZSET_TABLE && fmstate->p_nums < 2)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("operation not supported for singleton zset "
								"table without priorities column")
						 ));

			switch (table_options.table_type)
			{
				case PG_REDIS_HASH_TABLE:
				case PG_REDIS_ZSET_TABLE:
					expected_cols = 2;
					break;
				case PG_REDIS_GEO_TABLE:
					expected_cols = table_options.geo_ewkt ? 2 : 3;
					break;
				default:
					expected_cols = 1;
					break;
			}

			if (fmstate->p_nums != expected_cols)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("table has incorrect number of columns: %d for type %d", fmstate->p_nums, table_options.table_type)
						 ));
		}
		else
		{
			int			expected_cols;

			expected_cols = redis_zset_has_scores_column(table_options.table_type,
														  table_options.singleton_key,
														  RelationGetDescr(rel)->natts) ? 3 : 2;

			if (fmstate->p_nums != expected_cols)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("table has incorrect number of columns")
						 ));
		}
	}
	else if (op == CMD_UPDATE)
	{
		if (table_options.singleton_key && fmstate->table_type == PG_REDIS_LIST_TABLE)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("update not supported for this type of table")
					 ));
	}
	else	/* DELETE */
	{
		if (table_options.singleton_key && fmstate->table_type == PG_REDIS_LIST_TABLE)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("delete not supported for this type of table")
					 ));
	}

	/*
	 * all the checks have been done but no actual work done or connections
	 * made. That makes this the right spot to return if we're doing explain
	 * only.
	 */

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	/* Connect to the server (via connection cache) */
	context = redis_get_connection(&table_options);

	fmstate->context = context;
}

static void
check_reply(redisReply *reply, redisContext *context, int allowed,
			int error_code, const char *message, const char *arg)
{
	char	   *err;
	char	   *xmessage;
	int         msglen;

	if (!reply)
	{
		err = pstrdup(context->errstr);

		/*
		 * Don't free context here - redis_discard_connection() discards it
		 * and reconnects on the next checkout.
		 */
		redis_discard_connection(context);
	}
	else if (reply->type == REDIS_REPLY_ERROR)
	{
		/*
		 * The connection is fine - Redis just refused the command - and the
		 * cache owns it, so leave it alone. Freeing it here would leave the
		 * cache holding a dangling pointer for the next statement to reuse.
		 */
		err = pstrdup(reply->str);
		freeReplyObject(reply);
	}
	else if (allowed != RTYPE_ANY && (allowed & RTYPE(reply->type)) == 0)
	{
		err = psprintf("unexpected reply type %d", reply->type);
		freeReplyObject(reply);
	}
	else
		return;

	msglen = strlen(message);
	xmessage = palloc(msglen + 6);
	strncpy(xmessage, message, msglen + 1);
	strcat(xmessage, ": %s");

	if (arg != NULL)
		ereport(ERROR,
				(errcode(error_code),
				 errmsg(xmessage, arg, err)
				 ));
	else
		ereport(ERROR,
				(errcode(error_code),
				 errmsg(xmessage, err)
				 ));
}

/*
 * redis_command_impl
 *		Execute a Redis command using redis_exec_argv for binary safety.
 *
 *		cmd/cmd_len: the Redis command and its length
 *		key/key_len: the Redis key and its length
 *		extra_arg/extra_len: optional argument between key and data
 *		           (e.g., field for HSET, score for ZADD), NULL/0 if not needed
 *		data/data_len: the data value and its length
 */
static redisReply *
redis_command_impl(redisContext *context,
				   const char *cmd, size_t cmd_len,
				   const char *key, size_t key_len,
				   const char *extra_arg, size_t extra_len,
				   const char *data, size_t data_len)
{
	const char *argv[4];
	size_t		argvlen[4];
	int			argc = 0;

	argv[argc] = cmd;
	argvlen[argc] = cmd_len;
	argc++;

	argv[argc] = key;
	argvlen[argc] = key_len;
	argc++;

	if (extra_arg != NULL)
	{
		argv[argc] = extra_arg;
		argvlen[argc] = extra_len;
		argc++;
	}

	argv[argc] = data;
	argvlen[argc] = data_len;
	argc++;

	return redis_exec_argv(context, argc, argv, argvlen);
}

/*
 * redis_command macro
 *		Wrapper that computes command length at compile time for string literals.
 */
#define redis_command(ctx, cmd, key, key_len, extra, extra_len, data, data_len) \
	redis_command_impl(ctx, cmd, sizeof(cmd) - 1, key, key_len, extra, extra_len, data, data_len)

/*
 * redis_command1_impl / redis_command2_impl
 *		Execute a Redis command with 1 or 2 binary-safe arguments after the
 *		command name, via redis_exec_argv. Use these for commands like
 *		"EXISTS key", "SISMEMBER key member", "RENAME key newkey" -
 *		redis_command_impl() above always appends a mandatory "data"
 *		argument, so it can't express these shapes.
 */
static redisReply *
redis_command1_impl(redisContext *context,
					 const char *cmd, size_t cmd_len,
					 const char *arg1, size_t arg1_len)
{
	const char *argv[2] = {cmd, arg1};
	size_t		argvlen[2] = {cmd_len, arg1_len};

	return redis_exec_argv(context, 2, argv, argvlen);
}

static redisReply *
redis_command2_impl(redisContext *context,
					 const char *cmd, size_t cmd_len,
					 const char *arg1, size_t arg1_len,
					 const char *arg2, size_t arg2_len)
{
	const char *argv[3] = {cmd, arg1, arg2};
	size_t		argvlen[3] = {cmd_len, arg1_len, arg2_len};

	return redis_exec_argv(context, 3, argv, argvlen);
}

/*
 * classify_type
 *		Determine how to extract string data from a datum of the given type.
 *
 *		NAMEOID is deliberately not bucketed here: "name" is a fixed
 *		64-byte NUL-padded C string, not a varlena, so it must go through
 *		OutputFunctionCall() like any other non-text type rather than being
 *		treated as VARDATA_ANY/VARSIZE_ANY_EXHDR-compatible.
 */
static inline redis_val_type
classify_type(Oid typid)
{
	switch (typid)
	{
		case TEXTOID:
		case VARCHAROID:
		case BPCHAROID:
			return REDIS_VAL_TEXT;
		case BYTEAOID:
			return REDIS_VAL_BYTEA;
		default:
			return REDIS_VAL_OTHER;
	}
}

/*
 * redis_zset_has_scores_column
 *		A non-singleton zset table may declare a 3rd column holding a
 *		parallel array of member scores, alongside the usual key and
 *		members-array columns.
 */
static inline bool
redis_zset_has_scores_column(redis_table_type table_type,
							  const char *singleton_key, int natts)
{
	return table_type == PG_REDIS_ZSET_TABLE &&
		!singleton_key &&
		natts == 3;
}

/*
 * get_datum_as_string
 *		Extract string data and length from a datum based on its type category.
 *		For text-like types, extracts varlena data directly.
 *		For bytea, extracts raw binary data.
 *		For other types, uses OutputFunctionCall (caller must ensure result is pfree'd).
 */
static void
get_datum_as_string(Datum datum, redis_val_type valtype, bool convert,
					FmgrInfo *flinfo, const char **data, size_t *len)
{
	switch (valtype)
	{
		case REDIS_VAL_TEXT:
			{
				text	   *t = DatumGetTextPP(datum);
				char	   *str = VARDATA_ANY(t);

				*data = str;
				*len = VARSIZE_ANY_EXHDR(t);
				if (convert)
				{
					char	   *conv = redis_text_out(str, *len, true);

					if (conv != str)
					{
						*data = conv;
						*len = strlen(conv);
					}
				}
			}
			break;
		case REDIS_VAL_BYTEA:
			{
				bytea	   *b = DatumGetByteaPP(datum);

				*data = VARDATA_ANY(b);
				*len = VARSIZE_ANY_EXHDR(b);
			}
			break;
		case REDIS_VAL_OTHER:
		default:
			{
				char	   *str = redis_output_string(flinfo, datum, convert);

				*data = str;
				*len = strlen(str);
			}
			break;
	}
}

/*
 * redisExecForeignInsert
 *		Insert one row into a foreign table
 */
static TupleTableSlot *
redisExecForeignInsert(EState *estate,
					   ResultRelInfo *rinfo,
					   TupleTableSlot *slot,
					   TupleTableSlot *planSlot)
{
	RedisFdwModifyState *fmstate =
	(RedisFdwModifyState *) rinfo->ri_FdwState;
	redisContext *context = fmstate->context;
	redisReply *sreply = NULL;
	bool		isnull;
	Datum		key;
	const char *key_data;
	size_t		key_len;
	char	   *keyval = NULL;	/* for error messages only */

#ifdef DEBUG
	elog(NOTICE, "redisExecForeignInsert");
#endif

	key = slot_getattr(slot, 1, &isnull);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("cannot insert NULL key into a Redis table")
				 ));
	get_datum_as_string(key, fmstate->val_types[0], fmstate->convert_utf8,
						&fmstate->p_flinfo[0], &key_data, &key_len);

	if (fmstate->singleton_key)
	{
		Datum		extra = 0;
		Datum		extra2 = 0;

		/*
		 * Check if key is there using EXISTS / HEXISTS / SISMEMBER / ZRANK.
		 * It is not an error for a list type singleton as they don't have to
		 * be unique. Geo sets are zsets internally, so ZRANK works for them
		 * too.
		 */

		switch (fmstate->table_type)
		{
			case PG_REDIS_SCALAR_TABLE:
				sreply = redis_exec(context, "EXISTS %s",		/* 1 or 0 */
									  fmstate->singleton_key);
				break;
			case PG_REDIS_HASH_TABLE:
				sreply = redis_command(context, "HEXISTS",		/* 1 or 0 */
									   fmstate->singleton_key, fmstate->singleton_key_len,
									   NULL, 0, key_data, key_len);
				break;
			case PG_REDIS_SET_TABLE:
				sreply = redis_command(context, "SISMEMBER",	/* 1 or 0 */
									   fmstate->singleton_key, fmstate->singleton_key_len,
									   NULL, 0, key_data, key_len);
				break;
			case PG_REDIS_ZSET_TABLE:
			case PG_REDIS_GEO_TABLE:
				sreply = redis_command(context, "ZRANK",		/* n or nil */
									   fmstate->singleton_key, fmstate->singleton_key_len,
									   NULL, 0, key_data, key_len);
				break;
			case PG_REDIS_LIST_TABLE:
			default:
				break;
		}

		if (fmstate->table_type != PG_REDIS_LIST_TABLE)
		{
			bool		ok = true;

			check_reply(sreply, context, RTYPE(REDIS_REPLY_INTEGER) | RTYPE(REDIS_REPLY_NIL),
						ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
						"failed checking key existence", NULL);

			if (fmstate->table_type != PG_REDIS_ZSET_TABLE &&
				fmstate->table_type != PG_REDIS_GEO_TABLE)
				ok = sreply->type == REDIS_REPLY_INTEGER &&
					sreply->integer == 0;
			else
				ok = sreply->type == REDIS_REPLY_NIL;

			freeReplyObject(sreply);

			if (!ok)
			{
				/* Get keyval only for error message */
				if (fmstate->table_type == PG_REDIS_SCALAR_TABLE)
					keyval = fmstate->singleton_key;
				else
					keyval = redis_output_string(&fmstate->p_flinfo[0], key, fmstate->convert_utf8);
				ereport(ERROR,
						(errcode(ERRCODE_UNIQUE_VIOLATION),
						 errmsg("key already exists: %s", redis_message_text(keyval, fmstate->convert_utf8))));
			}
		}

		/* if OK add the value using SET / HSET / SADD / ZADD / RPUSH */

		/* get the second value for appropriate table types */

		if (fmstate->table_type == PG_REDIS_ZSET_TABLE ||
			fmstate->table_type == PG_REDIS_HASH_TABLE ||
			(fmstate->table_type == PG_REDIS_GEO_TABLE && fmstate->geo_ewkt))
		{
			extra = slot_getattr(slot, 2, &isnull);	/* score / value / point */
			if (isnull)
				ereport(ERROR,
						(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
						 errmsg("cannot insert NULL value into a Redis table")
						 ));
		}
		else if (fmstate->table_type == PG_REDIS_GEO_TABLE)
		{
			bool		isnull2;

			extra = slot_getattr(slot, 2, &isnull);		/* lat */
			extra2 = slot_getattr(slot, 3, &isnull2);	/* long */
			if (isnull || isnull2)
				ereport(ERROR,
						(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
						 errmsg("cannot insert NULL coordinates into a Redis geo table")));
		}

		switch (fmstate->table_type)
		{
			case PG_REDIS_SCALAR_TABLE:
				sreply = redis_command(context, "SET",
									   fmstate->singleton_key, fmstate->singleton_key_len,
									   NULL, 0, key_data, key_len);
				break;
			case PG_REDIS_SET_TABLE:
				sreply = redis_command(context, "SADD",
									   fmstate->singleton_key, fmstate->singleton_key_len,
									   NULL, 0, key_data, key_len);
				break;
			case PG_REDIS_LIST_TABLE:
				sreply = redis_command(context, "RPUSH",
									   fmstate->singleton_key, fmstate->singleton_key_len,
									   NULL, 0, key_data, key_len);
				break;
			case PG_REDIS_HASH_TABLE:
				{
					const char *val_data;
					size_t		val_len;

					get_datum_as_string(extra, fmstate->val_types[1], fmstate->convert_utf8,
										&fmstate->p_flinfo[1], &val_data, &val_len);
					sreply = redis_command(context, "HSET",
										   fmstate->singleton_key, fmstate->singleton_key_len,
										   key_data, key_len, val_data, val_len);
				}
				break;
			case PG_REDIS_ZSET_TABLE:
				{
					const char *extra_data;
					size_t		extra_len;

					/* score comes BEFORE value in ZADD */
					get_datum_as_string(extra, fmstate->val_types[1], fmstate->convert_utf8,
										&fmstate->p_flinfo[1], &extra_data, &extra_len);
					sreply = redis_command(context, "ZADD",
										   fmstate->singleton_key, fmstate->singleton_key_len,
										   extra_data, extra_len, key_data, key_len);
				}
				break;
			case PG_REDIS_GEO_TABLE:
				{
					const char *lat_data,
							   *long_data;
					size_t		lat_len,
								long_len;
					const char *argv[5];
					size_t		argvlen[5];

					if (fmstate->geo_ewkt)
					{
						char	   *point_text = fmstate->val_types[1] == REDIS_VAL_TEXT ?
							TextDatumGetCString(extra) :
							OutputFunctionCall(&fmstate->p_flinfo[1], extra);

						redis_parse_ewkt_point(point_text,
												&long_data, &long_len,
												&lat_data, &lat_len);
					}
					else
					{
						get_datum_as_string(extra, fmstate->val_types[1], fmstate->convert_utf8,
											&fmstate->p_flinfo[1],
											&lat_data, &lat_len);
						get_datum_as_string(extra2, fmstate->val_types[2], fmstate->convert_utf8,
											&fmstate->p_flinfo[2],
											&long_data, &long_len);
					}

					redis_check_geo_coords(long_data, long_len, lat_data, lat_len);

					/* GEOADD key longitude latitude member */
					argv[0] = "GEOADD";
					argvlen[0] = 6;
					argv[1] = fmstate->singleton_key;
					argvlen[1] = fmstate->singleton_key_len;
					argv[2] = long_data;
					argvlen[2] = long_len;
					argv[3] = lat_data;
					argvlen[3] = lat_len;
					argv[4] = key_data;
					argvlen[4] = key_len;
					sreply = redis_exec_argv(context, 5, argv, argvlen);
				}
				break;
			default:
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("insert not supported for this type of table")
						 ));
		}

		/*
		 * Get keyval for error message only if needed. In a singleton-key
		 * table it is a member, field or element of the key, not a key.
		 */
		keyval = redis_output_string(&fmstate->p_flinfo[0], key, fmstate->convert_utf8);
		check_reply(sreply, context, RTYPE(REDIS_REPLY_INTEGER) | RTYPE(REDIS_REPLY_STATUS), ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
					"cannot insert %s",
					psprintf("%s into key %s",
							 redis_message_text(keyval, fmstate->convert_utf8),
							 redis_message_text(fmstate->singleton_key, fmstate->convert_utf8)));
		freeReplyObject(sreply);
	}
	else /* if not a singleton key table */
	{
		int			nitems;
		Datum	   *elements;
		bool	   *nulls;
		int16		typlen;
		bool		typbyval;
		char		typalign;
		redis_val_type elem_valtype;
		bool		is_array = fmstate->array_elem_type != InvalidOid;
		Datum		value = slot_getattr(slot, 2, &isnull);
		Datum	   *score_elements = NULL;
		bool	   *score_nulls = NULL;
		int			nscores = 0;
		redis_val_type score_valtype = REDIS_VAL_OTHER;

		/* For non-singleton, get keyval for prefix checks and error messages */
		keyval = redis_output_string(&fmstate->p_flinfo[0], key, fmstate->convert_utf8);

		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("cannot insert NULL into a Redis table")
					 ));

		if (is_array && fmstate->table_type == PG_REDIS_SCALAR_TABLE)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot insert array into into a Redis scalar table")
					 ));
		else if (!is_array && fmstate->table_type != PG_REDIS_SCALAR_TABLE)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("cannot insert into this type of Redis table - needs an array")
					 ));

		/* make sure the key has the right prefix, if any */
		if (fmstate->keyprefix &&
			(key_len < fmstate->keyprefix_len ||
			 strncmp(key_data, fmstate->keyprefix,
					 fmstate->keyprefix_len) != 0))
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("key '%s' does not match table key prefix '%s'",
							redis_message_text(keyval, fmstate->convert_utf8), redis_message_text(fmstate->keyprefix, fmstate->convert_utf8))
					 ));

		/*
		 * Check if key is there using EXISTS. A scalar needs no separate
		 * check: its SET ... NX below refuses an existing key itself, in the
		 * same round trip and atomically.
		 */
		if (fmstate->table_type != PG_REDIS_SCALAR_TABLE)
		{
			const char *argv[2] = {"EXISTS", key_data};
			size_t		argvlen[2] = {6, key_len};

			sreply = redis_exec_argv(context, 2, argv, argvlen);
			check_reply(sreply, context, RTYPE(REDIS_REPLY_INTEGER), ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
						"failed checking key existence", NULL);

			if (sreply->type != REDIS_REPLY_INTEGER || sreply->integer != 0)
			{
				freeReplyObject(sreply);
				ereport(ERROR,
						(errcode(ERRCODE_UNIQUE_VIOLATION),
						 errmsg("key already exists: %s", redis_message_text(keyval, fmstate->convert_utf8))));
			}

			freeReplyObject(sreply);
		}

		/* if OK add values using SET / HSET / SADD / ZADD / RPUSH */

		if (fmstate->table_type == PG_REDIS_SCALAR_TABLE)
		{
		}
		else
		{
			int			i;

			get_typlenbyvalalign(fmstate->array_elem_type,
								 &typlen, &typbyval, &typalign);

			deconstruct_array(DatumGetArrayTypeP(value),
							  fmstate->array_elem_type, typlen, typbyval,
							  typalign, &elements, &nulls,
							  &nitems);

			if (nitems == 0)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("cannot store empty list in a Redis table")
						 ));

			if (fmstate->table_type == PG_REDIS_HASH_TABLE && nitems % 2 != 0)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("cannot decompose odd number of items into a Redis hash")
						 ));

			elem_valtype = classify_type(fmstate->array_elem_type);

			for (i = 0; i < nitems; i++)
			{
				if (nulls[i])
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("cannot insert NULL into a Redis table")
							 ));
			}

			if (fmstate->with_scores)
			{
				bool		snull;
				Datum		sval = slot_getattr(slot, 3, &snull);
				int16		stlen;
				bool		stbyval;
				char		stalign;
				int			si;

				if (snull)
					ereport(ERROR,
							(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
							 errmsg("cannot insert NULL into a Redis table"),
							 errhint("A zset table's members and scores columns are written as a pair.")));

				get_typlenbyvalalign(fmstate->scores_elem_type,
									 &stlen, &stbyval, &stalign);
				deconstruct_array(DatumGetArrayTypeP(sval),
								  fmstate->scores_elem_type, stlen, stbyval,
								  stalign, &score_elements, &score_nulls,
								  &nscores);

				if (nscores != nitems)
					ereport(ERROR,
							(errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
							 errmsg("members and scores arrays must have the same length"),
							 errdetail("members has %d elements, scores has %d",
									   nitems, nscores)));

				for (si = 0; si < nscores; si++)
					if (score_nulls[si])
						ereport(ERROR,
								(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
								 errmsg("cannot insert NULL into a Redis table")));

				score_valtype = classify_type(fmstate->scores_elem_type);
			}
		}

		switch (fmstate->table_type)
		{
			case PG_REDIS_SCALAR_TABLE:
				{
					const char *data;
					size_t		len;
					const char *argv[4];
					size_t		argvlen[4];

					get_datum_as_string(value, fmstate->val_types[1], fmstate->convert_utf8,
										&fmstate->p_flinfo[1], &data, &len);
					argv[0] = "SET";
					argvlen[0] = 3;
					argv[1] = key_data;
					argvlen[1] = key_len;
					argv[2] = data;
					argvlen[2] = len;
					argv[3] = "NX";
					argvlen[3] = 2;
					sreply = redis_exec_argv(context, 4, argv, argvlen);
					check_reply(sreply, context,
								RTYPE(REDIS_REPLY_STATUS) | RTYPE(REDIS_REPLY_NIL),
								ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
								"could not add key %s", redis_message_text(keyval, fmstate->convert_utf8));
					if (sreply->type == REDIS_REPLY_NIL)
					{
						freeReplyObject(sreply);
						ereport(ERROR,
								(errcode(ERRCODE_UNIQUE_VIOLATION),
								 errmsg("key already exists: %s", redis_message_text(keyval, fmstate->convert_utf8))));
					}
					freeReplyObject(sreply);
				}
				break;
			case PG_REDIS_SET_TABLE:
				{
					/* all members in one variadic SADD: one round trip */
					int			argc = 2 + nitems;
					const char **argv = (const char **) palloc(sizeof(char *) * argc);
					size_t	   *argvlen = (size_t *) palloc(sizeof(size_t) * argc);
					int			i;

					argv[0] = "SADD";
					argvlen[0] = 4;
					argv[1] = key_data;
					argvlen[1] = key_len;
					for (i = 0; i < nitems; i++)
						get_datum_as_string(elements[i], elem_valtype, fmstate->convert_utf8,
											&fmstate->p_flinfo[1],
											&argv[2 + i], &argvlen[2 + i]);
					sreply = redis_exec_argv(context, argc, argv, argvlen);
					check_reply(sreply, context, RTYPE(REDIS_REPLY_INTEGER),
								ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
								"could not add set member", NULL);
					freeReplyObject(sreply);
				}
				break;
			case PG_REDIS_LIST_TABLE:
				{
					/* all elements, in order, in one variadic RPUSH */
					int			argc = 2 + nitems;
					const char **argv = (const char **) palloc(sizeof(char *) * argc);
					size_t	   *argvlen = (size_t *) palloc(sizeof(size_t) * argc);
					int			i;

					argv[0] = "RPUSH";
					argvlen[0] = 5;
					argv[1] = key_data;
					argvlen[1] = key_len;
					for (i = 0; i < nitems; i++)
						get_datum_as_string(elements[i], elem_valtype, fmstate->convert_utf8,
											&fmstate->p_flinfo[1],
											&argv[2 + i], &argvlen[2 + i]);
					sreply = redis_exec_argv(context, argc, argv, argvlen);
					check_reply(sreply, context, RTYPE(REDIS_REPLY_INTEGER),
								ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
								"could not add value", NULL);
					freeReplyObject(sreply);
				}
				break;
			case PG_REDIS_HASH_TABLE:
				{
					/* all field/value pairs in one variadic HSET */
					int			argc = 2 + nitems;
					const char **argv = (const char **) palloc(sizeof(char *) * argc);
					size_t	   *argvlen = (size_t *) palloc(sizeof(size_t) * argc);
					int			i;

					argv[0] = "HSET";
					argvlen[0] = 4;
					argv[1] = key_data;
					argvlen[1] = key_len;
					for (i = 0; i < nitems; i++)
						get_datum_as_string(elements[i], elem_valtype, fmstate->convert_utf8,
											&fmstate->p_flinfo[1],
											&argv[2 + i], &argvlen[2 + i]);
					sreply = redis_exec_argv(context, argc, argv, argvlen);
					check_reply(sreply, context, RTYPE(REDIS_REPLY_INTEGER),
								ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
								"could not add hash field", NULL);
					freeReplyObject(sreply);
				}
				break;
			case PG_REDIS_ZSET_TABLE:
				{
					int			i;
					int			ibuff_len;
					char		ibuff[100];
					int			zargc = 2 + 2 * nitems;
					const char **zargv = (const char **) palloc(sizeof(char *) * zargc);
					size_t	   *zargvlen = (size_t *) palloc(sizeof(size_t) * zargc);

					zargv[0] = "ZADD";
					zargvlen[0] = 4;
					zargv[1] = key_data;
					zargvlen[1] = key_len;

					for (i = 0; i < nitems; i++)
					{
						const char *data;
						size_t		len;
						const char *score_data;
						size_t		score_len;

						if (fmstate->with_scores)
							get_datum_as_string(score_elements[i], score_valtype, fmstate->convert_utf8,
												&fmstate->p_flinfo[fmstate->scores_pidx],
												&score_data, &score_len);
						else
						{
							ibuff_len = sprintf(ibuff, "%d", i);
							score_data = pnstrdup(ibuff, ibuff_len);
							score_len = ibuff_len;
						}

						/* score comes BEFORE value in ZADD */
						get_datum_as_string(elements[i], elem_valtype, fmstate->convert_utf8,
											&fmstate->p_flinfo[1], &data, &len);

						zargv[2 + 2 * i] = score_data;
						zargvlen[2 + 2 * i] = score_len;
						zargv[2 + 2 * i + 1] = data;
						zargvlen[2 + 2 * i + 1] = len;
					}

					/*
					 * All members go in a single ZADD: Redis parses every
					 * score before adding any member, so an invalid score
					 * fails the whole command and the key is never created,
					 * instead of leaving a half-built key behind for the
					 * retry to trip over.
					 */
					sreply = redis_exec_argv(context, zargc, zargv, zargvlen);
					check_reply(sreply, context, RTYPE(REDIS_REPLY_INTEGER),
								ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
								"could not add zset members", NULL);
					freeReplyObject(sreply);
				}
				break;
			default:
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("insert not supported for this type of table")
						 ));
		}

		/* if it's a keyset organized table, add key to keyset using SADD */

		if (fmstate->keyset)
		{
			sreply = redis_command2(context, "SADD",
									fmstate->keyset, strlen(fmstate->keyset),
									keyval, strlen(keyval));
			check_reply(sreply, context, RTYPE(REDIS_REPLY_INTEGER),
						ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
						"could not add keyset element %s", redis_message_text(keyval, fmstate->convert_utf8));
			freeReplyObject(sreply);
		}
	}
	return slot;
}

/*
 * redisExecForeignDelete
 *		Delete one row from a foreign table
 */
static TupleTableSlot *
redisExecForeignDelete(EState *estate,
					   ResultRelInfo *rinfo,
					   TupleTableSlot *slot,
					   TupleTableSlot *planSlot)
{
	RedisFdwModifyState *fmstate =
	(RedisFdwModifyState *) rinfo->ri_FdwState;
	redisContext *context = fmstate->context;
	redisReply *reply = NULL;
	bool		isNull;
	Datum		datum;
	char	   *keyval = NULL;
	const char *key_data;
	size_t		key_len;

#ifdef DEBUG
	elog(NOTICE, "redisExecForeignDelete");
#endif

	/* Get the key that was passed up as a resjunk column */
	datum = ExecGetJunkAttribute(planSlot,
								 fmstate->keyAttno,
								 &isNull);

	/* Get key data for Redis command */
	get_datum_as_string(datum, fmstate->val_types[0], fmstate->convert_utf8,
						&fmstate->p_flinfo[0], &key_data, &key_len);

	/* Get text representation for error messages */
	keyval = redis_output_string(&fmstate->p_flinfo[0], datum, fmstate->convert_utf8);

	if (fmstate->singleton_key)
	{
		switch (fmstate->table_type)
		{
			case PG_REDIS_SCALAR_TABLE:
				reply = redis_exec(context, "DEL %s",
									 fmstate->singleton_key);
				break;
			case PG_REDIS_SET_TABLE:
				reply = redis_command(context, "SREM",
									  fmstate->singleton_key, fmstate->singleton_key_len,
									  NULL, 0, key_data, key_len);
				break;
			case PG_REDIS_HASH_TABLE:
				reply = redis_command(context, "HDEL",
									  fmstate->singleton_key, fmstate->singleton_key_len,
									  NULL, 0, key_data, key_len);
				break;
			case PG_REDIS_ZSET_TABLE:
			case PG_REDIS_GEO_TABLE:
				/* geo sets are zsets internally, so ZREM works for them too */
				reply = redis_command(context, "ZREM",
									  fmstate->singleton_key, fmstate->singleton_key_len,
									  NULL, 0, key_data, key_len);
				break;
			default:
				/* Note: List table has already generated an error */
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("delete not supported for this type of table")
						 ));
		}
	}
	else	/* not a singleton */
	{
		/* use DEL regardless of table type */
		reply = redis_command1(context, "DEL", keyval, strlen(keyval));
	}

	check_reply(reply, context, RTYPE(REDIS_REPLY_INTEGER),
				ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
				"failed to delete key %s", redis_message_text(keyval, fmstate->convert_utf8));
	freeReplyObject(reply);

	if (fmstate->keyset)
	{
		reply = redis_command2(context, "SREM",
								fmstate->keyset, strlen(fmstate->keyset),
								keyval, strlen(keyval));

		check_reply(reply, context, RTYPE(REDIS_REPLY_INTEGER),
					ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
					"failed to delete keyset element %s", redis_message_text(keyval, fmstate->convert_utf8));
		freeReplyObject(reply);

	}

	return slot;
}

/*
 * redis_geo_fill_missing_coords
 *		If either lat or lon is not already set (i.e. that coordinate wasn't
 *		part of this UPDATE), fetch the member's current position with
 *		GEOPOS and fill in whichever of the two is missing.
 */
static void
redis_geo_fill_missing_coords(redisContext *context, RedisFdwModifyState *fmstate,
							  const char *member_data, size_t member_len,
							  char *keyval,
							  const char **lat, size_t *lat_len,
							  const char **lon, size_t *lon_len)
{
	redisReply *posreply;
	redisReply *pos;

	if (*lat && *lon)
		return;

	posreply = redis_command(context, "GEOPOS",
							 fmstate->singleton_key, fmstate->singleton_key_len,
							 NULL, 0, member_data, member_len);
	check_reply(posreply, context, RTYPE(REDIS_REPLY_ARRAY),
				ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
				"getting position for key %s", redis_message_text(keyval, fmstate->convert_utf8));

	/*
	 * check_reply only rejects a NULL reply and REDIS_REPLY_ERROR, so the
	 * shape is still unverified: GEOPOS answers with an array carrying one
	 * entry per member asked about.
	 */
	if (posreply->type != REDIS_REPLY_ARRAY || posreply->elements < 1)
	{
		freeReplyObject(posreply);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
				 errmsg("unexpected reply shape from GEOPOS for key %s", redis_message_text(keyval, fmstate->convert_utf8))));
	}

	pos = posreply->element[0];
	if (pos->type != REDIS_REPLY_ARRAY)
	{
		/* a nil entry means the member is no longer in the index */
		freeReplyObject(posreply);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
				 errmsg("could not find current position for key %s", redis_message_text(keyval, fmstate->convert_utf8))));
	}

	/*
	 * RESP2 returns the coordinates as strings; see the geo scan path in
	 * redisIterateForeignScan for why that assumption is safe here.
	 */
	if (pos->elements != 2 ||
		pos->element[0]->type != REDIS_REPLY_STRING ||
		pos->element[1]->type != REDIS_REPLY_STRING)
	{
		freeReplyObject(posreply);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_REPLY),
				 errmsg("unexpected reply shape from GEOPOS for key %s", redis_message_text(keyval, fmstate->convert_utf8))));
	}

	if (!*lon)
	{
		*lon = pstrdup(pos->element[0]->str);
		*lon_len = pos->element[0]->len;
	}
	if (!*lat)
	{
		*lat = pstrdup(pos->element[1]->str);
		*lat_len = pos->element[1]->len;
	}
	freeReplyObject(posreply);
}

/*
 * redis_format_ewkt_point
 *		Format a GEOPOS longitude/latitude pair as EWKT text,
 *		e.g. "SRID=4326;POINT(13.361389 38.115556)", so it can be cast
 *		directly to a PostGIS geometry(Point, 4326).
 */
static char *
redis_format_ewkt_point(const char *long_str, const char *lat_str)
{
	size_t		len = strlen(long_str) + strlen(lat_str) + 32;
	char	   *result = palloc(len);

	snprintf(result, len, "SRID=4326;POINT(%s %s)", long_str, lat_str);
	return result;
}

/*
 * redis_parse_ewkt_point
 *		Parse EWKT point text, optionally prefixed with "SRID=4326;", into
 *		separate longitude/latitude text values suitable for GEOADD. Any
 *		SRID given must be 4326, since that's the coordinate system Redis's
 *		GEOADD/GEOPOS use.
 */
static void
redis_parse_ewkt_point(const char *text,
					   const char **lon, size_t *lon_len,
					   const char **lat, size_t *lat_len)
{
	const char *p = text;
	char	   *endptr;
	double		londbl,
				latdbl;
	char	   *lonbuf;
	char	   *latbuf;

	while (isspace((unsigned char) *p))
		p++;

	if (pg_strncasecmp(p, "SRID=", 5) == 0)
	{
		long		srid;

		p += 5;
		srid = strtol(p, &endptr, 10);
		if (endptr == p || *endptr != ';')
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
					 errmsg("invalid geo point value: \"%s\"", text)));
		if (srid != 4326)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported SRID %ld in geo point value: only 4326 is supported", srid)));
		p = endptr + 1;
		while (isspace((unsigned char) *p))
			p++;
	}

	if (pg_strncasecmp(p, "POINT", 5) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid geo point value: \"%s\"", text)));
	p += 5;

	while (isspace((unsigned char) *p))
		p++;
	if (*p != '(')
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid geo point value: \"%s\"", text)));
	p++;

	londbl = strtod(p, &endptr);
	if (endptr == p)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid geo point value: \"%s\"", text)));
	p = endptr;

	while (isspace((unsigned char) *p))
		p++;

	latdbl = strtod(p, &endptr);
	if (endptr == p)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid geo point value: \"%s\"", text)));
	p = endptr;

	while (isspace((unsigned char) *p))
		p++;
	if (*p != ')')
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid geo point value: \"%s\"", text)));

	lonbuf = palloc(64);
	snprintf(lonbuf, 64, "%.17g", londbl);
	*lon = lonbuf;
	*lon_len = strlen(lonbuf);

	latbuf = palloc(64);
	snprintf(latbuf, 64, "%.17g", latdbl);
	*lat = latbuf;
	*lat_len = strlen(latbuf);
}

/*
 * Redis's own limits for GEOADD, inclusive. Latitudes stop short of the
 * poles because Redis stores positions in the Web Mercator projection.
 */
#define REDIS_GEO_LONG_MAX	180.0
#define REDIS_GEO_LAT_MAX	85.05112878

/*
 * redis_check_geo_coords
 *		Refuse coordinates GEOADD would reject, before sending them, so the
 *		error says what is wrong in PostgreSQL's terms. Redis rejects NaN only
 *		as "not a valid float", and an out-of-range or infinite value as an
 *		invalid pair that does not say which one or what the limits are. Text
 *		that does not parse as a number is left for Redis to reject.
 */
static void
redis_check_geo_coords(const char *lon, size_t lon_len,
					   const char *lat, size_t lat_len)
{
	char	   *lonstr = pnstrdup(lon, lon_len);
	char	   *latstr = pnstrdup(lat, lat_len);
	char	   *lonend;
	char	   *latend;
	double		londbl = strtod(lonstr, &lonend);
	double		latdbl = strtod(latstr, &latend);
	bool		lonok = lonend != lonstr && *lonend == '\0';
	bool		latok = latend != latstr && *latend == '\0';

	if ((lonok && isnan(londbl)) || (latok && isnan(latdbl)))
		ereport(ERROR,
				(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				 errmsg("cannot store NaN coordinates in a Redis geo table")));
	if (latok && (latdbl < -REDIS_GEO_LAT_MAX || latdbl > REDIS_GEO_LAT_MAX))
		ereport(ERROR,
				(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				 errmsg("latitude %s is out of range for a Redis geo table",
						latstr),
				 errdetail("Redis accepts latitudes from -85.05112878 to 85.05112878.")));
	if (lonok && (londbl < -REDIS_GEO_LONG_MAX || londbl > REDIS_GEO_LONG_MAX))
		ereport(ERROR,
				(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				 errmsg("longitude %s is out of range for a Redis geo table",
						lonstr),
				 errdetail("Redis accepts longitudes from -180 to 180.")));
	pfree(lonstr);
	pfree(latstr);
}


/*
 * redisGetForeignModifyBatchSize
 *		How many rows redisExecForeignBatchInsert may be given at once: the
 *		batch_size option for a plain scalar table, which is a SET ... NX per
 *		row; 1, so that rows go one by one, for every other table, and when
 *		RETURNING, a WITH CHECK OPTION or a row trigger needs each row as it is
 *		inserted.
 */
static int
redisGetForeignModifyBatchSize(ResultRelInfo *rinfo)
{
	RedisFdwModifyState *fmstate = (RedisFdwModifyState *) rinfo->ri_FdwState;

	if (fmstate == NULL ||
		fmstate->singleton_key != NULL ||
		fmstate->keyset != NULL ||
		fmstate->table_type != PG_REDIS_SCALAR_TABLE ||
		fmstate->array_elem_type != InvalidOid)
		return 1;

	/*
	 * ri_WithCheckOptions is an INSERT through an auto-updatable view declared
	 * WITH CHECK OPTION, and postgres_fdw declines to batch for it as well.
	 * Core runs ExecWithCheckOptions per row of a batch only after the whole
	 * batch has been handed to the FDW, so batching would make a violating row
	 * reject the statement with the rest of its batch already written to
	 * Redis, which has no rollback. One row at a time the violation is found
	 * before that row is written. The rows before it are still written either
	 * way - see README.md - but there is no reason to widen that window when
	 * an unbatched insert is all a view with a check option costs.
	 *
	 * ri_projectReturning cannot be set here: redisPlanForeignModify rejects
	 * RETURNING outright. It is checked anyway, so that supporting RETURNING
	 * later cannot silently start batching rows whose values core needs back
	 * one at a time.
	 */
	if (rinfo->ri_projectReturning ||
		rinfo->ri_WithCheckOptions != NIL ||
		(rinfo->ri_TrigDesc &&
		 (rinfo->ri_TrigDesc->trig_insert_before_row ||
		  rinfo->ri_TrigDesc->trig_insert_after_row)))
		return 1;

	/*
	 * The option validator rejects anything over REDIS_MAX_BATCH_SIZE, so this
	 * is a backstop rather than the check: option strings are stored in the
	 * catalogs unvalidated once accepted, so a table created by a build with a
	 * higher bound - or none - keeps its value across an upgrade and would
	 * reach the executor here.
	 */
	return Min(fmstate->batch_size, REDIS_MAX_BATCH_SIZE);
}

/*
 * redisExecForeignBatchInsert
 *		Insert a batch of rows into a scalar table with one pipelined round
 *		trip: a SET ... NX per row, sent together, replies read in order.
 *
 *		Every row is checked before anything is queued, and every reply is
 *		read before any is examined, so an error never leaves a command or a
 *		reply behind in the cached connection. Redis runs every queued SET,
 *		so when a key already exists the statement fails after the batch's
 *		other rows have been written - as it would fail after the rows
 *		before it one row at a time. Nothing is rolled back in either case.
 */
static TupleTableSlot **
redisExecForeignBatchInsert(EState *estate,
							ResultRelInfo *rinfo,
							TupleTableSlot **slots,
							TupleTableSlot **planSlots,
							int *numSlots)
{
	RedisFdwModifyState *fmstate = (RedisFdwModifyState *) rinfo->ri_FdwState;
	redisContext *context = fmstate->context;
	int			n = *numSlots;
	const char **keys = (const char **) palloc(sizeof(char *) * n);
	size_t	   *key_lens = (size_t *) palloc(sizeof(size_t) * n);
	const char **vals = (const char **) palloc(sizeof(char *) * n);
	size_t	   *val_lens = (size_t *) palloc(sizeof(size_t) * n);
	redisReply **replies = (redisReply **) palloc0(sizeof(redisReply *) * n);
	int			sent;
	int			got = 0;
	int			i;

	for (i = 0; i < n; i++)
	{
		bool		isnull;
		Datum		key = slot_getattr(slots[i], 1, &isnull);
		Datum		value;

		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("cannot insert NULL key into a Redis table")));

		get_datum_as_string(key, fmstate->val_types[0], fmstate->convert_utf8,
							&fmstate->p_flinfo[0], &keys[i], &key_lens[i]);

		if (fmstate->keyprefix &&
			(key_lens[i] < fmstate->keyprefix_len ||
			 strncmp(keys[i], fmstate->keyprefix, fmstate->keyprefix_len) != 0))
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("key '%s' does not match table key prefix '%s'",
							redis_message_text(redis_output_string(&fmstate->p_flinfo[0],
																   key,
																   fmstate->convert_utf8),
											   fmstate->convert_utf8),
							redis_message_text(fmstate->keyprefix,
											   fmstate->convert_utf8))));

		value = slot_getattr(slots[i], 2, &isnull);
		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("cannot insert NULL into a Redis table")));

		get_datum_as_string(value, fmstate->val_types[1], fmstate->convert_utf8,
							&fmstate->p_flinfo[1], &vals[i], &val_lens[i]);
	}

	for (sent = 0; sent < n; sent++)
	{
		const char *argv[4] = {"SET", keys[sent], vals[sent], "NX"};
		size_t		argvlen[4] = {3, key_lens[sent], val_lens[sent], 2};

		if (redis_append_argv(context, 4, argv, argvlen) != REDIS_OK)
			break;
	}

	if (sent == n)
	{
		for (got = 0; got < n; got++)
		{
			if (redis_get_reply(context, (void **) &replies[got]) != REDIS_OK)
				break;
		}
	}

	if (sent < n || got < n)
	{
		char	   *err = pstrdup(context->errstr);

		for (i = 0; i < got; i++)
			freeReplyObject(replies[i]);
		redis_discard_connection(context);
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
				 errmsg("could not add keys: %s", err)));
	}

	for (i = 0; i < n; i++)
	{
		redisReply *reply = replies[i];
		bool		isnull;
		char	   *keyval;
		char	   *err;

		if (reply->type == REDIS_REPLY_STATUS)
			continue;

		keyval = redis_output_string(&fmstate->p_flinfo[0],
									 slot_getattr(slots[i], 1, &isnull),
									 fmstate->convert_utf8);
		if (reply->type == REDIS_REPLY_NIL)
			err = NULL;			/* NX refused it: the key exists */
		else if (reply->type == REDIS_REPLY_ERROR)
			err = pstrdup(reply->str);
		else
			err = psprintf("unexpected reply type %d", reply->type);

		for (int j = 0; j < n; j++)
			freeReplyObject(replies[j]);

		if (err == NULL)
			ereport(ERROR,
					(errcode(ERRCODE_UNIQUE_VIOLATION),
					 errmsg("key already exists: %s", redis_message_text(keyval, fmstate->convert_utf8))));
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
				 errmsg("could not add key %s: %s", redis_message_text(keyval, fmstate->convert_utf8), err)));
	}

	for (i = 0; i < n; i++)
		freeReplyObject(replies[i]);

	return slots;
}

/*
 * redisExecForeignUpdate
 *		Update one row in a foreign table
 */
static TupleTableSlot *
redisExecForeignUpdate(EState *estate,
					   ResultRelInfo *rinfo,
					   TupleTableSlot *slot,
					   TupleTableSlot *planSlot)
{
	RedisFdwModifyState *fmstate =
	(RedisFdwModifyState *) rinfo->ri_FdwState;
	redisContext *context = fmstate->context;
	redisReply *ereply = NULL;
	Datum		datum;
	char	   *keyval;				/* for error messages */
	const char *key_data;			/* old key data */
	size_t		key_len;			/* old key length */
	char	   *newkey;				/* for error messages */
	const char *newkey_data;		/* new key data */
	size_t		newkey_len;			/* new key length */
	char	   *newval = NULL;
	size_t		newval_len = 0;
	const char *newlat = NULL;		/* singleton geo latitude */
	size_t		newlat_len = 0;
	const char *newlong = NULL;		/* singleton geo longitude */
	size_t		newlong_len = 0;
	bool		isNull;
	ListCell   *lc = NULL;
	int			flslot = 1;
	int			nitems = 0;
	/* For bytea support */
	bool		value_is_bytea = false;
	Datum		bytea_datum = 0;
	/* For array updates */
	Datum	   *array_elems = NULL;
	redis_val_type array_elem_valtype = REDIS_VAL_OTHER;
	bool		saw_members = false;
	bool		saw_scores = false;
	Datum	   *score_elements = NULL;
	bool	   *score_nulls = NULL;
	int			nscores = 0;
	redis_val_type score_valtype = REDIS_VAL_OTHER;

#ifdef DEBUG
	elog(NOTICE, "redisExecForeignUpdate");
#endif

	/* Get the key that was passed up as a resjunk column */
	datum = ExecGetJunkAttribute(planSlot,
								 fmstate->keyAttno,
								 &isNull);

	/* Get key data and length */
	get_datum_as_string(datum, fmstate->val_types[0], fmstate->convert_utf8,
						&fmstate->p_flinfo[0], &key_data, &key_len);
	keyval = redis_output_string(&fmstate->p_flinfo[0], datum, fmstate->convert_utf8);

	newkey = keyval;
	newkey_data = key_data;
	newkey_len = key_len;

	Assert(keyval != NULL);

	if (fmstate->with_scores)
	{
		ListCell   *slc;

		foreach(slc, fmstate->target_attrs)
		{
			int			a = lfirst_int(slc);

			if (a == 2)
				saw_members = true;
			else if (a == 3)
				saw_scores = true;
		}

		if (saw_members != saw_scores)
		{
			char	   *membname = NameStr(TupleDescAttr(RelationGetDescr(fmstate->rel), 1)->attname);
			char	   *scorename = NameStr(TupleDescAttr(RelationGetDescr(fmstate->rel), 2)->attname);

			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("updating \"%s\" or \"%s\" requires setting both",
							membname, scorename),
					 errhint("A zset table's members and scores columns are written as a pair.")));
		}
	}

	/* extract the updated values */
	foreach(lc, fmstate->target_attrs)
	{
		int			attnum = lfirst_int(lc);

		datum = slot_getattr(slot, attnum, &isNull);

		if (isNull)
			elog(ERROR, "NULL update not supported");

		if (attnum == 1)
		{
			/*
			 * For singleton scalar tables, column 1 is the value (stored under
			 * singleton_key). For singleton set/zset tables, column 1 is the
			 * member. For bytea, we need to force the "key changed" branch by
			 * setting newkey to something different from keyval.
			 */
			if (fmstate->singleton_key &&
				(fmstate->table_type == PG_REDIS_SCALAR_TABLE ||
				 fmstate->table_type == PG_REDIS_SET_TABLE ||
				 fmstate->table_type == PG_REDIS_ZSET_TABLE) &&
				fmstate->val_types[flslot] == REDIS_VAL_BYTEA)
			{
				value_is_bytea = true;
				bytea_datum = datum;
				/* Force entry into key-change branch */
				newkey = "";
				get_datum_as_string(datum, REDIS_VAL_BYTEA, fmstate->convert_utf8,
									NULL, &newkey_data, &newkey_len);
			}
			else
			{
				newkey = redis_output_string(&fmstate->p_flinfo[flslot], datum, fmstate->convert_utf8);
				newkey_len = strlen(newkey);
				newkey_data = newkey;
			}
		}
		else if (fmstate->table_type == PG_REDIS_GEO_TABLE && fmstate->geo_ewkt)
		{
			/* singleton geo (EWKT shape): column 2 is the EWKT point text */
			char	   *point_text = OutputFunctionCall(&fmstate->p_flinfo[flslot], datum);

			redis_parse_ewkt_point(point_text,
									&newlong, &newlong_len,
									&newlat, &newlat_len);
		}
		else if (fmstate->table_type == PG_REDIS_GEO_TABLE)
		{
			/* singleton geo: column 2 is latitude, column 3 is longitude */
			if (attnum == 2)
			{
				newlat = redis_output_string(&fmstate->p_flinfo[flslot], datum, fmstate->convert_utf8);
				newlat_len = strlen(newlat);
			}
			else
			{
				newlong = redis_output_string(&fmstate->p_flinfo[flslot], datum, fmstate->convert_utf8);
				newlong_len = strlen(newlong);
			}
		}
		else if (fmstate->singleton_key ||
				 fmstate->table_type == PG_REDIS_SCALAR_TABLE)
		{
			/*
			 * non-singleton scalar value, or singleton hash value, or
			 * singleton zset priority.
			 */
			if (fmstate->val_types[flslot] == REDIS_VAL_BYTEA)
			{
				value_is_bytea = true;
				bytea_datum = datum;
			}
			else
			{
				newval = redis_output_string(&fmstate->p_flinfo[flslot], datum, fmstate->convert_utf8);
				newval_len = strlen(newval);
			}
		}
		else if (fmstate->with_scores && attnum == 3)
		{
			int16		stlen;
			bool		stbyval;
			char		stalign;

			get_typlenbyvalalign(fmstate->scores_elem_type,
								 &stlen, &stbyval, &stalign);
			deconstruct_array(DatumGetArrayTypeP(datum),
							  fmstate->scores_elem_type, stlen, stbyval,
							  stalign, &score_elements, &score_nulls,
							  &nscores);
			score_valtype = classify_type(fmstate->scores_elem_type);
		}
		else
		{
			/*
			 * must be a non-singleton non-scalar table. so it must be an
			 * array.
			 */
			int			i;
			Datum	   *elements;
			bool	   *nulls;
			int16		typlen;
			bool		typbyval;
			char		typalign;

			get_typlenbyvalalign(fmstate->array_elem_type,
								 &typlen, &typbyval, &typalign);

			deconstruct_array(DatumGetArrayTypeP(datum),
							  fmstate->array_elem_type, typlen, typbyval,
							  typalign, &elements, &nulls,
							  &nitems);

			if (nitems == 0)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("cannot store empty list in a Redis table")
						 ));

			if (fmstate->table_type == PG_REDIS_HASH_TABLE && nitems % 2 != 0)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("cannot decompose odd number of items into a Redis hash")
						 ));

			/* Save elements for binary-safe commands */
			array_elems = elements;
			array_elem_valtype = classify_type(fmstate->array_elem_type);

			for (i = 0; i < nitems; i++)
			{
				if (nulls[i])
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("cannot set NULL in a Redis table")
							 ));
			}
		}

		flslot++;
	}

	if (fmstate->with_scores && saw_scores && nscores != nitems)
		ereport(ERROR,
				(errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
				 errmsg("members and scores arrays must have the same length"),
				 errdetail("members has %d elements, scores has %d",
						   nitems, nscores)));

	/* now we have all the data we need */

	/* if newkey = keyval then we're not updating the key */
	if (strcmp(keyval, newkey) != 0)
	{
		bool		ok = true;

		ereply = NULL;

		/* make sure the new key doesn't exist */
		if (!fmstate->singleton_key)
		{
			ereply = redis_command1(context, "EXISTS", newkey, strlen(newkey));
			check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
						ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
						"failed checking key existence %s", redis_message_text(newkey, fmstate->convert_utf8));
			ok = ereply->type == REDIS_REPLY_INTEGER && ereply->integer == 0;
		}
		else
		{
			switch (fmstate->table_type)
			{
				case PG_REDIS_SET_TABLE:
					ereply = redis_command2(context, "SISMEMBER",
											fmstate->singleton_key, strlen(fmstate->singleton_key),
											newkey_data, newkey_len);
					break;
				case PG_REDIS_ZSET_TABLE:
				case PG_REDIS_GEO_TABLE:
					/* geo sets are zsets internally, so ZRANK works too */
					ereply = redis_command2(context, "ZRANK",
											fmstate->singleton_key, strlen(fmstate->singleton_key),
											newkey_data, newkey_len);
					break;
				case PG_REDIS_HASH_TABLE:
					ereply = redis_command2(context, "HEXISTS",
											fmstate->singleton_key, strlen(fmstate->singleton_key),
											newkey_data, newkey_len);
					break;
				default:
					break;
			}
			if (fmstate->table_type != PG_REDIS_SCALAR_TABLE)
			{
				check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER) | RTYPE(REDIS_REPLY_NIL),
							ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
							"failed checking key existence %s", redis_message_text(keyval, fmstate->convert_utf8));

				if (fmstate->table_type != PG_REDIS_ZSET_TABLE &&
					fmstate->table_type != PG_REDIS_GEO_TABLE)
					ok = ereply->type == REDIS_REPLY_INTEGER &&
						ereply->integer == 0;
				else
					ok = ereply->type == REDIS_REPLY_NIL;
			}
		}

		if (ereply != NULL)
			freeReplyObject(ereply);

		if (!ok)
			ereport(ERROR,
					(errcode(ERRCODE_UNIQUE_VIOLATION),
					 errmsg("key already exists: %s", redis_message_text(newkey, fmstate->convert_utf8))));

		if (!fmstate->singleton_key)
		{
			if (fmstate->keyprefix && strncmp(fmstate->keyprefix, newkey,
											fmstate->keyprefix_len) != 0)
				ereport(ERROR,
						(errcode(ERRCODE_UNIQUE_VIOLATION),
					  errmsg("key prefix condition violation: %s", redis_message_text(newkey, fmstate->convert_utf8))));

			ereply = redis_command2(context, "RENAME",
									keyval, strlen(keyval),
									newkey, strlen(newkey));

			check_reply(ereply, context, RTYPE(REDIS_REPLY_STATUS),
						ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
						"failure renaming key %s", redis_message_text(keyval, fmstate->convert_utf8));
			freeReplyObject(ereply);

			if ((newval || value_is_bytea) && fmstate->table_type == PG_REDIS_SCALAR_TABLE)
			{
				const char *data;
				size_t		len;

				if (value_is_bytea)
					get_datum_as_string(bytea_datum, REDIS_VAL_BYTEA, fmstate->convert_utf8,
										NULL, &data, &len);
				else
				{
					data = newval;
					len = newval_len;
				}
				ereply = redis_command(context, "SET",
									   newkey_data, newkey_len,
									   NULL, 0, data, len);
				check_reply(ereply, context, RTYPE(REDIS_REPLY_STATUS),
							ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
							"updating key %s", redis_message_text(newkey, fmstate->convert_utf8));
				freeReplyObject(ereply);
			}

			if (fmstate->keyset)
			{
				/*
				 * Add the new element before removing the old one. Redis
				 * gives us nothing to roll back with, so if the add fails
				 * the remove must not already have happened - otherwise a
				 * failed UPDATE drops the key from the keyset and the row
				 * disappears. The reverse order is safe: the new key differs
				 * from the old one and is known not to be present, because
				 * we only reach here past the key comparison and the
				 * duplicate check.
				 */
				ereply = redis_command2(context, "SADD",
										fmstate->keyset, strlen(fmstate->keyset),
										newkey, strlen(newkey));
				check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
							ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
							"adding keyset element %s", redis_message_text(newkey, fmstate->convert_utf8));
				freeReplyObject(ereply);

				ereply = redis_command2(context, "SREM",
										fmstate->keyset, strlen(fmstate->keyset),
										keyval, strlen(keyval));
				check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
							ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
							"deleting keyset element %s", redis_message_text(keyval, fmstate->convert_utf8));
				freeReplyObject(ereply);
			}
		}
		else	/* is a singleton */
		{
			switch (fmstate->table_type)
			{
				case PG_REDIS_SCALAR_TABLE:
					{
						const char *data;
						size_t		len;

						if (value_is_bytea)
							get_datum_as_string(bytea_datum, REDIS_VAL_BYTEA, fmstate->convert_utf8,
												NULL, &data, &len);
						else
						{
							data = newkey_data;
							len = newkey_len;
						}
						ereply = redis_command(context, "SET",
											   fmstate->singleton_key, fmstate->singleton_key_len,
											   NULL, 0, data, len);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_STATUS),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"setting value %s", redis_message_text(newkey, fmstate->convert_utf8));
						freeReplyObject(ereply);
					}
					break;
				case PG_REDIS_SET_TABLE:
					{
						const char *new_data;
						size_t		new_len;

						if (value_is_bytea)
							get_datum_as_string(bytea_datum, REDIS_VAL_BYTEA, fmstate->convert_utf8,
												NULL, &new_data, &new_len);
						else
						{
							new_data = newkey_data;
							new_len = newkey_len;
						}

						/* add before removing - see the keyset case above */
						ereply = redis_command(context, "SADD",
											   fmstate->singleton_key, fmstate->singleton_key_len,
											   NULL, 0, new_data, new_len);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"setting value %s", redis_message_text(newkey, fmstate->convert_utf8));
						freeReplyObject(ereply);

						ereply = redis_command(context, "SREM",
											   fmstate->singleton_key, fmstate->singleton_key_len,
											   NULL, 0, key_data, key_len);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"removing value %s", redis_message_text(keyval, fmstate->convert_utf8));
						freeReplyObject(ereply);
					}
					break;
				case PG_REDIS_ZSET_TABLE:
					{
						char	   *priority = newval;
						size_t		priority_len;
						const char *new_data;
						size_t		new_len;

						if (!priority)
						{
							/* Get current score */
							ereply = redis_command(context, "ZSCORE",
												   fmstate->singleton_key, fmstate->singleton_key_len,
												   NULL, 0, key_data, key_len);
							check_reply(ereply, context, RTYPE(REDIS_REPLY_STRING),
										ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
										"getting score for key %s", redis_message_text(keyval, fmstate->convert_utf8));
							/*
							 * Copy by length, not pstrdup: a Redis value is
							 * binary and may contain NULs, which pstrdup would
							 * truncate while priority_len kept the full length,
							 * making ZADD read past the allocation.
							 */
							priority_len = ereply->len;
							priority = palloc(priority_len);
							memcpy(priority, ereply->str, priority_len);
							freeReplyObject(ereply);
						}
						else
							priority_len = newval_len;

						/* Add new member */
						if (value_is_bytea)
							get_datum_as_string(bytea_datum, REDIS_VAL_BYTEA, fmstate->convert_utf8,
												NULL, &new_data, &new_len);
						else
						{
							new_data = newkey_data;
							new_len = newkey_len;
						}

						/*
						 * Add before removing - see the keyset case above.
						 * The score was read from the old member further up,
						 * so it is already in hand and the add cannot need
						 * the old member to still exist.
						 */
						ereply = redis_command(context, "ZADD",
											   fmstate->singleton_key, fmstate->singleton_key_len,
											   priority, priority_len, new_data, new_len);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"setting element %s", redis_message_text(newkey, fmstate->convert_utf8));
						freeReplyObject(ereply);

						ereply = redis_command(context, "ZREM",
											   fmstate->singleton_key, fmstate->singleton_key_len,
											   NULL, 0, key_data, key_len);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"removing set element %s", redis_message_text(keyval, fmstate->convert_utf8));
						freeReplyObject(ereply);
					}
					break;
				case PG_REDIS_GEO_TABLE:
					{
						const char *argv[5];
						size_t		argvlen[5];

						redis_geo_fill_missing_coords(context, fmstate,
													  key_data, key_len, keyval,
													  &newlat, &newlat_len,
													  &newlong, &newlong_len);

						/*
						 * Add the new member before removing the old one.
						 * Redis gives us no transaction to roll back, so if
						 * GEOADD rejects the coordinates the ZREM must not
						 * already have happened - otherwise a failed UPDATE
						 * silently deletes the row. The reverse order is
						 * safe: the new member is known to differ from the
						 * old one, and to not exist yet, because we only get
						 * here after the key comparison and the ZRANK
						 * duplicate check above.
						 */

						redis_check_geo_coords(newlong, newlong_len,
											   newlat, newlat_len);

						/* GEOADD key longitude latitude member */
						argv[0] = "GEOADD";
						argvlen[0] = 6;
						argv[1] = fmstate->singleton_key;
						argvlen[1] = fmstate->singleton_key_len;
						argv[2] = newlong;
						argvlen[2] = newlong_len;
						argv[3] = newlat;
						argvlen[3] = newlat_len;
						argv[4] = newkey_data;
						argvlen[4] = newkey_len;
						ereply = redis_exec_argv(context, 5, argv, argvlen);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"setting element %s", redis_message_text(newkey, fmstate->convert_utf8));
						freeReplyObject(ereply);

						ereply = redis_command(context, "ZREM",
											   fmstate->singleton_key, fmstate->singleton_key_len,
											   NULL, 0, key_data, key_len);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"removing set element %s", redis_message_text(keyval, fmstate->convert_utf8));
						freeReplyObject(ereply);
					}
					break;
				case PG_REDIS_HASH_TABLE:
					{
						char	   *nval = newval;
						size_t		nval_len;
						const char *val_data;
						size_t		val_len;

						if (!nval && !value_is_bytea)
						{
							ereply = redis_command(context, "HGET",
												   fmstate->singleton_key, fmstate->singleton_key_len,
												   NULL, 0, key_data, key_len);
							check_reply(ereply, context, RTYPE(REDIS_REPLY_STRING),
										ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
										"fetching value for key %s", redis_message_text(keyval, fmstate->convert_utf8));
							/*
							 * Copy by length, not pstrdup: a Redis hash value
							 * is binary and may contain NULs, which pstrdup
							 * would truncate while nval_len kept the full
							 * length, making HSET read past the allocation.
							 */
							nval_len = ereply->len;
							nval = palloc(nval_len);
							memcpy(nval, ereply->str, nval_len);
							freeReplyObject(ereply);
						}
						else
							nval_len = newval_len;

						/* add before removing - see the keyset case above */
						if (value_is_bytea)
							get_datum_as_string(bytea_datum, REDIS_VAL_BYTEA, fmstate->convert_utf8,
												NULL, &val_data, &val_len);
						else
						{
							val_data = nval;
							val_len = nval_len;
						}
						ereply = redis_command(context, "HSET",
											   fmstate->singleton_key, fmstate->singleton_key_len,
											   newkey_data, newkey_len, val_data, val_len);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"adding hash element %s", redis_message_text(newkey, fmstate->convert_utf8));
						freeReplyObject(ereply);

						ereply = redis_command(context, "HDEL",
											   fmstate->singleton_key, fmstate->singleton_key_len,
											   NULL, 0, key_data, key_len);
						check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
									ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
									"removing hash element %s", redis_message_text(keyval, fmstate->convert_utf8));
						freeReplyObject(ereply);
					}
					break;
				default:
					break;
			}
		}
	}	/* no key update */
	else if (newval || value_is_bytea || newlat || newlong)
	{
		if (!fmstate->singleton_key)
		{
			const char *val_data;
			size_t		val_len;

			Assert(fmstate->table_type == PG_REDIS_SCALAR_TABLE);
			if (value_is_bytea)
				get_datum_as_string(bytea_datum, REDIS_VAL_BYTEA, fmstate->convert_utf8,
									NULL, &val_data, &val_len);
			else
			{
				val_data = newval;
				val_len = newval_len;
			}
			ereply = redis_command(context, "SET",
								   key_data, key_len,
								   NULL, 0, val_data, val_len);
		}
		else
		{
			if (fmstate->table_type == PG_REDIS_ZSET_TABLE)
			{
				ereply = redis_command(context, "ZADD",
									   fmstate->singleton_key, fmstate->singleton_key_len,
									   newval, newval_len, key_data, key_len);
			}
			else if (fmstate->table_type == PG_REDIS_HASH_TABLE)
			{
				const char *val_data;
				size_t		val_len;

				if (value_is_bytea)
					get_datum_as_string(bytea_datum, REDIS_VAL_BYTEA, fmstate->convert_utf8,
										NULL, &val_data, &val_len);
				else
				{
					val_data = newval;
					val_len = newval_len;
				}
				ereply = redis_command(context, "HSET",
									   fmstate->singleton_key, fmstate->singleton_key_len,
									   key_data, key_len, val_data, val_len);
			}
			else if (fmstate->table_type == PG_REDIS_GEO_TABLE)
			{
				const char *argv[5];
				size_t		argvlen[5];

				redis_geo_fill_missing_coords(context, fmstate,
											  key_data, key_len, keyval,
											  &newlat, &newlat_len,
											  &newlong, &newlong_len);

				redis_check_geo_coords(newlong, newlong_len, newlat, newlat_len);

				/* GEOADD key longitude latitude member (overwrites in place) */
				argv[0] = "GEOADD";
				argvlen[0] = 6;
				argv[1] = fmstate->singleton_key;
				argvlen[1] = fmstate->singleton_key_len;
				argv[2] = newlong;
				argvlen[2] = newlong_len;
				argv[3] = newlat;
				argvlen[3] = newlat_len;
				argv[4] = key_data;
				argvlen[4] = key_len;
				ereply = redis_exec_argv(context, 5, argv, argvlen);
			}
			else
				elog(ERROR, "impossible update");		/* should not happen */
		}

		check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER) | RTYPE(REDIS_REPLY_STATUS),
					ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
					"setting key %s", redis_message_text(keyval, fmstate->convert_utf8));
		freeReplyObject(ereply);
	}

	if (array_elems)
	{
		/*
		 * Rebuild the collection in a private staging key and swap it in with
		 * RENAME, rather than deleting the row and repopulating it in place.
		 * Redis gives us nothing to roll back with: once the row is deleted,
		 * any failure of the commands that write it back - Redis refusing
		 * writes because it has reached maxmemory, a lost connection, or for
		 * a zset an invalid score among the caller's own arguments - leaves
		 * it empty or half built, and the UPDATE that failed has destroyed
		 * the row it was updating. The new contents go in with a single
		 * command, so the staging key is either complete or absent, and
		 * RENAME replaces the destination atomically: the row is the old one
		 * until it is the new one.
		 */
		int			i;
		int			ibuff_len;
		char		ibuff[100];
		char		pidbuf[24];
		int			pidlen;
		char	   *stagingkey;
		size_t		stagingkey_len;
		bool		is_zset = fmstate->table_type == PG_REDIS_ZSET_TABLE;
		int			argc = 2 + (is_zset ? 2 * nitems : nitems);
		const char **argv = (const char **) palloc(sizeof(char *) * argc);
		size_t	   *argvlen = (size_t *) palloc(sizeof(size_t) * argc);
		char	   *failmsg;

		Assert(!fmstate->singleton_key);

		switch (fmstate->table_type)
		{
			case PG_REDIS_ZSET_TABLE:
				argv[0] = "ZADD";
				failmsg = "could not add zset members";
				break;
			case PG_REDIS_SET_TABLE:
				argv[0] = "SADD";
				failmsg = "could not add element";
				break;
			case PG_REDIS_LIST_TABLE:
				argv[0] = "RPUSH";
				failmsg = "could not add value";
				break;
			case PG_REDIS_HASH_TABLE:
				argv[0] = "HSET";
				failmsg = "could not add hash field";
				break;
			default:
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("update not supported for this type of table")
						 ));
		}
		argvlen[0] = strlen(argv[0]);

		/*
		 * Fold the backend pid into the staging key: without it, two
		 * backends updating the same row would share one staging key, and
		 * whichever wrote last would win the RENAME with the other backend's
		 * contents instead of its own.
		 */
		pidlen = snprintf(pidbuf, sizeof(pidbuf), "%d\x01", (int) MyProcPid);

		stagingkey_len = strlen(REBUILD_PREFIX) + pidlen + newkey_len;
		stagingkey = palloc(stagingkey_len);
		memcpy(stagingkey, REBUILD_PREFIX, strlen(REBUILD_PREFIX));
		memcpy(stagingkey + strlen(REBUILD_PREFIX), pidbuf, pidlen);
		memcpy(stagingkey + strlen(REBUILD_PREFIX) + pidlen, newkey_data, newkey_len);

		/* clear any staging key a previous failed attempt left behind */
		ereply = redis_command1(context, "DEL", stagingkey, stagingkey_len);
		check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
					ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
					"could not clear staging key for %s", redis_message_text(newkey, fmstate->convert_utf8));
		freeReplyObject(ereply);

		argv[1] = stagingkey;
		argvlen[1] = stagingkey_len;

		for (i = 0; i < nitems; i++)
		{
			if (is_zset)
			{
				const char *score_data;
				size_t		score_len;

				if (fmstate->with_scores)
					get_datum_as_string(score_elements[i], score_valtype, fmstate->convert_utf8,
										&fmstate->p_flinfo[fmstate->scores_pidx],
										&score_data, &score_len);
				else
				{
					ibuff_len = sprintf(ibuff, "%d", i);
					score_data = pnstrdup(ibuff, ibuff_len);
					score_len = ibuff_len;
				}

				/* score comes BEFORE value in ZADD */
				argv[2 + 2 * i] = score_data;
				argvlen[2 + 2 * i] = score_len;
				get_datum_as_string(array_elems[i], array_elem_valtype, fmstate->convert_utf8,
									&fmstate->p_flinfo[1],
									&argv[2 + 2 * i + 1], &argvlen[2 + 2 * i + 1]);
			}
			else
				get_datum_as_string(array_elems[i], array_elem_valtype, fmstate->convert_utf8,
									&fmstate->p_flinfo[1],
									&argv[2 + i], &argvlen[2 + i]);
		}

		/*
		 * One command for all of it. For a zset this also means Redis parses
		 * every score before adding any member, so a bad score fails the
		 * whole command and the staging key is never created.
		 */
		ereply = redis_exec_argv(context, argc, argv, argvlen);
		check_reply(ereply, context, RTYPE(REDIS_REPLY_INTEGER),
					ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
					failmsg, NULL);
		freeReplyObject(ereply);

		ereply = redis_command2(context, "RENAME", stagingkey, stagingkey_len,
								newkey_data, newkey_len);
		check_reply(ereply, context, RTYPE(REDIS_REPLY_STATUS),
					ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION,
					"could not replace key %s", redis_message_text(newkey, fmstate->convert_utf8));
		freeReplyObject(ereply);
	}
	return slot;
}

/*
 * redisEndForeignModify
 *		Finish an insert/update/delete operation on a foreign table
 */
static void
redisEndForeignModify(EState *estate,
					  ResultRelInfo *rinfo)
{
#ifdef DEBUG
	elog(NOTICE, "redisEndForeignModify");
#endif
}

/*
 * redis_fdw_installed_version
 *		Returns a palloc'd copy of the installed redis_fdw extension version,
 *		as recorded in pg_extension.extversion.
 *
 * This is the single source for the SQL-version functions below, so they
 * always agree with each other and with \dx, including on an install whose
 * library is newer than its SQL objects.
 */
static char *
redis_fdw_installed_version(void)
{
	Relation	rel;
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	tuple;
	char	   *result = NULL;

	rel = table_open(ExtensionRelationId, AccessShareLock);

	ScanKeyInit(&key,
				Anum_pg_extension_extname,
				BTEqualStrategyNumber, F_NAMEEQ,
				CStringGetDatum("redis_fdw"));

	scan = systable_beginscan(rel, ExtensionNameIndexId, true,
							  NULL, 1, &key);

	tuple = systable_getnext(scan);
	if (HeapTupleIsValid(tuple))
	{
		Datum		datum;
		bool		isnull;

		datum = heap_getattr(tuple, Anum_pg_extension_extversion,
							 RelationGetDescr(rel), &isnull);
		if (!isnull)
			result = text_to_cstring(DatumGetTextPP(datum));
	}

	systable_endscan(scan);
	table_close(rel, AccessShareLock);

	if (result == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("extension \"redis_fdw\" is not installed")));

	return result;
}

/*
 * redis_fdw_version
 *		Returns the installed SQL extension version as major * 100 + minor
 *		(2.1 is 201).
 */
Datum
redis_fdw_version(PG_FUNCTION_ARGS)
{
	char	   *v = redis_fdw_installed_version();
	char	   *end;
	long		major;
	long		minor;

	errno = 0;
	major = strtol(v, &end, 10);
	if (!isdigit((unsigned char) v[0]) || *end != '.' ||
		!isdigit((unsigned char) end[1]) ||
		errno != 0 || major < 0 || major > 9999)
		goto bad;
	minor = strtol(end + 1, &end, 10);
	if (*end != '\0' || errno != 0 || minor < 0 || minor > 99)
		goto bad;

	PG_RETURN_INT32((int32) (major * 100 + minor));

bad:
	ereport(ERROR,
			(errcode(ERRCODE_DATA_EXCEPTION),
			 errmsg("unexpected redis_fdw extension version \"%s\"", v)));
	PG_RETURN_NULL();			/* keep compiler quiet */
}

/*
 * redis_fdw_sql_version
 *		Returns the installed SQL extension version, as \dx shows it.
 */
Datum
redis_fdw_sql_version(PG_FUNCTION_ARGS)
{
	PG_RETURN_TEXT_P(cstring_to_text(redis_fdw_installed_version()));
}

/*
 * redis_fdw_release
 *		Returns the release (distribution) version of the loaded library.
 */
Datum
redis_fdw_release(PG_FUNCTION_ARGS)
{
	PG_RETURN_TEXT_P(cstring_to_text(REDIS_FDW_RELEASE));
}

/*
 * redis_fdw_hiredis_version
 *		Gets used hiredis source code version
 */
Datum
redis_fdw_hiredis_version(PG_FUNCTION_ARGS)
{
	PG_RETURN_INT32(HIREDIS_MAJOR * 10000 + HIREDIS_MINOR * 100 + HIREDIS_PATCH);
}
