#!/bin/sh
# Combine per-run test counts recorded by test/test.sh into one summary.
#
# Each line of the counts file holds three integers: "<pass> <skip> <fail>",
# appended by every test.sh invocation run under `make check`.  Prints the
# combined summary and exits nonzero when any run failed, so `make check`
# keeps failing in that case.

counts_path="$1"
pass_count=0
skip_count=0
fail_count=0
lineno=0
rows=0

if [ ! -f "${counts_path}" ] || [ ! -r "${counts_path}" ]; then
  echo "error: '${counts_path}' is not a readable regular file" 1>&2
  exit 1
fi

# No pathname expansion: a counts line must never be glob-matched.
set -f
while IFS= read -r line || [ -n "${line}" ]; do
  lineno=$((lineno + 1))
  set -- ${line}
  if [ $# -eq 0 ]; then
    continue
  fi
  valid=1
  if [ $# -ne 3 ]; then
    valid=0
  else
    for field in "$1" "$2" "$3"; do
      case "${field}" in
        ''|*[!0-9]*)
          valid=0
          ;;
      esac
    done
  fi
  if [ ${valid} -eq 0 ]; then
    echo "error: malformed counts file '${counts_path}' " \
      "line ${lineno}: '${line}'" 1>&2
    exit 1
  fi
  pass_count=$((pass_count + $1))
  skip_count=$((skip_count + $2))
  fail_count=$((fail_count + $3))
  rows=$((rows + 1))
done < "${counts_path}"

# Every check run records at least one row; an empty file means no suite
# reported, which must never read as a pass.
if [ ${rows} -eq 0 ]; then
  echo "error: no test results in '${counts_path}'" 1>&2
  exit 1
fi

total_count=$((pass_count + skip_count + fail_count))
echo
echo "Combined test suite summary: pass: ${pass_count}/${total_count}," \
  "skip: ${skip_count}/${total_count}, fail: ${fail_count}/${total_count}"
if [ ${fail_count} -gt 0 ]; then
  exit 1
fi
exit 0
