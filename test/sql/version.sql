-- The version functions. redis_fdw_version() reports the release
-- (major * 100 + minor, kept in step with META.json's "version" by CI), while
-- the extension version in pg_extension is the SQL API version, which moves
-- only when the extension's SQL objects change. The two are deliberately
-- different. This module does not touch Redis, so it needs no prologue and no
-- db 15 guard.
select redis_fdw_version();
select extversion from pg_extension where extname = 'redis_fdw';
-- the hiredis version depends on the installed library, so only its sign
select redis_fdw_hiredis_version() > 0 as hiredis_version_positive;
