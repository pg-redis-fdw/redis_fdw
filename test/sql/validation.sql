-- Rejections that are not specific to one table type: the declared column
-- count for every type, dropped columns, NULL keys and values, a scalar
-- bytea column on a collection table, and the bounds of the batch_size
-- option.
--
-- Rejections that ARE specific to one type live with that type instead; see
-- geo.sql for the geo column-shape and dropped-column cases.
\i test/common/prologue.sql

\if :db15_not_empty
\echo 'db 15 is not empty - refusing to run rather than destroy data'
\q
\endif

-- a table declared with the wrong number of columns for its type/shape is
-- rejected on first use, for every table type this FDW supports

create foreign table db15_set_bad_shape(key text, value text, extra text)
       server localredis
       options (tabletype 'set', tablekeyprefix 'set_bad_', database '15');

select * from db15_set_bad_shape;

drop foreign table db15_set_bad_shape;

create foreign table db15_list_bad_shape(key text, value text, extra text)
       server localredis
       options (tabletype 'list', tablekeyprefix 'list_bad_', database '15');

select * from db15_list_bad_shape;

drop foreign table db15_list_bad_shape;

create foreign table db15_hash_bad_shape(key text, value text, extra text)
       server localredis
       options (tabletype 'hash', tablekeyprefix 'hash_bad_', database '15');

select * from db15_hash_bad_shape;

drop foreign table db15_hash_bad_shape;

create foreign table db15_zset_bad_shape(key text, value text, extra text, extra2 text)
       server localredis
       options (tabletype 'zset', tablekeyprefix 'zset_bad_', database '15');

select * from db15_zset_bad_shape;

drop foreign table db15_zset_bad_shape;

create foreign table db15_singleton_scalar_bad_shape(a text, b text)
       server localredis
       options (singleton_key 'bad_singleton', database '15');

select * from db15_singleton_scalar_bad_shape;

drop foreign table db15_singleton_scalar_bad_shape;

-- a dropped column must not count toward the declared column count: adding a
-- column and dropping it again leaves the table as valid as it started

create foreign table db15_hash_dropped(key text, value text)
       server localredis
       options (tabletype 'hash', tablekeyprefix 'hash_drop_', database '15');

alter foreign table db15_hash_dropped add column extra text;
alter foreign table db15_hash_dropped drop column extra;

select * from db15_hash_dropped;

drop foreign table db15_hash_dropped;

-- but dropping a column the table type does need is an error, not a table that
-- silently reports NULL for the column that went missing

create foreign table db15_hash_lost_value(key text, value text)
       server localredis
       options (tabletype 'hash', tablekeyprefix 'hash_lost_', database '15');

alter foreign table db15_hash_lost_value drop column value;

select * from db15_hash_lost_value;

drop foreign table db15_hash_lost_value;

-- a dropped column ahead of a live one leaves that live column at a position
-- past the end of the values array the scan builds, so it is rejected as well

create foreign table db15_hash_middrop(key text, mid text, value text)
       server localredis
       options (tabletype 'hash', tablekeyprefix 'hash_mid_', database '15');

alter foreign table db15_hash_middrop drop column mid;

select * from db15_hash_middrop;

drop foreign table db15_hash_middrop;


-- NULL key or value must be rejected with an error, not crash the backend.

create foreign table db15_w_nulls_hash(key text, val text)
       server localredis
       options (singleton_key 'w_nulls_hash', tabletype 'hash', database '15');

insert into db15_w_nulls_hash values (null, 'v');

insert into db15_w_nulls_hash values ('k', null);

create foreign table db15_w_nulls_zset(val text, score numeric)
       server localredis
       options (singleton_key 'w_nulls_zset', tabletype 'zset', database '15');

insert into db15_w_nulls_zset values ('m', null);

create foreign table db15_w_nulls_multi(key text, val text)
       server localredis
       options (tabletype 'hash', database '15');

insert into db15_w_nulls_multi values (null, 'v');

insert into db15_w_nulls_multi values ('k', null);

drop foreign table db15_w_nulls_hash;
drop foreign table db15_w_nulls_zset;
drop foreign table db15_w_nulls_multi;

-- A collection table stores its members in an array-typed value column. A
-- scalar bytea column cannot hold them: unlike scalar text, which yields a
-- PostgreSQL array literal that casts back to an array, bytea has no array
-- literal form. The write path already refuses this shape; the read path
-- must too, rather than silently returning an empty bytea.

\! redis-cli -n 15 rpush bcol_list a b c > /dev/null
\! redis-cli -n 15 sadd  bcol_set  x y   > /dev/null
\! redis-cli -n 15 hset  bcol_hash f1 v1 > /dev/null
\! redis-cli -n 15 zadd  bcol_zset 1 m1  > /dev/null

create foreign table db15_bcol_list(key text, value bytea)
       server localredis
       options (database '15', tabletype 'list', tablekeyprefix 'bcol_list');

select * from db15_bcol_list;

-- the check must sit after the EXPLAIN early return: planning must not error
explain (costs off) select * from db15_bcol_list;

create foreign table db15_bcol_set(key text, value bytea)
       server localredis
       options (database '15', tabletype 'set', tablekeyprefix 'bcol_set');

select * from db15_bcol_set;

create foreign table db15_bcol_hash(key text, value bytea)
       server localredis
       options (database '15', tabletype 'hash', tablekeyprefix 'bcol_hash');

select * from db15_bcol_hash;

create foreign table db15_bcol_zset(key text, value bytea)
       server localredis
       options (database '15', tabletype 'zset', tablekeyprefix 'bcol_zset');

select * from db15_bcol_zset;

-- bytea[] on the same table is the correct shape and must keep working
create foreign table db15_bcol_list_arr(key text, value bytea[])
       server localredis
       options (database '15', tabletype 'list', tablekeyprefix 'bcol_list');

select key, value from db15_bcol_list_arr;

-- a singleton collection with a scalar bytea column is the feature's main
-- use case and must keep working
create foreign table db15_bcol_sing_set(member bytea)
       server localredis
       options (database '15', tabletype 'set', singleton_key 'bcol_set');

select member from db15_bcol_sing_set order by member;

create foreign table db15_bcol_sing_list(member bytea)
       server localredis
       options (database '15', tabletype 'list', singleton_key 'bcol_list');

select member from db15_bcol_sing_list;

-- a scalar table with a bytea value column must keep working
\! redis-cli -n 15 set bcol_scalar_k hello > /dev/null

create foreign table db15_bcol_scalar(key text, value bytea)
       server localredis
       options (database '15', tablekeyprefix 'bcol_scalar');

select key, value from db15_bcol_scalar;

drop foreign table db15_bcol_list;
drop foreign table db15_bcol_set;
drop foreign table db15_bcol_hash;
drop foreign table db15_bcol_zset;
drop foreign table db15_bcol_list_arr;
drop foreign table db15_bcol_sing_set;
drop foreign table db15_bcol_sing_list;
drop foreign table db15_bcol_scalar;

-- these keys were seeded from outside, and every table that could reach them
-- is a rejection case, so drop them the same way they were made
\! redis-cli -n 15 del bcol_list bcol_set bcol_hash bcol_zset bcol_scalar_k > /dev/null

-- batch_size takes an integer from 1 to 10000, and both ends are checked when
-- the option is set rather than when a row is inserted.
--
-- The upper bound is not cosmetic. For every INSERT statement against a table
-- that batches, the executor preallocates two arrays of batch_size tuple-slot
-- pointers as soon as the first row arrives, however few rows the statement
-- turns out to have. So batch_size '100000000' spends 1.6GB of address space
-- on a one-row insert, and anything from 134217728 up asks palloc for more
-- than it will give and fails with "invalid memory alloc request size
-- 1073741824" -- an error naming neither the option nor the statement that
-- set it. Rejecting the value at CREATE/ALTER time puts the complaint where
-- the mistake was made.

create foreign table db15_batch_opt(key text, value text)
       server localredis
       options (database '15', tablekeyprefix 'batch_opt_');

alter foreign table db15_batch_opt options (add batch_size '0');

alter foreign table db15_batch_opt options (add batch_size 'many');

alter foreign table db15_batch_opt options (add batch_size '10001');

alter foreign table db15_batch_opt options (add batch_size '100000000');

-- and the option is validated the same way on the server, where it supplies
-- the default for every table that does not set its own
alter server localredis options (add batch_size '100000000');

drop foreign table db15_batch_opt;

-- the bound itself is accepted. A separate table, so that every ALTER above
-- is a rejection and none of them can leave the option set for the next one.

create foreign table db15_batch_max(key text, value text)
       server localredis
       options (database '15', tablekeyprefix 'batch_max_', batch_size '10000');

drop foreign table db15_batch_max;

-- dedup is a Boolean, accepted on a server or a foreign table, and a bad
-- value is refused when it is set rather than when the table is scanned

create foreign table db15_dedup_v(key text, value text)
       server localredis options (database '15', dedup 'true');

alter foreign table db15_dedup_v options (set dedup 'off');

alter foreign table db15_dedup_v options (set dedup 'maybe');

create foreign table db15_dedup_bad(key text, value text)
       server localredis options (database '15', dedup '');

alter server localredis options (add dedup 'yes');

alter server localredis options (drop dedup);

drop foreign table db15_dedup_v;

-- port and database are integers in range, checked when the option is set.
-- They used to go through atoi(), so 'abc' quietly meant port 0 and a
-- negative database failed only when Redis rejected the SELECT.

create server bad_port foreign data wrapper redis_fdw options (port 'abc');

create server bad_port foreign data wrapper redis_fdw options (port '6379x');

create server bad_port foreign data wrapper redis_fdw options (port '');

create server bad_port foreign data wrapper redis_fdw options (port '0');

create server bad_port foreign data wrapper redis_fdw options (port '65536');

-- both ends of the range are accepted
create server good_port foreign data wrapper redis_fdw options (port '1');

alter server good_port options (set port '65535');

drop server good_port;

create foreign table db15_bad_db(key text, value text)
       server localredis options (database '-1');

create foreign table db15_bad_db(key text, value text)
       server localredis options (database 'fifteen');

create foreign table db15_bad_db(key text, value text)
       server localredis options (database '');

create foreign table db15_bad_db(key text, value text)
       server localredis options (database '2147483648');

-- database 0 is a real database, not "unset"
create foreign table db15_good_db(key text, value text)
       server localredis options (database '0');

drop foreign table db15_good_db;

-- singleton_key can't be combined with tablekeyprefix or tablekeyset, in
-- either order. The check compared against "singleton_key " (with a trailing
-- space), so it never ran and both combinations were accepted, the singleton
-- key silently winning at scan time.

create foreign table db15_sk_conflict(key text, value text)
       server localredis
       options (database '15', singleton_key 'a', tablekeyprefix 'b');

create foreign table db15_sk_conflict(key text, value text)
       server localredis
       options (database '15', tablekeyprefix 'b', singleton_key 'a');

create foreign table db15_sk_conflict(key text, value text)
       server localredis
       options (database '15', singleton_key 'a', tablekeyset 'b');

create foreign table db15_sk_conflict(key text, value text)
       server localredis
       options (database '15', tablekeyset 'b', singleton_key 'a');

\i test/common/epilogue.sql

