#!/bin/bash
#
# Tests for check-installed-version.sh. Each case copies the files the check
# reads (META.json and redis_fdw.control) into a scratch directory, breaks
# (or deliberately doesn't break) one of them, runs the check against the
# installed build, and checks the exit status and the message. Every case
# must also leave no scratch database behind.
#
# Needs what the check needs: jq, psql, and a server reachable with libpq's
# defaults, with redis_fdw installed and a role that can create databases.

set -u

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
check="$here/check-installed-version.sh"
db=redis_fdw_version_check
failures=0

leftover()
{
	psql -X -A -t -q -d postgres \
		-c "select count(*) from pg_database where datname = '$db'"
}

# run_case NAME EXPECTED_EXIT EXPECTED_MESSAGE MUTATION [ARGS...]
# MUTATION is a shell snippet run inside the scratch copy. EXPECTED_MESSAGE
# is a grep -E pattern that stderr must match; empty means stderr must be
# empty.
run_case()
{
	local name=$1 expected=$2 message=$3 mutation=$4
	shift 4
	local tmp err status left
	tmp=$(mktemp -d)
	cp "$root"/META.json "$root"/redis_fdw.control "$tmp"/
	(cd "$tmp" && eval "$mutation")
	err=$(CHECK_VERSION_ROOT=$tmp "$check" "$@" 2>&1 >/dev/null)
	status=$?
	rm -rf "$tmp"
	left=$(leftover)
	if [ "$status" -ne "$expected" ]; then
		echo "not ok - $name: exit $status, expected $expected${err:+ ($err)}"
		failures=$((failures + 1))
	elif [ -z "$message" ] && [ -n "$err" ]; then
		echo "not ok - $name: unexpected output: $err"
		failures=$((failures + 1))
	elif [ -n "$message" ] && ! grep -qE "$message" <<<"$err"; then
		echo "not ok - $name: no message matching '$message'${err:+ ($err)}"
		failures=$((failures + 1))
	elif [ "$left" != 0 ]; then
		echo "not ok - $name: left database $db behind"
		failures=$((failures + 1))
	else
		echo "ok - $name"
	fi
}

set_meta()
{
	jq "$1" META.json > META.json.new && mv META.json.new META.json
}

set_control()
{
	sed -i "s/^default_version = .*/default_version = '$1'/" redis_fdw.control
}

release=$(jq -r .version "$root/META.json")

run_case clean          0 '' ':'
run_case clean_tag      0 '' ':' --tag "v$release"
run_case tag_patch      1 "^installed version check: tag mismatch: v9\.9\.9 vs v$release" ':' --tag v9.9.9
run_case tag_empty      2 '^usage: ' ':' --tag ''
run_case tag_no_value   2 '^usage: ' ':' --tag
run_case release_differs 1 "^installed version check: release mismatch: $release vs 9\.9\.9" "set_meta '.version = \"9.9.9\"'"
run_case sql_differs    1 '^installed version check: sql version mismatch: .* vs 9\.8 ' 'set_control 9.8'
run_case int_differs    1 '^installed version check: int version mismatch: [0-9]+ vs 908 ' 'set_control 9.8'
run_case control_malformed 1 "^installed version check: default_version .* is not major.minor: 'two'" 'set_control two'

# A leftover scratch database from an interrupted run is dropped first.
psql -X -q -d postgres -c "create database $db" >/dev/null 2>&1
run_case stale_database 0 '' ':'

if [ "$failures" -ne 0 ]; then
	echo "$failures case(s) failed"
	exit 1
fi
