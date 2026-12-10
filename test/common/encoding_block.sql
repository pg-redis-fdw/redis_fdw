-- One database encoding's run of the encodings matrix, included by
-- test/sql/encodings.sql with the psql variable "enc" set to the encoding.
--
-- For each of the 20 seeded pangrams, read it by key, write it back under
-- "<key>+", check through a bytea table that the bytes stored are the
-- seed's own - UTF-8 in, UTF-8 out - and delete the copy. Each key prints one
-- line: its text, or the error that stopped it, which for a character the
-- encoding cannot hold is 22P05. Every lookup names its key, so nothing here
-- depends on the order SCAN lists keys in.

\set encdb regress_redis_enc_:enc
drop database if exists :"encdb";
create database :"encdb" encoding :'enc' locale 'C' template template0;
\connect :"encdb"
\encoding UTF8
create extension redis_fdw;
create server enc foreign data wrapper redis_fdw;
create user mapping for public server enc;
create foreign table u(key text, t text) server enc
       options (database '15', tablekeyprefix 'utf_');
create foreign table ub(key text, t bytea) server enc
       options (database '15', tablekeyprefix 'utf_');
do $$
declare
  k text;
  v text;
begin
  foreach k in array array['utf_ara','utf_arm','utf_aze','utf_bel','utf_bul',
      'utf_cze','utf_epo','utf_eus','utf_fra','utf_gle','utf_gre','utf_heb',
      'utf_jap','utf_kor','utf_lav','utf_pol','utf_rus','utf_spa','utf_srp',
      'utf_ukr']
  loop
    begin
      select t into strict v from u where key = k;
      insert into u values (k || '+', v);
      if (select t from ub where key = k || '+') is distinct from
         (select t from ub where key = k) then
        raise notice '%: round trip changed the bytes', k;
      end if;
      delete from u where key = k || '+';
      raise notice '%: %', k, v;
    exception when others then
      raise notice '%: % %', k, sqlstate, sqlerrm;
    end;
  end loop;
end
$$;
\connect :"regress_db"
drop database :"encdb";
