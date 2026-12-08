/*-------------------------------------------------------------------------
 *
 *                foreign-data wrapper for Redis
 *
 * Copyright (c) 2011 - 2025, PostgreSQL Global Development Group
 *
 * This software is released under the PostgreSQL Licence
 *
 * Author: Dave Page <dpage@pgadmin.org>
 *
 * IDENTIFICATION
 *                redis_fdw/redis_fdw--2.0--2.1.sql
 *
 *-------------------------------------------------------------------------
 */

\echo Use "ALTER EXTENSION redis_fdw UPDATE TO '2.1'" to load this file. \quit

COMMENT ON FUNCTION redis_fdw_version()
IS 'Returns the installed redis_fdw SQL extension version as major * 100 + minor';

CREATE FUNCTION redis_fdw_sql_version()
RETURNS text
AS 'MODULE_PATHNAME'
LANGUAGE C STRICT STABLE PARALLEL SAFE;

COMMENT ON FUNCTION redis_fdw_sql_version()
IS 'Returns the installed redis_fdw SQL extension version';

CREATE FUNCTION redis_fdw_release()
RETURNS text
AS 'MODULE_PATHNAME'
LANGUAGE C STRICT STABLE PARALLEL SAFE;

COMMENT ON FUNCTION redis_fdw_release()
IS 'Returns the redis_fdw release version';
