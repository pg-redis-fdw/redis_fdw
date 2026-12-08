#!/bin/bash
#
# Tests for check-version.sh. Each case copies the files the check reads
# into a scratch directory, breaks (or deliberately doesn't break) one of
# them, and checks the exit status. A failing case must also say why on
# stderr: a usage error (exit 2) with a usage line, a mismatch (exit 1)
# with a "version check:" line.

set -u

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
check="$here/check-version.sh"
failures=0

# run_case NAME EXPECTED_EXIT MUTATION [ARGS...]
# MUTATION is a shell snippet run inside the scratch copy.
run_case()
{
	local name=$1 expected=$2 mutation=$3
	shift 3
	local tmp err status
	tmp=$(mktemp -d)
	cp "$root"/META.json "$root"/redis_fdw.c "$root"/redis_fdw.control \
	   "$root"/Makefile "$root"/redis_fdw--*.sql "$tmp"/
	(cd "$tmp" && eval "$mutation")
	err=$(CHECK_VERSION_ROOT=$tmp "$check" "$@" 2>&1 >/dev/null)
	status=$?
	rm -rf "$tmp"
	if [ "$status" -ne "$expected" ]; then
		echo "not ok - $name: exit $status, expected $expected${err:+ ($err)}"
		failures=$((failures + 1))
	elif [ "$expected" -eq 1 ] && ! grep -q '^version check: ' <<<"$err"; then
		echo "not ok - $name: failed without a 'version check:' message"
		failures=$((failures + 1))
	elif [ "$expected" -eq 2 ] && ! grep -q '^usage: ' <<<"$err"; then
		echo "not ok - $name: failed without a usage message"
		failures=$((failures + 1))
	else
		echo "ok - $name"
	fi
}

set_meta()
{
	jq "$1" META.json > META.json.new && mv META.json.new META.json
}

release_sed='s/^#define[[:space:]]+REDIS_FDW_RELEASE[[:space:]]+"[^"]*"/'

run_case clean           0 ':'
run_case clean_tag       0 ':' --tag v3.0.0
run_case tag_no_v        1 ':' --tag 3.0.0
run_case tag_short       1 ':' --tag v3.0
run_case tag_patch       1 ':' --tag v3.0.1
run_case release_stale   1 "sed -E -i '${release_sed}#define REDIS_FDW_RELEASE \"2.9.0\"/' redis_fdw.c"
run_case release_tabs    0 "sed -E -i '${release_sed}#define REDIS_FDW_RELEASE\t\"3.0.0\"/' redis_fdw.c"
run_case release_patch_differs 1 "set_meta '.version = \"3.0.1\"'"
run_case define_twice    1 "printf '#define REDIS_FDW_RELEASE \"3.0.0\"\\n' >> redis_fdw.c"
run_case release_two_part 1 "set_meta '.version = \"3.0\"'; sed -E -i '${release_sed}#define REDIS_FDW_RELEASE \"3.0\"/' redis_fdw.c" --tag v3.0
run_case ext_mismatch    1 "sed -i \"s/^default_version = .*/default_version = '2.2'/\" redis_fdw.control"
run_case sql_missing     1 'rm redis_fdw--2.1.sql'
run_case provides_file   1 "set_meta '.provides.redis_fdw.file = \"redis_fdw--2.0.sql\"'"
run_case upgrade_missing 1 'rm redis_fdw--2.0--2.1.sql'
run_case upgrade_not_in_data 1 "sed -i 's/ redis_fdw--2.0--2.1.sql//' Makefile"
run_case upgrade_wrong_source 1 "mv redis_fdw--2.0--2.1.sql redis_fdw--1.0--2.1.sql; sed -i 's/redis_fdw--2.0--2.1.sql/redis_fdw--1.0--2.1.sql/' Makefile"
run_case provides_version 1 "set_meta '.provides.redis_fdw.version = \"2.0.0\"'"

run_case tag_empty       2 ':' --tag ''
run_case tag_no_value    2 ':' --tag
# both extension versions malformed the same way, with every script
# renamed to match, so only the major.minor check can catch it
run_case ext_version_malformed 1 "for f in redis_fdw--2.1.sql redis_fdw--2.0--2.1.sql; do mv \$f \${f%2.1.sql}two.sql; done; sed -i 's/2\.1\.sql/two.sql/g' Makefile; sed -i \"s/^default_version = .*/default_version = 'two'/\" redis_fdw.control; set_meta '.provides.redis_fdw.version = \"two\" | .provides.redis_fdw.file = \"redis_fdw--two.sql\"'"
# a script listed on a later DATA += line still counts as installed
run_case data_plus_equals 0 "sed -i 's/ redis_fdw--2.0--2.1.sql//' Makefile; printf 'DATA += redis_fdw--2.0--2.1.sql\\n' >> Makefile"
# and a later DATA = starts the list over
run_case data_reassigned 1 "printf 'DATA = redis_fdw--1.0.sql\\n' >> Makefile"

# Not a scratch copy: the real tree, checked from an unrelated directory
# with no override, so the script has to find the repository itself.
err=$(cd / && env -u CHECK_VERSION_ROOT "$check" 2>&1 >/dev/null)
status=$?
if [ "$status" -eq 0 ]; then
	echo "ok - other_cwd"
else
	echo "not ok - other_cwd: exit $status${err:+ ($err)}"
	failures=$((failures + 1))
fi

if [ "$failures" -ne 0 ]; then
	echo "$failures case(s) failed"
	exit 1
fi
