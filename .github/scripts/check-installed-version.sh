#!/bin/bash
#
# Check that the installed redis_fdw build reports the versions the source
# says it should. check-version.sh compares the source files with each
# other; this calls the built functions, so it also catches a library that
# was built from, or installed with, something else.
#
#   redis_fdw_release()     = META.json "version" (and, with --tag, the tag
#                             is "v" followed by it)
#   redis_fdw_sql_version() = default_version in redis_fdw.control
#   redis_fdw_version()     = major * 100 + minor of default_version
#
# Usage: check-installed-version.sh [--tag TAG]
#
# It creates the extension in a scratch database, redis_fdw_version_check,
# which it drops again on exit. It connects with libpq's defaults (the PG*
# environment variables), as a role that can create databases. Every
# mismatch is reported on stderr; the exit status is 1 if there was any.
#
# Needs jq and psql. CHECK_VERSION_ROOT overrides the repository root, which
# is otherwise found from this script's own location.

set -u

root=${CHECK_VERSION_ROOT:-$(cd "$(dirname "$0")/../.." && pwd)}
db=redis_fdw_version_check
tag=
failed=0

while [ $# -gt 0 ]; do
	case $1 in
		--tag)
			# an empty TAG would silently skip the tag check
			[ -n "${2-}" ] || { echo "usage: $0 [--tag TAG]" >&2; exit 2; }
			tag=$2; shift 2 ;;
		*) echo "usage: $0 [--tag TAG]" >&2; exit 2 ;;
	esac
done

fail()
{
	echo "installed version check: $*" >&2
	failed=1
}

psql_admin()
{
	psql -X -q -v ON_ERROR_STOP=1 -d postgres "$@"
}

release=$(jq -r '.version // empty' "$root/META.json")
ext=$(sed -nE "s/^default_version[[:space:]]*=[[:space:]]*'([^']*)'.*/\1/p" "$root/redis_fdw.control")

psql_admin -c "drop database if exists $db" 2>/dev/null
trap 'psql_admin -c "drop database if exists $db" >/dev/null 2>&1' EXIT
if ! psql_admin -c "create database $db"; then
	fail "could not create database $db"
	exit 1
fi

# one row: release | sql version | int version
if ! row=$(psql -X -A -t -q -v ON_ERROR_STOP=1 -F '|' -d "$db" \
	-c "create extension redis_fdw" \
	-c "select redis_fdw_release(), redis_fdw_sql_version(), redis_fdw_version()"); then
	fail "could not create the extension or call its version functions"
	exit 1
fi
IFS='|' read -r got_release got_sql got_int <<<"$row"

[ "$got_release" = "$release" ] ||
	fail "release mismatch: $got_release vs $release (META.json version)"
if [ -n "$tag" ] && [ "$tag" != "v$got_release" ]; then
	fail "tag mismatch: $tag vs v$got_release (redis_fdw_release())"
fi

[ "$got_sql" = "$ext" ] ||
	fail "sql version mismatch: $got_sql vs $ext (redis_fdw.control default_version)"

if [[ $ext =~ ^([0-9]+)\.([0-9]+)$ ]]; then
	want_int=$((10#${BASH_REMATCH[1]} * 100 + 10#${BASH_REMATCH[2]}))
	[ "$got_int" = "$want_int" ] ||
		fail "int version mismatch: $got_int vs $want_int (from default_version $ext)"
else
	fail "default_version in redis_fdw.control is not major.minor: '$ext'"
fi

exit $failed
