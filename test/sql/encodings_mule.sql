-- MULE_INTERNAL refuses UTF-8 conversion: PostgreSQL has no conversion
-- between the two at all. PostgreSQL 19 removed the encoding, so the Makefile
-- runs this module only on earlier servers. The rest of the encoding cases are
-- in the encodings module.

\i test/common/prologue.sql

\if :db15_not_empty
\echo 'db 15 is not empty - refusing to run rather than destroy data'
\q
\endif

select current_database() as regress_db \gset

\! redis-cli -n 15 set enc_ascii plain > /dev/null
-- MULE_INTERNAL has no UTF-8 conversion at all
drop database if exists regress_redis_enc_mule;
create database regress_redis_enc_mule encoding 'MULE_INTERNAL' locale 'C' template template0;
\connect regress_redis_enc_mule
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
drop database regress_redis_enc_mule;
\! redis-cli -n 15 del enc_ascii > /dev/null

\i test/common/epilogue.sql
