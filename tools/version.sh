#!/bin/sh
# SPDX-License-Identifier: MIT
#
# esh's version from git: the last "v*" tag, then the number of commits
# since it and the current commit when not on the tag, e.g. "0.1-12-a07a4c5".
# Local changes to tracked files count as one more commit, so that the
# number does not change when they are committed.
#
# usage: tools/version.sh            prints the version
#        tools/version.sh -o file    writes '#define ESH_VERSION "..."' to
#                                    <file>, and ESH_BUILD, the date and
#                                    time (UTC, to the minute), only if one
#                                    changed: a build in a new minute
#                                    compiles that file again, so that two
#                                    images can be told apart even when the
#                                    version is the same (a change in
#                                    espux, or not committed yet)
# Before the first tag, "0.0-<commits>-<commit>". Without git (e.g. an
# archive), the version is "unknown".

top=$(dirname "$0")/..
v=$(cd "$top" && {
	git rev-parse HEAD >/dev/null 2>&1 || exit 1
	if tag=$(git describe --tags --match 'v*' --abbrev=0 2>/dev/null); then
		n=$(git rev-list --count "$tag"..HEAD)
	else
		tag=v0.0
		n=$(git rev-list --count HEAD)
	fi
	git diff --quiet HEAD -- 2>/dev/null || n=$((n + 1))
	if [ "$n" -gt 0 ]; then
		echo "${tag#v}-$n-$(git log -1 --pretty=%h --abbrev=7)"
	else
		echo "${tag#v}"
	fi
}) || v=unknown

if [ "$1" != "-o" ]; then
	echo "$v"
	exit 0
fi
line="#define ESH_VERSION \"$v\"
#define ESH_BUILD \"$(date -u '+%Y-%m-%d %H:%M') UTC\""
[ "$(cat "$2" 2>/dev/null)" = "$line" ] || echo "$line" > "$2"
