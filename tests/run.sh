#!/bin/sh
# Runs every test through ./esh in a scratch directory and compares
# stdout+stderr with the matching .out file. Set UPDATE=1 to regenerate.

top=$(cd "$(dirname "$0")/.." && pwd)
esh=$(cd "$(dirname "${ESH:-$top/esh}")" && pwd)/$(basename "${ESH:-$top/esh}")
pass=0
fail=0
# the slot of "ota" (http.esh), in each test's directory
export ESH_OTA_SLOT=ota.slot

# bg*: only where commands run in the background (not with nolibc)
nobg=
"$esh" -c ': &' >/dev/null 2>&1 || nobg=1

# *.esh are run as scripts, *.in are typed into the REPL on stdin
for t in "$top"/tests/*.esh "$top"/tests/*.in; do
	name=$(basename "$t")
	name=${name%.*}
	case "$name" in bg*) if [ -n "$nobg" ]; then echo "skipped: $name (no background)"; continue; fi ;; esac
	dir=$(mktemp -d)
	case "$t" in
	*.esh) out=$("$esh" -d "$dir" "$t" a1 "b 2" </dev/null 2>&1; echo "[exit $?]") ;;
	*.in)  out=$("$esh" -d "$dir" <"$t" 2>&1; echo "[exit $?]") ;;
	esac
	rm -rf "$dir"
	if [ -n "$UPDATE" ]; then
		printf '%s\n' "$out" > "$top/tests/$name.out"
	fi
	if printf '%s\n' "$out" | diff -u "$top/tests/$name.out" - > /tmp/esh-test-$$.diff; then
		pass=$((pass + 1))
	else
		fail=$((fail + 1))
		echo "FAIL: $name"
		cat /tmp/esh-test-$$.diff
	fi
	rm -f /tmp/esh-test-$$.diff
done

if command -v python3 >/dev/null 2>&1; then
	if python3 "$top/tests/pty_edit.py" "$esh"; then
		pass=$((pass + 1))
	else
		fail=$((fail + 1))
		echo "FAIL: pty_edit"
	fi
	if python3 "$top/tests/session.py" "$esh"; then
		pass=$((pass + 1))
	else
		fail=$((fail + 1))
		echo "FAIL: session"
	fi
	if python3 "$top/tests/xmodem.py" "$esh" >/tmp/esh-xmodem-$$.out 2>&1; then
		pass=$((pass + 1))
	else
		fail=$((fail + 1))
		echo "FAIL: xmodem"
		cat /tmp/esh-xmodem-$$.out
	fi
	rm -f /tmp/esh-xmodem-$$.out
fi

echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
