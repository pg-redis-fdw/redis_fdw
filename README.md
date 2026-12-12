Redis Foreign Data Wrapper for PostgreSQL
==========================================

This is a foreign data wrapper (FDW) to connect [PostgreSQL](https://www.postgresql.org/)
to [Redis](http://redis.io/) key/value databases. This FDW works with PostgreSQL 14+
and requires Redis 6.0 or later; any Valkey release qualifies too, since the
Valkey version series begins at 7.2.0, above that floor. Note that CI tests
against Valkey only, currently 9.0.4, so other servers and older versions are
supported but not continuously verified.

<img src="img/Postgres.svg" align="center" height="100" alt="PostgreSQL"/>	+	<img src="img/Redis.png" align="center" height="100" alt="Redis"/>

This code was originally experimental, and largely intended as a pet project
for [Dave](#license-and-authors) to experiment with and learn about FDWs in PostgreSQL.
It has now been extended for production use by [Andrew](#license-and-authors).

**By all means use it, but do so entirely at your own risk!** You have been
warned!

Contents
--------

1. [Features](#features)
2. [Supported platforms](#supported-platforms)
3. [Installation](#installation)
4. [Usage](#usage)
5. [Functions](#functions)
6. [Identifier case handling](#identifier-case-handling)
7. [Generated columns](#generated-columns)
8. [Character set handling](#character-set-handling)
9. [Examples](#examples)
10. [Limitations](#limitations)
11. [Tests](#tests)
12. [Contributing](#contributing)
13. [Useful links](#useful-links)
14. [License and authors](#license-and-authors)

Features
--------

### Common features
- `SELECT`
- `INSERT`, `UPDATE`, `DELETE`. There are a few restrictions for the operations:
  - only `INSERT` works for singleton key list tables, due to limitations
  in the Redis API for lists.
  - `INSERT` and `UPDATE` only work for singleton key `ZSET` tables if they have the
  priority column
  - non-singleton non-scalar tables must have an array type for the second column
  - `INSERT` and `UPDATE` of a non-singleton collection table each send the
  whole value in a single Redis command, so both are bounded by Redis's
  1024*1024-argument protocol limit.
  - `GEO` tables are only supported with `singleton_key`
- An `INSERT` into a scalar table can send several rows per round trip; see
  [Batched inserts](#batched-inserts) for the `batch_size` option and for what
  a batch does when it meets a key that already exists.

### Binary data (bytea) support

`redis_fdw` supports `bytea` columns for storing binary data, including data with embedded NUL bytes. Binary data is handled using Redis's binary-safe commands. The following table types and columns support `bytea`:

| Table Type | Column | bytea Supported |
|------------|--------|-----------------|
| Scalar (singleton) | value | Yes |
| Scalar (non-singleton) | value | Yes |
| Hash (singleton) | value | Yes |
| Hash (singleton) | key/field | No |
| Hash (non-singleton) | value array | Yes (`bytea[]`) |
| Set (singleton) | member | Yes |
| Set (non-singleton) | value array | Yes (`bytea[]`) |
| Zset (singleton) | member | Yes |
| Zset (singleton) | score | No (must be numeric) |
| Zset (non-singleton) | value array | Yes (`bytea[]`) |
| List (singleton) | value | Yes |

### Pushdowning

Not supported, there is no common calculations in Redis.

### Notes about features

Also see [Limitations](#limitations)

Supported platforms
-------------------

`redis_fdw` was developed on Linux and Mac OS X and should run on any
reasonably POSIX-compliant system. [Dave](#license-and-authors) has tested the
original on Mac OS X 10.6 only, and [Andrew](#license-and-authors) on Fedora
and Suse. Other *nix's should also work. Neither of us have tested on Windows,
but the code should be good on MinGW.

Installation
------------

### Package installation

No deb or rpm packages are available. Releases are published as source on
the [GitHub releases page](https://github.com/pg-redis-fdw/redis_fdw/releases).

### Source installation

#### Prerequisites:
- A Redis database accessible from PostgreSQL server.
- Local Redis *only* if you need `redis_fdw` testing.
- [Hiredis C interface](https://github.com/redis/hiredis) installed
on your system. You can checkout the `hiredis` from github or it might be available in [rpm or deb packages for your OS](https://pkgs.org/search/?q=hiredis).
- PostgreSQL development package. For Debian or Ubuntu: `apt-get install postgresql-server-dev-XX -y`, where `XX` matches your postgres version, i.e. `apt-get install postgresql-server-dev-15 -y`

#### Build and install on OS

Ensure `pg_config` is callable without full path, then build and install
`redis_fdw` from a release, for example `v3.0.0`:

```sh
git clone https://github.com/pg-redis-fdw/redis_fdw.git -b v3.0.0
cd redis_fdw

make USE_PGXS=1
sudo make install USE_PGXS=1
```

A source archive downloaded from the releases page builds the same way. To
build the latest development code instead, use the `master` branch.

One codebase supports every PostgreSQL release from 14 on, so there is no
need to match a branch to your PostgreSQL version. The `REL_*_STABLE`
branches are historical and no longer maintained.

Usage
-----

## CREATE SERVER options

`redis_fdw` accepts the following options via the `CREATE SERVER` command:

- **address** as *string*, optional, default `127.0.0.1`

  The address or hostname of the Redis server.

- **port** as *integer*, optional, default `6379`

  The port number on which the Redis server is listening.

- **batch_size** as *integer*, optional, default `1`

  How many rows an `INSERT` may send to Redis in one round trip. Supplies the
  default for every foreign table on this server that does not set its own.
  See [Batched inserts](#batched-inserts) — in particular for what happens
  when a batch meets a key that already exists.

- **dedup** as *boolean*, optional, default `false`

  Return each key at most once when a table's keys are listed. Supplies the
  default for every foreign table on this server that does not set its own.
  See the `dedup` table option below.

- **use_database_encoding** as *boolean*, optional, default `false`

  Take text in Redis to be in the database encoding already, and pass it
  through unconverted. By default it is taken to be UTF-8, and converted to and
  from the database encoding. Supplies the default for every foreign table on
  this server that does not set its own. See
  [Character set handling](#character-set-handling).

## CREATE USER MAPPING options

`redis_fdw` accepts the following options via the `CREATE USER MAPPING`
command:

- **username** as *string*, optional, no default

  The username to authenticate to the Redis server with, for servers using
  Redis ACLs (`AUTH username password`). If omitted, the legacy
  password-only form (`AUTH password`) is used. Requires **password**: a
  username on its own is rejected, since authentication is only attempted
  when a password is present.

- **password** as *string*, no default

  The password to authenticate to the Redis server with.

A connection is cached for the session and authenticated only when it is
opened. Before reusing a cached one, `redis_fdw` checks that its socket is
still there — it polls it, with no wait. It used to send a `PING`, which also
proved the connection could still *run commands*; that cost a network round
trip before every statement, so it is gone. The poll cannot see a close that
has not reached this host yet — the server's close still in flight, or a
connection a NAT or firewall dropped without a word — so when the first
command sent on a reused connection fails, the connection is re-opened and
that command sent once more. A command that fails later in the transaction is
not resent: its error is reported. A connection whose socket is fine
but which Redis will no longer accept commands on — an ACL rule changed or a
permission revoked under it, a server answering `-READONLY`/`-MASTERDOWN`
after a failover — is therefore reported healthy and reused, and the Redis
error reaches your own statement rather than being hidden behind a reconnect.
Expect it to keep reaching it: a command Redis refuses leaves the connection
in the cache, so every later statement in the session finds the same one,
and re-opening it would not have restored a revoked permission anyway. In one
shape the refusal is not even visible — a `key = <value>` lookup whose value
command is refused returns no rows, because an error reply for a value is
skipped exactly as a key of the wrong type is. Fix the Redis side, then force
a fresh connection by ending the session or by altering the server or the user
mapping, either of which drops every cached connection at end of transaction.

## Security

- **Grant `USAGE ON FOREIGN DATA WRAPPER redis_fdw` only to trusted roles.**
  It lets a role create servers, and a server names any address and port, so
  such a role can make the database server open a connection to any host it
  can reach and send Redis commands there. Unlike `postgres_fdw`, `redis_fdw`
  has no superuser-only options and does not require non-superusers to give a
  password.
- **A Redis the database host can reach without a password is open to that
  role**, even one listening only on localhost, out of reach of the role
  itself. It is also open to every role that can use a foreign table on a
  server pointing at it.
- To give roles a Redis without letting them choose which one, create the
  server and its user mappings yourself and grant `USAGE ON FOREIGN SERVER`,
  as in the [example below](#grant-usage-on-foreign-server-to-normal-user-in-postgresql).
  Holding `USAGE` on a server lets a role create foreign tables on it, but not
  change its address or port.
- **Connections to Redis are not encrypted.** `redis_fdw` does not use TLS,
  so the password in a user mapping, and every key and value read or written,
  cross the network in cleartext. Keep Redis on the database host or a trusted
  network, or carry the connection through a tunnel such as `stunnel` or an SSH
  port forward, and point the server's `address` and `port` at the tunnel's
  local end.

## CREATE FOREIGN TABLE options

`redis_fdw` accepts the following table-level options via the
`CREATE FOREIGN TABLE` command:

- **database** as *integer*, optional, default `0`

  The numeric ID of the Redis database to query.

- **tabletype** as *string*, optional, no default

  Can be `hash`, `list`, `set`, `zset` or `geo`. If not provided only look at scalar values.

- **tablekeyprefix** as *string*, optional, no default

  Only get items whose names start with the prefix.
  In a Redis database with  many keys, searching even using `tablekeyprefix` might still be expensive. In that case, you can keep a list of specific keys in a separate set and define it using `tablekeyset`. This way the global keyspace isn't searched at all.

- **tablekeyset** as *string*, optional, no default

  Fetch item names from the named set. In a Redis database with many keys,
searching even using `tablekeyprefix` might still be expensive. In that case,
you can keep a list of specific keys in a separate set and define it using
`tablekeyset`. This way the global keyspace isn't searched at all.
Only the keys in the `tablekeyset` will be mapped in the foreign table.

- **singleton_key** as *string*, optional, no default

  Get all the values in the table from a single named object. If not provided
don't use a single object.

- **batch_size** as *integer*, optional, default `1`

  How many rows an `INSERT` may send to Redis in one round trip. Overrides the
  server's `batch_size` if both are set, as in `postgres_fdw`. See
  [Batched inserts](#batched-inserts) — in particular for what happens when a
  batch meets a key that already exists.

- **dedup** as *boolean*, optional, default `false`

  Return each key at most once when the table's keys are listed. Without it,
  a key the server lists twice (see [Limitations](#limitations)) becomes two
  rows. With it, every key the scan has listed is remembered, and a key listed
  again is dropped before its value is fetched. Overrides the server's `dedup`
  if both are set, including a table's `false` over a server's `true`.

  It applies to tables without `singleton_key`, whether their keys come from
  the whole database, `tablekeyprefix` or `tablekeyset`. A singleton-key table
  and a lookup of one key (`WHERE key = ...`) can't list a key twice, so there
  it is accepted and has no effect. The cost is memory for the length of the
  scan: roughly the total size of the keys listed, plus some overhead per key.

- **use_database_encoding** as *boolean*, optional, default `false`

  Take text in this table's keys and values to be in the database encoding
  already, and pass the bytes through as they are. By default it is taken to
  be UTF-8, and converted to and from the database encoding. Overrides the
  server's `use_database_encoding` if both are set. See
  [Character set handling](#character-set-handling).

You can only have one of `tablekeyset` and `tablekeyprefix`, and if you use
`singleton_key` you can't have either.

Structured items are returned as `array text`, or, if the value column is a
text array as an array of values. In the case of hash objects this array is
an array of key, value, key, value ...

Non-singleton `zset` tables may optionally declare a third column, an array
type, to hold the score of each member in the value array, in the same order
(i.e. `scores[i]` is the score of `value[i]`). Any element type whose text
output is a valid Redis float works; `numeric[]`, `float8[]` and `text[]` are
all accepted.

The column is writable. `INSERT` and `UPDATE` must supply the members and
scores arrays together, and the two must have the same length:

```sql
	INSERT INTO ztab VALUES ('key', '{a,b,c}', '{10,20,30}');
	UPDATE ztab SET value = '{a,b,d}', scores = '{10,20,40}' WHERE key = 'key';
```

A zset is a Redis object, not an array: reading it back returns members in
score order, not the order they were written in, and a member written more
than once in the same call collapses to a single entry at its last score.
`scores[i]` is the score of `value[i]` only at write time.

Setting only one of the pair is an error. An `UPDATE` replaces the whole
Redis key rather than merging into it, so the arrays supplied are the
complete new contents; a partial update would have to invent the missing
half, and inventing it from the values read earlier can silently revert a
score another client changed in the meantime.

`Infinity` and `-Infinity` are accepted as scores. `NaN` is not: PostgreSQL
allows it in `numeric` and `float8`, but Redis rejects it, so the error comes
from the server. The whole write is rejected before anything changes, so a
row's previous members and scores are left exactly as they were.

Singleton key tables are returned as rows with a single column of text
in the case of lists sets and scalars, rows with key and value text columns
for hashes, and rows with a value text columns and an optional numeric score
column for zsets.

### Batched inserts

`batch_size` is accepted on the server and on the foreign table. Both default
to `1`, which is no batching and is what you get if you set neither. The
table's value wins where both are set, the same precedence `postgres_fdw`
uses. The accepted range is 1 to 10000; a larger value is rejected by
`CREATE`/`ALTER`, because the executor preallocates two arrays of `batch_size`
tuple-slot pointers for every `INSERT` statement against a batching table,
however few rows the statement turns out to have.

Only a plain scalar (Redis string) table batches, since a batch is one
`SET key value NX` per row and they can be pipelined into a single round trip.
Everything else goes on inserting one row at a time regardless of
`batch_size`, which is accepted and ignored on such a table rather than being
an error:

- any `hash`, `list`, `set`, `zset` or `geo` table — each row is a single
  variadic `HSET`/`RPUSH`/`SADD`/`ZADD`/`GEOADD` already, and those cannot be
  combined across rows;
- any table with `singleton_key` or `tablekeyset`, which have their own
  bookkeeping per row;
- an `INSERT` with a `BEFORE`/`AFTER ... FOR EACH ROW` trigger, or through a
  view declared `WITH CHECK OPTION`, both of which need each row as it is
  inserted;
- an `INSERT ... RETURNING`, which this FDW does not support at all.

**A batch that meets an existing key fails after the rest of the batch has
been written.** Every row of the batch is sent, Redis runs all of them, and
the first `SET ... NX` that finds its key already there raises
`key already exists`; the other rows of that batch, and every batch before it,
have been written by then, and nothing — not the failed statement, not a
surrounding `ROLLBACK` — takes them back. Redis writes are not transactional
(see [Limitations](#other)). The same was already true row at a time, where
the rows before the duplicate stay written; a batch makes the set of rows left
behind larger and less obviously ordered. If you insert into a table where a
key may already exist and you need to know what landed, either leave
`batch_size` at `1` or re-read the keys after a failure rather than assuming
the statement was atomic.

### Geo tables

`tabletype 'geo'` exposes a Redis [geospatial index](https://redis.io/docs/latest/develop/data-types/geospatial/)
(a zset under the hood, with each member's score encoding its coordinates).
Only the singleton-key form is supported. The table can be declared in
either of two shapes, and `redis_fdw` picks the matching behavior from the
declared columns — there's no separate tabletype for this:

- `(member text, lat double precision, long double precision)` — a row per
  member with separate coordinate columns.
- `(member text, point text)` — a row per member with a single EWKT point
  column such as `SRID=4326;POINT(long lat)`, PostGIS's own text
  representation of a `geometry(Point, 4326)`. This is simpler to use with
  PostGIS: no view or trigger is needed, just cast the column directly.

Any other column count or column types on a `geo` table raise an error.

```sql
CREATE FOREIGN TABLE mygeo (value text, lat double precision, long double precision)
    SERVER redis_server
    OPTIONS (database '0', tabletype 'geo', singleton_key 'mygeo');

INSERT INTO mygeo (value, lat, long) VALUES
	('Palermo', 38.115556, 13.361389),
	('Catania', 37.502669, 15.087269),
	('Ravenna', 44.416111, 12.201666);

SELECT * FROM mygeo;
```

```sql
CREATE FOREIGN TABLE mygeo_ewkt (value text, point text)
    SERVER redis_server
    OPTIONS (database '0', tabletype 'geo', singleton_key 'mygeo_ewkt');

INSERT INTO mygeo_ewkt (value, point) VALUES
	('Palermo', 'SRID=4326;POINT(13.361389 38.115556)'),
	('Catania', 'SRID=4326;POINT(15.087269 37.502669)'),
	('Ravenna', 'SRID=4326;POINT(12.201666 44.416111)');

SELECT value, point::geometry FROM mygeo_ewkt;

-- distance in metres between two members, using a geography cast
SELECT a.value, b.value,
       ST_Distance(a.point::geometry::geography, b.point::geometry::geography) AS metres
FROM mygeo_ewkt a, mygeo_ewkt b
WHERE a.value = 'Palermo' AND b.value = 'Catania';
```

A bare WKT point (no `SRID=...;` prefix, e.g. `POINT(13.361389 38.115556)`)
is also accepted on input for the `point`-column shape, since 4326 is
implied. Any other SRID is rejected, since `4326` is the only coordinate
system that matches what `GEOADD`/`GEOPOS` use.

`UPDATE` supports changing the member name, the coordinates, or both at
once. With the `lat`/`long` shape, updating just one coordinate looks up
the other via `GEOPOS` so it's preserved; with the `point` shape there's
only one column to update, so setting it always replaces both coordinates
together (renaming a member without touching `point` still preserves its
position via `GEOPOS`). Note that Redis's internal geohash encoding is not
perfectly exact (sub-meter precision loss), so a coordinate read back may
differ very slightly from what was inserted.

Non-singleton geo tables are not currently supported.

#### Using geo tables with PostGIS

`redis_fdw` itself has no PostGIS dependency — geo tables always expose
plain `double precision` columns, or plain EWKT text for the `point`-column
shape (see above for casting that directly to `geometry`). If PostGIS is
installed, a `geometry(Point, 4326)` view can be layered on top of the
`lat`/`long` shape with an `INSTEAD OF` trigger, giving full read/write
access via `ST_Distance`/`ST_DWithin`/etc. without redis_fdw needing to
know PostGIS exists:

```sql
CREATE VIEW mygeo_postgis AS
  SELECT value, ST_SetSRID(ST_MakePoint(long, lat), 4326) AS geom
  FROM mygeo;

CREATE FUNCTION mygeo_postgis_write() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
  IF TG_OP = 'DELETE' THEN
    DELETE FROM mygeo WHERE value = OLD.value;
    RETURN OLD;
  ELSIF TG_OP = 'UPDATE' THEN
    UPDATE mygeo SET value = NEW.value, lat = ST_Y(NEW.geom), long = ST_X(NEW.geom)
      WHERE value = OLD.value;
    RETURN NEW;
  ELSE -- INSERT
    INSERT INTO mygeo (value, lat, long) VALUES (NEW.value, ST_Y(NEW.geom), ST_X(NEW.geom));
    RETURN NEW;
  END IF;
END;
$$;

CREATE TRIGGER mygeo_postgis_write
  INSTEAD OF INSERT OR UPDATE OR DELETE ON mygeo_postgis
  FOR EACH ROW EXECUTE FUNCTION mygeo_postgis_write();
```

```sql
INSERT INTO mygeo_postgis (value, geom) VALUES ('Rome', ST_SetSRID(ST_MakePoint(12.4964, 41.9028), 4326));

-- distance in metres between two members, using a geography cast
SELECT a.value, b.value,
       ST_Distance(a.geom::geography, b.geom::geography) AS metres
FROM mygeo_postgis a, mygeo_postgis b
WHERE a.value = 'Rome' AND b.value = 'Palermo';

UPDATE mygeo_postgis SET geom = ST_SetSRID(ST_MakePoint(12.5, 42.0), 4326) WHERE value = 'Rome';

DELETE FROM mygeo_postgis WHERE value = 'Rome';
```

`4326` is WGS84 (plain latitude/longitude, the same coordinate system
`GEOADD`/`GEOPOS` use), so no reprojection is needed going in either
direction.

## IMPORT FOREIGN SCHEMA options

`redis_fdw` **doesn't support** [IMPORT FOREIGN SCHEMA](https://www.postgresql.org/docs/current/sql-importforeignschema.html) and accepts no custom options for this command.
There is no formal storing schema in Redis in oppose to RDBMS.

## TRUNCATE support

`redis_fdw` doesn't implements the foreign data wrapper `TRUNCATE` API, available
from PostgreSQL 14.

Functions
---------

As well as the standard `redis_fdw_handler()` and `redis_fdw_validator()`
functions, `redis_fdw` provides four functions that report versions. Two
numbers are involved, and they are deliberately separate:

- the **SQL extension version** (currently `2.1`), the version of the
  extension's SQL objects, shown by `\dx` and in `pg_extension.extversion`.
  It changes only when those objects change.
- the **release** (currently `3.0.0`), the version of the `redis_fdw`
  distribution, as in the release tag and `META.json`.

| function | returns | example |
|---|---|---|
| `redis_fdw_sql_version()` | the installed SQL extension version, as text | `2.1` |
| `redis_fdw_version()` | the installed SQL extension version, as major * 100 + minor | `201` |
| `redis_fdw_release()` | the release of the loaded library, as text | `3.0.0` |
| `redis_fdw_hiredis_version()` | the hiredis version `redis_fdw` was built against, as major * 10000 + minor * 100 + patch | `10203` for hiredis 1.2.3 |

`redis_fdw_sql_version()` and `redis_fdw_version()` read the installed
version from the catalog, so they always agree with `\dx`.

```sql
select redis_fdw_release(), redis_fdw_sql_version(), redis_fdw_version();
 redis_fdw_release | redis_fdw_sql_version | redis_fdw_version
-------------------+-----------------------+-------------------
 3.0.0             | 2.1                   |               201
```

After installing a new release, run `ALTER EXTENSION redis_fdw UPDATE` in
each database that uses it, to bring the SQL objects up to date. Until
then the release is the new one but the SQL extension version is the old
one, and functions added since (such as `redis_fdw_sql_version()` and
`redis_fdw_release()` in 2.1) are missing. On a 2.0 install
`redis_fdw_version()` reports `200`.

Identifier case handling
------------------------

PostgreSQL folds identifiers to lower case by default, Redis is case sensetive by default.
It's important to be aware of potential issues with table and column names.
If there will no proper name quoting in PostgreSQL, access from PostgreSQL foreign tables
with mixedcase or uppercase names to mixedcase or uppercase Redis objects can cause
unexpected results.

Generated columns
-----------------

Redis doesn't provide support for generated columns.

For more details on generated columns see:

- [Generated Columns](https://www.postgresql.org/docs/current/ddl-generated-columns.html)
- [CREATE FOREIGN TABLE](https://www.postgresql.org/docs/current/sql-createforeigntable.html)

Character set handling
----------------------

Redis strings are bytes. Nearly every Redis client stores text as UTF-8, and
`redis_fdw` does the same: text read from Redis is converted from UTF-8 to
the database encoding, and text written to Redis is converted to UTF-8. That
covers keys, values, array elements and hash fields, and the
`tablekeyprefix`, `tablekeyset` and `singleton_key` options.

- In a UTF-8 database nothing is converted; values are only checked to be
  valid UTF-8.
- In any other database, a character the database encoding cannot hold
  raises PostgreSQL's usual `has no equivalent in encoding` error, and a value
  that is not valid UTF-8 raises `invalid byte sequence for encoding "UTF8"`.
- A query with no condition on the key reads every key it can reach, and
  stops with that error at the first key or value the database encoding
  cannot hold, even if a filter on another column, such as
  `WHERE value LIKE ...`, would have discarded it: filtering happens after
  the conversion. Which value comes first depends on Redis's `SCAN` order. So
  that order decides which key the error names, whether a query with `LIMIT`
  fails at all, and how much an `UPDATE` or `DELETE` had already changed in
  Redis when it stopped (see [Limitations](#limitations)). Use a key
  condition, or a `tablekeyprefix` or `tablekeyset` that holds only text the
  database can represent.
- `bytea` columns are never converted. Use them for binary data.
- Conversion is refused in `EUC_JIS_2004` and `EUC_TW` databases, where
  PostgreSQL converts some UTF-8 characters into byte sequences those
  encodings do not accept, and in `MULE_INTERNAL` databases, which PostgreSQL
  cannot convert to UTF-8 at all (PostgreSQL 19 removed `MULE_INTERNAL`). Set
  `use_database_encoding` to `true` there.
- In an `EUC_JP` database, one character does not survive the trip: U+00A6
  `¦` in Redis reads as U+FFE4 `￤`, so writing the value back, or deleting or
  updating a row whose key holds it, uses the other character. Also, 23
  duplicate NEC and IBM codes (such as the second `Ⅰ`–`Ⅹ` and `№`) are
  written to Redis as the same characters as their standard codes, and read
  back with the standard codes. In every other server encoding, every
  character converts both ways unchanged.
- In a non-UTF-8 database, an error message that quotes a non-ASCII key shows
  its bytes as `\xNN`.

Setting `use_database_encoding` to `true`, on the server or on a table (the
table's setting wins), turns conversion off: bytes pass through unchanged, and text
is only checked to be valid in the database encoding, as in earlier releases.

**Upgrading a non-UTF-8 database:** non-ASCII text that earlier releases
wrote through `redis_fdw` is in the database's own encoding, not UTF-8. With
conversion on, reading it raises errors and lookups on non-ASCII keys stop
matching. The data in Redis is unchanged; set `use_database_encoding 'true'`
on the server to keep the old behaviour.

Examples
--------

### Install the extension:

Once for a database you need, as PostgreSQL superuser.

```sql
	CREATE EXTENSION redis_fdw;
```

### Create a foreign server with appropriate configuration:

Once for a foreign datasource you need, as PostgreSQL superuser.

```sql
	CREATE SERVER redis_server
	FOREIGN DATA WRAPPER redis_fdw
	OPTIONS (
	  address '127.0.0.1',
	  port '6379'
	);
```

### Grant usage on foreign server to normal user in PostgreSQL:

Once for a normal user (non-superuser) in PostgreSQL, as PostgreSQL superuser. It is a good idea to use a superuser only where really necessary, so let's allow a normal user to use the foreign server (this is not required for the example to work, but it's secirity recomedation).

```sql
	GRANT USAGE ON FOREIGN SERVER redis_server TO pguser;
```
Where `pguser` is a sample user for works with foreign server (and foreign tables).

### User mapping

```sql
	CREATE USER MAPPING FOR pguser
	SERVER redis_server
	OPTIONS (
	  password 'secret'
	);
```

If the Redis server uses ACLs, a `username` option can be supplied alongside
`password` to authenticate as a specific ACL user instead of the default
user:

```sql
	CREATE USER MAPPING FOR pguser
	SERVER redis_server
	OPTIONS (
	  username 'redisuser',
	  password 'secret'
	);
```
Where `pguser` is a sample user for works with foreign server (and foreign tables).

### Create foreign table
All `CREATE FOREIGN TABLE` SQL commands can be executed as a normal PostgreSQL user if there were correct `GRANT USAGE ON FOREIGN SERVER`. No need PostgreSQL supersuer for secirity reasons but also works with PostgreSQL supersuer.

#### Simple table

```sql
	CREATE FOREIGN TABLE redis_db0 (
	  key text,
	  val text
	)
	SERVER redis_server
	OPTIONS (
	  database '0'
	);
```

#### Hash table + `tablekeyprefix`

```sql
	CREATE FOREIGN TABLE myredishash (
	  key text,
	  val text[]
	)
	SERVER redis_server
	OPTIONS (
	  database '0',
	  tabletype 'hash',
	  tablekeyprefix 'mytable:'
	);

    INSERT INTO myredishash (key, val)
    VALUES ('mytable:r1','{prop1,val1,prop2,val2}');

    UPDATE myredishash
       SET val = '{prop3,val3,prop4,val4}'
     WHERE key = 'mytable:r1';

    DELETE from myredishash
     WHERE key = 'mytable:r1';
```
#### Hash table + `singleton_key`
```sql
	CREATE FOREIGN TABLE myredis_s_hash (
	  key text,
	  val text
	)
	SERVER redis_server
	OPTIONS (
	  database '0',
	  tabletype 'hash',
	  singleton_key 'mytable'
	);

    INSERT INTO myredis_s_hash (key, val)
    VALUES ('prop1','val1'),('prop2','val2');

    UPDATE myredis_s_hash
       SET val = 'val23'
     WHERE key = 'prop1';

    DELETE from myredis_s_hash
     WHERE key = 'prop2';
```

#### Binary data (bytea) examples

Store binary data with embedded NUL bytes in a scalar table:
```sql
	CREATE FOREIGN TABLE binary_data (
	  key text,
	  val bytea
	)
	SERVER redis_server
	OPTIONS (
	  database '0',
	  tablekeyprefix 'bin_'
	);

    -- Insert binary data with embedded NUL byte
    INSERT INTO binary_data (key, val)
    VALUES ('bin_image', E'\\x89504e470d0a1a0a'::bytea);

    SELECT key, length(val), val FROM binary_data;
```

Store binary members in a singleton set:
```sql
	CREATE FOREIGN TABLE binary_set (
	  member bytea
	)
	SERVER redis_server
	OPTIONS (
	  database '0',
	  tabletype 'set',
	  singleton_key 'binary_members'
	);

    INSERT INTO binary_set VALUES
        (E'data\\000with\\000nulls'::bytea);

    SELECT length(member), member FROM binary_set;
```

Store binary data in a hash value column:
```sql
	CREATE FOREIGN TABLE binary_hash (
	  field text,
	  data bytea
	)
	SERVER redis_server
	OPTIONS (
	  database '0',
	  tabletype 'hash',
	  singleton_key 'binary_hash_key'
	);

    INSERT INTO binary_hash VALUES
        ('file1', E'\\x00\\x01\\x02\\x03'::bytea);
```

Limitations
-----------

### SQL commands
- `COPY` command for foreign tables is not supported.
- `TRUNCATE` is not supported.
- `RETURNING` is not supported.

### Binary data (bytea)
- `bytea` is not supported for hash field/key columns (only hash value columns).
- A non-singleton collection table (hash, list, set, zset) must declare its
  value column as an array type; a scalar `bytea` value column is rejected.

### Other
- `redis_fdw` uses Redis cursors (`SCAN`, and `SSCAN` over a keyset) for
  operations which would otherwise either scan the entire Redis database in a
  single sweep, or scan a single, possibly large, keyset in a single sweep.

- There is no [MVCC](https://en.wikipedia.org/wiki/Multiversion_concurrency_control),
  which leaves us with no way to atomically query the database for the available
  keys and then fetch each value. So, we get a list of keys to begin with,
  and then fetch whatever records still exist as we build the tuples.

- Nothing written to Redis is transactional. A statement that fails partway
  through may already have applied some of its writes, and neither the failed
  statement nor a surrounding `ROLLBACK` undoes them. If a statement against a
  Redis foreign table errors, treat the affected keys as being in an unknown
  state and repair them explicitly. A `batch_size` above 1 widens the set of
  keys that can be in that state when one row of a statement fails — see
  [Batched inserts](#batched-inserts).

- We can only push down a single qual to Redis, which must use the
  `TEXTEQ` operator, and must be on the `key` column.

- Redis cursors have some significant limitations. The Redis docs say:

    *A given element may be returned multiple times. It is up to the
    application to handle the case of duplicated elements, for example only
    using the returned elements in order to perform operations that are safe
    when re-applied multiple times*.

  This happens while the server's hash table is resized during a scan. Each
  repeat becomes another row, so `count(*)` can over-count and
  `CREATE TABLE ... AS` can store a key twice. Worse, an `UPDATE` reaches the
  repeated key a second time, after its first change has been written, so an
  update that isn't idempotent, such as `SET value = value || 'x'`, is applied
  twice. Set the `dedup` option on the
  table or the server to return each key at most once. Without it, use
  `count(distinct key)` to count, and `distinct on (key)` rather than plain
  `distinct` to drop repeats, since each occurrence's value is fetched
  separately and may differ.

- There was no such thing as a cursor in Redis 2.8- in the SQL sense. The
  REL9_x_STABLE_pre2.8 branches are historical code for Redis releases prior
  to 2.8; they are not maintained or supported.

Tests
-----

The tests assume you have access to a Redis server on the local machine with
no password, and that the `redis-cli` program is on the `PATH`. They use Redis
database 15, which must be empty: each test module refuses to run rather than
risk destroying data it did not create.

The suite is split into one module per subject, in
[test/sql](test/sql), with expected output in
[test/expected](test/expected):

| module | covers |
|---|---|
| `scalar`, `hash`, `set`, `list`, `zset`, `geo` | one Redis table type each, end to end |
| `validation` | rejections not specific to a table type: column counts, dropped columns, NULL keys and values |
| `connection` | connection caching, reconnection, authentication, key-pattern escaping |
| `joins_and_cursors` | the FDW inside a larger query plan: cursors, joins, EXPLAIN |

Run them all with `make installcheck`, or one at a time:

    make installcheck REGRESS=zset

Every module sets up and tears down independently, so any of them can be run
on its own. [test/README.md](test/README.md) documents what a new module has
to do, including the guard each one must carry to avoid running against — and
destroying — a database that is not empty. `test/common/prologue.sql` and `test/common/epilogue.sql` hold the
shared setup and teardown; `test/redis_setup` and `test/redis_teardown` seed
and remove the fixture.

Contributing
------------

Opening issues and pull requests on GitHub are welcome.

Before changing the code, read [AGENTS.md](AGENTS.md): how to build and test,
the conventions the code follows, and what a pull request needs. It is written
for human contributors and coding agents alike.

Useful links
------------

### Redis selected documentation

- https://redis.io/commands/
- https://redis.io/docs/
- https://redis.io/docs/data-types/
- https://github.com/redis/hiredis/blob/master/README.md

### Source code

- https://github.com/redis/hiredis - hiredis C client library
- https://github.com/redis/redis - redis DB
- https://bitbucket.org/adunstan/redis_wrapper/src/master/ - PostgreSQL extension (not FDW) for Redis (also written by Andrew Dunstan)
- https://github.com/jeffreydwalter/redis_cluster_fdw - Other FDW for Redis

 Reference FDW implementation, `postgres_fdw`
 - https://git.postgresql.org/gitweb/?p=postgresql.git;a=tree;f=contrib/postgres_fdw;hb=HEAD

### General FDW Documentation

 - https://www.postgresql.org/docs/current/ddl-foreign-data.html
 - https://www.postgresql.org/docs/current/sql-createforeigndatawrapper.html
 - https://www.postgresql.org/docs/current/sql-createforeigntable.html
 - https://www.postgresql.org/docs/current/sql-importforeignschema.html
 - https://www.postgresql.org/docs/current/fdwhandler.html
 - https://www.postgresql.org/docs/current/postgres-fdw.html

### Other FDWs

 - https://wiki.postgresql.org/wiki/Fdw
 - https://pgxn.org/tag/fdw/

License and authors
-------
© 2011-2025 The redis-fdw Development Team

* Dave Page dpage@pgadmin.org
* Andrew Dunstan andrew@dunslane.net

Redis FDW is licensed under PostgreSQL license, see the [`License`](License) file for full details.
Provided license based on https://opensource.org/license/postgresql
