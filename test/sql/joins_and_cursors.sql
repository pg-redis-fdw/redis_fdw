-- The FDW as part of a larger query plan: cursors, UPDATE ... FROM and
-- DELETE ... USING, a forced merge join on the key column, and EXPLAIN.
--
-- Two subjects in one file, which is tolerable at this size. If it grows,
-- split it rather than adding to it.
--
-- The multi-key scan truncation test at the end is a third subject, and it is
-- here for this module's keyspace rather than for its plans: SCAN ... COUNT
-- 1000 walks about a thousand buckets per call, so a sparse MATCH over the
-- ~60,000 keys the cursor tests above already made yields only a handful of
-- matches per batch and therefore many batch boundaries -- which is what that
-- bug needs in order to show up at all. Reproducing it from an empty database
-- would mean seeding ~10,000 keys of its own for the same reliability.
\i test/common/prologue.sql

\if :db15_not_empty
\echo 'db 15 is not empty - refusing to run rather than destroy data'
\q
\endif

-- cursor tests

create foreign table db15bigprefixscalar (
       key text not null,
       val text
)
server localredis
options (database '15', tablekeyprefix 'w_scalar_');

create foreign table db15bigkeysetscalar (
       key text not null,
       val text
)
server localredis
options (database '15', tablekeyset 'w_kset');

insert into db15
select 'junk' || x, 'junk'
from generate_series(1,10000) as x;

insert into db15bigprefixscalar
select 'w_scalar_' || x::text, 'val ' || x::text
from generate_series (1,10000) as x;

insert into db15bigkeysetscalar
select 'key_' || x::text, 'val ' || x::text
from generate_series (1,10000) as x;

insert into db15
select 'junk' || x, 'junk'
from generate_series(10001, 20000) as x;

insert into db15bigprefixscalar
select 'w_scalar_' || x::text, 'val ' || x::text
from generate_series (10001, 20000) as x;

insert into db15bigkeysetscalar
select 'key_' || x::text, 'val ' || x::text
from generate_series (10001, 20000) as x;

-- count(distinct key), not count(*), on every one of these: SCAN and SSCAN
-- promise only that a key present throughout the iteration is returned at
-- *least* once, and they do return some of them twice when the keyspace or the
-- keyset is resized mid-iteration -- which a bulk insert or delete makes likely,
-- and this module does both. The FDW does not deduplicate (see the dedup issue),
-- so count(*) counts how many times SCAN mentioned a key, which is not an
-- invariant this suite owns. The number of distinct keys is.
select count(distinct key) from   db15;

select count(distinct key) from db15bigprefixscalar;

select count(distinct key) from db15bigkeysetscalar;

-- UPDATE ... FROM / DELETE ... USING against a foreign table, including
-- via a forced merge join on the key column. Regression test for:
-- - EXPLAIN of INSERT/UPDATE/DELETE (no ANALYZE) must not crash the backend
-- - a merge join on the key column must not fail with
--   "could not find pathkey item to sort" (caused by a collation mismatch
--   between the key column's row-identity Var and its plain references)

create foreign table db15_joinupd(key text, val text)
       server localredis
       options (tablekeyprefix 'joinupd_', database '15');

insert into db15_joinupd values
       ('joinupd_foo', 'old1'), ('joinupd_bar', 'old2'), ('joinupd_baz', 'old3');

create table joinupd_src(key text, val text);
insert into joinupd_src values ('joinupd_foo', 'new1'), ('joinupd_bar', 'new2');

explain (costs off) update db15_joinupd set val = 'x' where key = 'joinupd_foo';
explain (costs off) delete from db15_joinupd where key = 'joinupd_foo';
explain (costs off) insert into db15_joinupd values ('joinupd_new', 'v');

set enable_hashjoin = off;
set enable_nestloop = off;

explain (costs off) update db15_joinupd r set val = n.val
       from joinupd_src n where r.key = n.key;

update db15_joinupd r set val = n.val
       from joinupd_src n where r.key = n.key;

select * from db15_joinupd order by key;

delete from db15_joinupd r using joinupd_src n where r.key = n.key;

select * from db15_joinupd order by key;

reset enable_hashjoin;
reset enable_nestloop;

delete from db15_joinupd;

drop table joinupd_src;
drop foreign table db15_joinupd;

-- A multi-key scan must not end because a SCAN batch happened to run out of
-- keys while it was skipping unusable ones. A GET against a hash answers
-- WRONGTYPE and a key deleted between the SCAN and the GET answers nil; both
-- are skipped, and when the skipped key is the last matched key of a non-final
-- batch the scan used to return an empty slot, which the executor reads as end
-- of scan. Every remaining batch was then discarded, silently: count(*) came
-- back as a fraction of the rows with no error raised.
--
-- 500 strings rscs_1..rscs_500 and 9,500 hashes rscs_h1..rscs_h9500 under one
-- tablekeyprefix, inside the large keyspace above. Seeded server-side for the
-- same reason the cleanup below is: one round trip rather than ten thousand.
-- The returned count asserts both halves were written.
--
-- THE RATIO IS THE POINT, and it is why this is 95% hashes rather than the
-- even split it started as. The bug needs the last matched key of a NON-FINAL
-- batch to be a skippable one, so what has to be made likely is that a batch
-- boundary lands on a hash. With an even split and the ~61 batches that
-- SCAN ... COUNT 1000 gave, roughly half the boundaries were hashes and the
-- trigger was overwhelming. Raising COUNT to 20000 cut this keyspace to four
-- batches, i.e. three non-final boundaries, and at 50/50 the test went
-- vacuous: with the fix reverted it still passed, because no non-final
-- boundary happened to be a hash.
--
-- At 95% hashes the chance all three non-final boundaries miss is about
-- 0.05^3, so the trigger survives a COUNT change of this size. If COUNT is
-- raised far enough that this keyspace yields only one or two batches, that
-- margin goes with it -- so if you change COUNT, re-run this module with the
-- for(;;) guard in redisIterateForeignScanMulti reverted and check that it
-- FAILS. A regression test that cannot fail is worse than none.
\! redis-cli -n 15 eval "local n=0 for i=1,500 do redis.call('set','rscs_'..i,'v'..i) n=n+1 end for i=1,9500 do redis.call('hset','rscs_h'..i,'f','v') n=n+1 end return n" 0

create foreign table db15_scan_skip(key text, val text)
       server localredis
       options (database '15', tablekeyprefix 'rscs_');

-- the 500 strings; the 500 hashes are correctly skipped, but skipping them
-- must not stop the scan. count(distinct key) for the reason given above the
-- first count in this file: this is a prefix scan, so SCAN may mention a key
-- more than once and count(*) would assert something it does not promise.
select count(distinct key) from db15_scan_skip;

drop foreign table db15_scan_skip;

\! redis-cli -n 15 eval "local n=0 for _,k in ipairs(redis.call('keys','rscs_*')) do redis.call('del',k) n=n+1 end return n" 0

-- The 60k keys the cursor tests made. Deleting them through the FDW costs one
-- Redis round trip per key -- measured at 5.5s, a third of this module's
-- runtime -- to re-cover a delete path that scalar, hash, set and zset already
-- test. This module is about the plan shapes above, and its own delete tests
-- (DELETE ... USING, and db15_joinupd just now) stay as they are.
--
-- So do the loop server-side, in one round trip. THE QUOTED ARGUMENT BELOW IS
-- A LUA SCRIPT: redis-cli does not interpret it, it ships it to the server as
-- a string and the server's own embedded Lua runs it. Nothing Lua is installed
-- or linked by this suite -- EVAL is just a Redis command, present since 2.6.
-- hash.sql reaches past the FDW the same way. See test/README.md.
--
-- The script names the three patterns this module created plus the keyset,
-- which none of them match now that the SREMs that would have emptied it are
-- gone. The count it returns is 20000 three times over plus the keyset, so it
-- asserts the cleanup took exactly what the inserts above made, and nothing
-- else.
--
-- Two constraints this script carries: writing after KEYS makes it a write
-- after a non-deterministic command, which needs effects replication (the
-- default since Redis 5.0); and KEYS inside a script, with no declared keys,
-- is not valid on a cluster node. Neither binds this suite, which is
-- single-node throughout, but both bind anyone copying the idiom.
\! redis-cli -n 15 eval "local n=0 for _,p in ipairs(ARGV) do for _,k in ipairs(redis.call('keys',p)) do redis.call('del',k) n=n+1 end end return n" 0 'junk*' 'w_scalar_*' 'key_*' 'w_kset'

select count(*) from db15;

-- A rescan must start the scan over from the beginning. A foreign scan on the
-- inner side of a nested loop, in a LATERAL join, or in a correlated subquery
-- as below, is rescanned once per outer row. redisReScanForeignScan() used to
-- reset the row counter and nothing else, so a cursor scan carried on from
-- whichever SCAN batch it had ended on, and a pushed-down key lookup had
-- already marked its single row consumed. The second and later passes
-- therefore returned one trailing batch, or nothing at all, with no error.
-- Issue #71.
--
-- Here rather than with the per-type modules because this module owns rescan
-- and plan-shape behaviour -- and after the 60k cleanup above rather than
-- among it, because 2,500 keys in an otherwise empty keyspace take exactly
-- three SCAN batches of COUNT 1000. That makes the batch boundaries the bug
-- needs certain without the sparse-match seeding the truncation test above
-- requires. Do not move it back up; it would still fail, but for a count that
-- depends on how the 60k keys happen to be spread over buckets.
--
-- rsc_h is a hash, deliberately seeded under the key prefix of a *scalar*
-- table. A differently-typed key answers WRONGTYPE and has to be skipped --
-- but skipping it must not end the scan early, which was issue #78 (fixed in
-- 683c3c4); this incidental fixture, carried over from the PR for #71, is what
-- exposed it. So the count below reads 2500 rather than 2501 only because the
-- hash is skipped, and reads 2500 rather than some fraction only because
-- skipping it does not truncate the scan. It is live coverage of both, not
-- noise: leave it in place.
\! redis-cli -n 15 eval "for i=1,2500 do redis.call('set','rsc_'..i,'v'..i) end redis.call('hset','rsc_h','f1','a','f2','b') return redis.call('dbsize')" 0

create foreign table db15_rsc(key text, value text)
       server localredis
       options (database '15', tablekeyprefix 'rsc_');

-- Every pass must see all 2,500 keys, not just the batch the pass before it
-- happened to stop on.
--
-- count(distinct key), not count(*): SCAN promises only that a key present
-- throughout is returned at *least* once, and it returns some of them twice
-- while the keyspace dict is rehashing -- which it is here, shrinking from the
-- 60,000 keys deleted just above. count(*) came back as 2505 on this machine.
-- The number of distinct keys is the invariant; how many times SCAN mentions
-- each is not ours to assert.
select g, (select count(distinct key) from db15_rsc where g > 0) from generate_series(1, 3) g;

-- and a pushed-down key qual must find its row again on every pass
select g, (select value from db15_rsc where key = 'rsc_1' and g > 0) from generate_series(1, 3) g;

drop foreign table db15_rsc;

-- Bulk again, so server-side in one round trip, for the reason given above.
-- The returned count is the 2,500 strings plus the hash, so it asserts the
-- cleanup took exactly what was seeded and nothing else.
\! redis-cli -n 15 eval "local n=0 for _,k in ipairs(redis.call('keys','rsc_*')) do redis.call('del',k) n=n+1 end return n" 0

-- A pushed-down key that is not a Const has to survive a rescan too, and that
-- combination is what neither of the two changes it needs was tested against.
-- The rescan tests above push down a Const; the pushdown of an expression
-- (issue #67) is evaluated once, when the scan starts, and its own tests
-- execute such a scan only once per executor run. Put together, the scan has to
-- re-issue that same single-key lookup on every rescan -- which is exactly what
-- redis_start_scan() above makes it do, and the reason this test can only be
-- written once both are in.
--
-- Two keys of its own rather than the 2,500 above: the positive case has to
-- find exactly one row, and the negative control below enumerates every matched
-- key once per outer row.
\! redis-cli -n 15 eval "redis.call('set','pd_1','one') redis.call('set','pd_2','two') return redis.call('dbsize')" 0

create foreign table db15_pd(key text, value text)
       server localredis
       options (database '15', tablekeyprefix 'pd_');

set plan_cache_mode = force_generic_plan;

-- Both EXPLAINs below carry a correlated SubPlan, and the label PostgreSQL
-- prints for it is the one thing in either plan that moves between versions:
-- core commit 8c49a484e8e assigns every subquery a unique name before planning
-- it, so what reads "SubPlan 1" through 18 reads "SubPlan expr_1" from 19 on.
--
-- The label is not what these EXPLAINs assert -- that is the Filter and its
-- outer reference, spelled out at each site -- and nothing here refers back to
-- it, so normalize it to the older spelling and keep one expected file. The
-- alternative, a second expected file, would duplicate this whole module to
-- vary two tokens that carry no meaning.
--
-- Not a general version bridge, and should not be adopted as one: the pre-19
-- numbers are assigned during planning and the new names before it, so with
-- more than one subplan in a plan the two would not correspond. Each plan here
-- has exactly one.
create function explain_subplan(q text) returns setof text
  language plpgsql as $$
declare
  line text;
begin
  for line in execute 'explain (costs off) ' || q loop
    return next regexp_replace(line, '^(\s*SubPlan )expr_(\d+)$', '\1\2');
  end loop;
end $$;

-- The key comes from a prepared statement's $1 on its generic plan, so it is a
-- PARAM_EXTERN: fixed for the whole scan, and pushed down. The foreign scan is
-- the inner side of a correlated SubPlan, so it is rescanned once per outer
-- row -- four times here, and again on the second EXECUTE. Every pass must
-- return the same row, not the first pass's row and not NULL.
--
-- The EXPLAIN is part of the test twice over: $1 rather than 'pd_1'::text is
-- what makes this a pushdown of an expression, and the qual has to appear as a
-- Filter on the Foreign Scan rather than as a Join Filter above it, or
-- redisGetQual never sees it at all.
prepare pd_rescan(text) as
  select o.y, (select value from db15_pd where key = $1 and value >= o.y) as v
  from (values('a'),('b'),('c'),('d')) o(y);

select * from explain_subplan($$execute pd_rescan('pd_1')$$);

execute pd_rescan('pd_1');

execute pd_rescan('pd_1');

deallocate pd_rescan;

-- The negative control. Here the key comes from the OUTER relation, so it
-- reaches the foreign scan's qual as a PARAM_EXEC, which a nested loop or a
-- correlated SubPlan changes between rescans. redis_depends_on_row() must
-- refuse it, and the retained filter must do the selection instead. A
-- correlated subquery is the only way an outer value reaches the foreign
-- scan's own qual: the planner never builds a parameterized path for this FDW,
-- so a plain nested loop leaves the clause as a Join Filter above the scan,
-- where redisGetQual cannot see it.
--
-- The outer values alternate on purpose, and that is what makes this a control
-- rather than a second way of asking the same question. If the key were pushed
-- down anyway it would be frozen at the first outer row's pd_1 for the whole
-- scan; the retained key = o.k filter would then reject that row whenever o.k
-- is pd_2, and rows 2 and 4 would come back NULL. Four rows carrying their own
-- *distinct* values is positive evidence that no pushdown happened -- not
-- merely that the answer is right.
create table pd_outer(k text);

insert into pd_outer values ('pd_1'), ('pd_2'), ('pd_1'), ('pd_2');

analyze pd_outer;

select * from explain_subplan($$select o.k, (select value from db15_pd where key = o.k) as v
       from pd_outer o order by 1$$);

select o.k, (select value from db15_pd where key = o.k) as v
       from pd_outer o order by 1;

reset plan_cache_mode;

drop function explain_subplan(text);

drop table pd_outer;

drop foreign table db15_pd;

\! redis-cli -n 15 eval "local n=0 for _,k in ipairs(redis.call('keys','pd_*')) do redis.call('del',k) n=n+1 end return n" 0

-- dedup (#80). SCAN and SSCAN promise only that a key is listed at least
-- once: while the server's hash table resizes mid-scan, a key can come back
-- twice, and without dedup each occurrence is a row. That race can't be
-- produced on demand, so the hidden redis_fdw.test_repeat_scan setting makes
-- a key-listing scan go round the whole keyspace a second time when it first
-- reaches cursor 0, listing every key twice.
--
-- With dedup on, every batch of the second pass is emptied. Whether an
-- emptied batch wrongly ends the scan can't be seen here, since all that
-- would be lost is more duplicates; the fetch loop reads on past any empty
-- batch while the cursor is open, which is what protects against that.
set redis_fdw.test_repeat_scan = on;

\! redis-cli -n 15 eval "for i=1,5 do redis.call('set','dd_'..i,'v'..i) end redis.call('sadd','ddset','dd_1','dd_2','dd_3') return 0" 0

create foreign table db15_dd(key text, value text)
       server localredis options (database '15', tablekeyprefix 'dd_');

create foreign table db15_dd_ks(key text, value text)
       server localredis options (database '15', tablekeyset 'ddset');

create foreign table db15_dd_all(key text, value text)
       server localredis options (database '15');

-- the setting really repeats: without dedup every key comes back twice (10, 5)
select count(*), count(distinct key) from db15_dd;

-- each key-listing path with dedup on: SCAN MATCH (5, 5), SSCAN (3), and a
-- whole-database SCAN, which also sees ddset, so compare rather than count
alter foreign table db15_dd options (add dedup 'true');

select count(*), count(distinct key) from db15_dd;

alter foreign table db15_dd_ks options (add dedup 'true');

select count(*) from db15_dd_ks;

alter foreign table db15_dd_all options (add dedup 'true');

select count(*) = count(distinct key) as no_repeats from db15_dd_all;

-- a rescan starts with nothing seen. The correlated subquery rescans the
-- foreign scan for each g; a seen-set carried over would return 0 after the
-- first row (5, 5, 5)
select g, (select count(*) from db15_dd where g > 0) as n
       from generate_series(1, 3) g;

-- the server's setting applies to a table that has none (5), and a table's
-- 'false' overrides the server's 'true' (10)
alter foreign table db15_dd options (drop dedup);

alter server localredis options (add dedup 'true');

select count(*) from db15_dd;

alter foreign table db15_dd options (add dedup 'false');

select count(*) from db15_dd;

alter server localredis options (drop dedup);

alter foreign table db15_dd options (set dedup 'true');

-- keys are compared as bytes: these two differ only after a NUL byte, and a
-- C-string comparison would treat them as one key and drop a row (2). A
-- non-singleton table can't insert through a bytea key, so they are seeded
-- directly; Lua turns \0 into a NUL byte
create foreign table db15_dd_bin(key bytea, value text)
       server localredis options (database '15', tablekeyprefix 'ddb_', dedup 'true');

\! redis-cli -n 15 eval "redis.call('set','ddb_a\0b','one') redis.call('set','ddb_a\0c','two') return 0" 0

select count(*) from db15_dd_bin;

-- a pushed-down key is a single lookup, so dedup has nothing to do (v1)
select value from db15_dd where key = 'dd_1';

reset redis_fdw.test_repeat_scan;

drop foreign table db15_dd, db15_dd_ks, db15_dd_all, db15_dd_bin;

\! redis-cli -n 15 eval "local n=0 for _,k in ipairs(redis.call('keys','dd*')) do redis.call('del',k) n=n+1 end return n" 0

\i test/common/epilogue.sql

