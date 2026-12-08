-- The version functions. redis_fdw_sql_version() and redis_fdw_version()
-- report the installed SQL extension version, read from pg_extension (the
-- latter as major * 100 + minor), so they follow ALTER EXTENSION ... UPDATE.
-- redis_fdw_release() reports the release of the loaded library; its exact
-- value is checked against META.json in CI, so only its shape is tested here.
-- This module does not touch Redis, so it needs no prologue and no db 15
-- guard.

-- a fresh install
select redis_fdw_sql_version();
select redis_fdw_sql_version() = extversion as matches_catalog
  from pg_extension where extname = 'redis_fdw';
select redis_fdw_version();
select redis_fdw_release() ~ '^[0-9]+\.[0-9]+\.[0-9]+$' as release_is_semver;
-- the hiredis version depends on the installed library, so only its sign
select redis_fdw_hiredis_version() > 0 as hiredis_version_positive;
-- on PostgreSQL 18 and later the library also reports the release to
-- pg_get_loaded_modules(); the query runs dynamically because older servers
-- don't have that function, and it prints nothing unless they disagree
do $$
declare
  v text;
begin
  if current_setting('server_version_num')::int >= 180000 then
    execute $q$select version from pg_get_loaded_modules()
                where module_name = 'redis_fdw'$q$ into v;
    if v is distinct from redis_fdw_release() then
      raise exception 'pg_get_loaded_modules() reports % for redis_fdw, but redis_fdw_release() is %',
        coalesce(v, 'no version'), redis_fdw_release();
    end if;
  end if;
end $$;

-- a 2.0 install, as left by an older release, then updated
drop extension redis_fdw;
create extension redis_fdw version '2.0';
select redis_fdw_version();
select count(*) from pg_proc
 where proname in ('redis_fdw_sql_version', 'redis_fdw_release');
alter extension redis_fdw update;
select redis_fdw_sql_version(), redis_fdw_version();

-- a 1.0 install, which has none of the version functions, updated through
-- 2.0 to the current version
drop extension redis_fdw;
create extension redis_fdw version '1.0';
select count(*) from pg_proc
 where proname like 'redis\_fdw\_%version' or proname = 'redis_fdw_release';
alter extension redis_fdw update;
select redis_fdw_sql_version(), redis_fdw_version();
select p.proname
  from pg_depend d join pg_proc p on p.oid = d.objid
 where d.classid = 'pg_proc'::regclass
   and d.refclassid = 'pg_extension'::regclass
   and d.refobjid = (select oid from pg_extension where extname = 'redis_fdw')
 order by 1;

-- in a non-default schema, then put back as the next module expects
drop extension redis_fdw;
create schema fdwver;
create extension redis_fdw schema fdwver;
select fdwver.redis_fdw_sql_version(), fdwver.redis_fdw_version();
drop extension redis_fdw;
drop schema fdwver;
create extension redis_fdw;
