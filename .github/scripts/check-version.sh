#!/bin/bash
#
# Check that redis_fdw's version numbers agree with each other.
#
# There are two numbers, kept separate on purpose:
#
#   the release   - META.json "version" (e.g. 3.0.0), and the C string
#                   REDIS_FDW_RELEASE returned by redis_fdw_release(), which
#                   must be identical
#   the extension - default_version in redis_fdw.control (e.g. 2.1), and
#                   META.json's provides.redis_fdw, which changes only when
#                   the extension's SQL objects change; redis_fdw_version()
#                   and redis_fdw_sql_version() read it from the catalog, so
#                   it has no C copy to check
#
# The extension's install script and an upgrade script to it must both
# exist and be installed by the Makefile.
#
# Usage: check-version.sh [--tag TAG]
#
# With --tag, also require TAG to be "v" followed by META.json's version,
# for a run triggered by pushing a release tag. Every mismatch is reported
# on stderr; the exit status is 1 if there was any.
#
# Needs jq. CHECK_VERSION_ROOT overrides the repository root, which is
# otherwise found from this script's own location.

set -u

root=${CHECK_VERSION_ROOT:-$(cd "$(dirname "$0")/../.." && pwd)}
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
	echo "version check: $*" >&2
	failed=1
}

# major.minor of a version string such as 3.10.0 or 2.0, as "major minor",
# with leading zeros dropped so they compare as numbers; empty if malformed.
# With "full", require major.minor.patch, as PGXN does for a release.
major_minor()
{
	local re='^([0-9]+)\.([0-9]+)($|[.-])'
	[ "${2-}" = full ] && re='^([0-9]+)\.([0-9]+)\.[0-9]+($|[-+])'
	if [[ $1 =~ $re ]]; then
		echo "$((10#${BASH_REMATCH[1]})) $((10#${BASH_REMATCH[2]}))"
	fi
}

meta="$root/META.json"
release=$(jq -r '.version // empty' "$meta")
ext_meta=$(jq -r '.provides.redis_fdw.version // empty' "$meta")
ext_file=$(jq -r '.provides.redis_fdw.file // empty' "$meta")
code=$(sed -nE 's/^#define[[:space:]]+REDIS_FDW_RELEASE[[:space:]]+"([^"]*)".*/\1/p' "$root/redis_fdw.c")
ext_control=$(sed -nE "s/^default_version[[:space:]]*=[[:space:]]*'([^']*)'.*/\1/p" "$root/redis_fdw.control")
# the value of DATA: every "DATA =" or "DATA +=" line, with backslash-
# continued lines joined on; a plain or ":=" assignment starts it over
data=$(awk '
	!cont && /^DATA[[:space:]]*(\+|:)?=/ {
		if ($0 !~ /^DATA[[:space:]]*\+=/) val = ""
		sub(/^[^=]*=/, "")
		cont = 1
	}
	cont {
		cont = /\\$/
		sub(/\\$/, "")
		val = val " " $0
	}
	END { print val }' "$root/Makefile")

# 1. the release: META.json version against the C string
if [ -z "$(major_minor "$release" full)" ]; then
	fail "META.json version is not major.minor.patch: '$release'"
elif [ -z "$code" ] || [ "$(wc -l <<<"$code")" -ne 1 ]; then
	fail "expected one REDIS_FDW_RELEASE #define in redis_fdw.c, found: '${code//$'\n'/, }'"
elif [ "$code" != "$release" ]; then
	fail "release mismatch: META.json version $release vs REDIS_FDW_RELEASE $code"
fi

# 2. the extension: META.json provides against the control file
if [ -z "$ext_control" ]; then
	fail "no default_version found in redis_fdw.control"
elif [ -z "$(major_minor "$ext_control")" ]; then
	fail "redis_fdw.control default_version is not major.minor: '$ext_control'"
elif [ -z "$(major_minor "$ext_meta")" ]; then
	fail "META.json provides.redis_fdw.version is not a version: '$ext_meta'"
elif [ "$(major_minor "$ext_meta")" != "$(major_minor "$ext_control")" ]; then
	fail "extension mismatch: META.json provides.redis_fdw.version '$ext_meta' vs redis_fdw.control default_version '$ext_control'"
fi

# 3. the default version's install script exists and is installed
script="redis_fdw--$ext_control.sql"
if [ -n "$ext_control" ]; then
	[ -f "$root/$script" ] || fail "install script mismatch: $script vs no such file"
	[[ " $data " == *" $script "* ]] || fail "install script mismatch: $script vs Makefile DATA:$data"
fi

# 4. an upgrade script to the default version exists and is installed, so
#    existing installs can reach it with ALTER EXTENSION ... UPDATE
if [ -n "$ext_control" ]; then
	found=
	for f in "$root"/redis_fdw--*--"$ext_control".sql; do
		[ -f "$f" ] || continue
		f=${f##*/}
		[[ " $data " == *" $f "* ]] && found=$f && break
	done
	[ -n "$found" ] || fail "upgrade script mismatch: no redis_fdw--*--$ext_control.sql both present and in Makefile DATA:$data"

	# every other version with an installed install script must reach the
	# default version through installed upgrade scripts, or installs at that
	# version are stranded
	upgrades=()
	for f in $data; do
		[[ $f =~ ^redis_fdw--([^-]+)--([^-]+)\.sql$ ]] && [ -f "$root/$f" ] &&
			upgrades+=("${BASH_REMATCH[1]} ${BASH_REMATCH[2]}")
	done
	for f in $data; do
		[[ $f =~ ^redis_fdw--([^-]+)\.sql$ ]] || continue
		start=${BASH_REMATCH[1]}
		[ "$start" = "$ext_control" ] && continue
		reached=" $start "
		frontier=$start
		while [ -n "$frontier" ] && [[ $reached != *" $ext_control "* ]]; do
			next=
			for u in "${upgrades[@]}"; do
				read -r from to <<<"$u"
				if [[ " $frontier " == *" $from "* ]] && [[ $reached != *" $to "* ]]; then
					reached+="$to "
					next+=" $to"
				fi
			done
			frontier=${next# }
		done
		[[ $reached == *" $ext_control "* ]] ||
			fail "upgrade path mismatch: $start vs $ext_control (no chain of installed upgrade scripts)"
	done
fi

# 5. META.json names that same script
if [ -n "$ext_control" ] && [ "$ext_file" != "$script" ]; then
	fail "provides file mismatch: META.json provides.redis_fdw.file '$ext_file' vs $script"
fi

# 6. a release tag names the release
if [ -n "$tag" ] && [ "$tag" != "v$release" ]; then
	fail "tag mismatch: $tag vs v$release (from META.json)"
fi

exit $failed
