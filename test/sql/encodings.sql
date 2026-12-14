-- Encoding conversion. Text in Redis is UTF-8, and redis_fdw
-- converts it to and from the database encoding unless use_database_encoding
-- is on.
-- The cases need a non-UTF-8 database, so the module creates its own, and
-- sets the client encoding to UTF8 after every \connect: this file is UTF-8,
-- and psql would otherwise default to the database encoding and misread it.

\i test/common/prologue.sql

\if :db15_not_empty
\echo 'db 15 is not empty - refusing to run rather than destroy data'
\q
\endif

select current_database() as regress_db \gset

-- ================
-- conversion in a LATIN1 database
-- ================
drop database if exists regress_redis_enc_latin1;
create database regress_redis_enc_latin1 encoding 'LATIN1' locale 'C' template template0;
\connect regress_redis_enc_latin1
\encoding UTF8
create extension redis_fdw;
create server enc foreign data wrapper redis_fdw;
create user mapping for public server enc;
create foreign table enc_s(key text, value text) server enc
       options (database '15', tablekeyprefix 'enc_');
create foreign table enc_b(key text, value bytea) server enc
       options (database '15', tablekeyprefix 'enc_');
create foreign table enc_l(key text, value text[]) server enc
       options (database '15', tabletype 'list', tablekeyprefix 'enc_l');
create foreign table enc_lt(key text, value text) server enc
       options (database '15', tabletype 'list', tablekeyprefix 'enc_l');
create foreign table enc_raw(key text, value text) server enc
       options (database '15', tablekeyprefix 'enc_', use_database_encoding 'true');

\! redis-cli -n 15 set enc_e 'é' > /dev/null
\! redis-cli -n 15 set enc_euro '€' > /dev/null
\! redis-cli -n 15 rpush enc_l1 'à' 'b' 'ç' > /dev/null

-- a UTF-8 value reads back converted
select * from enc_s where key = 'enc_e';
-- a character LATIN1 cannot hold is an error, not mojibake
select * from enc_s where key = 'enc_euro';
-- array elements are converted
select * from enc_l where key = 'enc_l1';
-- and so is an array literal built for a text column, once
select * from enc_lt where key = 'enc_l1';
-- bytea is never converted
select * from enc_b where key = 'enc_e';
-- use_database_encoding on: the bytes pass through, read as LATIN1
select * from enc_raw where key = 'enc_e';

create foreign table enc_h(key text, value text[]) server enc
       options (database '15', tabletype 'hash', tablekeyprefix 'enc_h');
create foreign table enc_pfx(key text, value text) server enc
       options (database '15', tablekeyprefix 'enc_clé_');

-- what is written is UTF-8
insert into enc_s values ('enc_ins', 'é');
\! redis-cli -n 15 --no-raw get enc_ins
-- a pushed-down non-ASCII key is looked up in UTF-8, and comes back converted
\! redis-cli -n 15 set 'enc_clé' v > /dev/null
select * from enc_s where key = 'enc_clé';
-- a non-ASCII key prefix matches keys other clients wrote, and checks inserts
\! redis-cli -n 15 set 'enc_clé_a' x > /dev/null
select * from enc_pfx;
insert into enc_pfx values ('enc_clé_b', 'y');
select * from enc_pfx where key = 'enc_clé_b';
insert into enc_pfx values ('enc_cle_c', 'z');
-- hash fields and values are converted both ways
insert into enc_h values ('enc_h1', '{fé,và}');
\! redis-cli -n 15 --no-raw hgetall enc_h1
select * from enc_h where key = 'enc_h1';
-- use_database_encoding on writes the database's own bytes
insert into enc_raw values ('enc_rawins', 'é');
\! redis-cli -n 15 --no-raw get enc_rawins
-- the table's setting wins over the server's, either way
alter server enc options (add use_database_encoding 'true');
alter foreign table enc_s options (add use_database_encoding 'false');
select * from enc_s where key = 'enc_e';
select * from enc_b where key = 'enc_e';
select * from enc_raw where key = 'enc_e';
alter foreign table enc_s options (drop use_database_encoding);
select * from enc_s where key = 'enc_e';
alter server enc options (drop use_database_encoding);
-- a message quoting a non-ASCII key escapes it, rather than raise again
insert into enc_s values ('enc_clé', 'w');
-- and so does one raised when Redis refuses a write: here the key set is a
-- string, so SADD fails. Only the message's own part is shown; the rest is
-- Redis's wording.
\! redis-cli -n 15 set enc_ks notaset > /dev/null
create foreign table enc_kst(key text, value text) server enc
       options (database '15', tablekeyset 'enc_ks');
do $$
begin
  insert into enc_kst values ('enc_ksé', 'v');
exception when others then
  raise notice '%', split_part(sqlerrm, ':', 1);
end
$$;
-- a geo table's key and members are converted too, whoever wrote them
create foreign table enc_geo(member text, lat double precision, long double precision)
       server enc options (database '15', tabletype 'geo', singleton_key 'enc_géo');
insert into enc_geo values ('Città', 41.9, 12.5);
\! redis-cli -n 15 geoadd 'enc_géo' 2.35 48.86 'Fès' > /dev/null
\! redis-cli -n 15 --no-raw zrange 'enc_géo' 0 -1
select member, round(lat::numeric, 2) as lat, round(long::numeric, 2) as long
from enc_geo order by member;
update enc_geo set member = 'Fès2' where member = 'Fès';
\! redis-cli -n 15 --no-raw zrange 'enc_géo' 0 -1

\connect :"regress_db"
drop database regress_redis_enc_latin1;
\! redis-cli -n 15 del enc_e enc_euro enc_l1 enc_ins 'enc_clé' 'enc_clé_a' 'enc_clé_b' enc_h1 enc_rawins enc_ks 'enc_ksé' 'enc_géo' > /dev/null

-- ================
-- the matrix: twenty pangrams in a handful of encodings
-- ================
\! redis-cli < test/redis_utf8_ini > /dev/null
\set enc UTF8
\i test/common/encoding_block.sql
\set enc EUC_JP
\i test/common/encoding_block.sql
\set enc LATIN1
\i test/common/encoding_block.sql
\set enc WIN1251
\i test/common/encoding_block.sql
\set enc SQL_ASCII
\i test/common/encoding_block.sql
\! redis-cli < test/redis_utf8_del > /dev/null

-- ================
-- EUC_JIS_2004 and EUC_TW refuse conversion: PostgreSQL converts some UTF-8
-- characters (C1 controls; CNS planes 3-7) into sequences these encodings
-- themselves reject, which would put invalid text in the database. With
-- use_database_encoding on, the bytes pass through as before.
-- ================
\! redis-cli -n 15 set enc_ascii plain > /dev/null
drop database if exists regress_redis_enc_euc_tw;
create database regress_redis_enc_euc_tw encoding 'EUC_TW' locale 'C' template template0;
\connect regress_redis_enc_euc_tw
\encoding UTF8
create extension redis_fdw;
create server enc foreign data wrapper redis_fdw;
create user mapping for public server enc;
create foreign table enc_t(key text, value text) server enc
       options (database '15', tablekeyprefix 'enc_');
select * from enc_t where key = 'enc_ascii';
alter foreign table enc_t options (add use_database_encoding 'true');
select * from enc_t where key = 'enc_ascii';
\connect :"regress_db"
drop database regress_redis_enc_euc_tw;
drop database if exists regress_redis_enc_euc_jis_2004;
create database regress_redis_enc_euc_jis_2004 encoding 'EUC_JIS_2004' locale 'C' template template0;
\connect regress_redis_enc_euc_jis_2004
\encoding UTF8
create extension redis_fdw;
create server enc foreign data wrapper redis_fdw;
create user mapping for public server enc;
create foreign table enc_t(key text, value text) server enc
       options (database '15', tablekeyprefix 'enc_');
select * from enc_t where key = 'enc_ascii';
alter foreign table enc_t options (add use_database_encoding 'true');
select * from enc_t where key = 'enc_ascii';
\connect :"regress_db"
drop database regress_redis_enc_euc_jis_2004;
\! redis-cli -n 15 del enc_ascii > /dev/null

\i test/common/epilogue.sql
