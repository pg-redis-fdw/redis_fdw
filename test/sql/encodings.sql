-- Encoding conversion (issue #102). Text in Redis is UTF-8, and redis_fdw
-- converts it to and from the database encoding unless convert_utf8 is off.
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
       options (database '15', tablekeyprefix 'enc_', convert_utf8 'false');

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
-- convert_utf8 off: the bytes pass through, read as LATIN1
select * from enc_raw where key = 'enc_e';

\connect :"regress_db"
drop database regress_redis_enc_latin1;
\! redis-cli -n 15 del enc_e enc_euro enc_l1 > /dev/null

\i test/common/epilogue.sql
