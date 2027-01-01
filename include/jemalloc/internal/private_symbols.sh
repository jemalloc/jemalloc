#!/bin/sh
#
# Generate private_symbols[_jet].awk.
#
# Usage: private_symbols.sh <sym_prefix> <sym>*
#
# <sym_prefix> is typically "" or "_".

sym_prefix=$1
shift

cat <<EOF
#!/usr/bin/env awk -f

BEGIN {
  sym_prefix = "${sym_prefix}"
  # Store exported symbol names as keys in exported_symbols, one statement per
  # name: POSIX awk doesn't allow a string literal to continue onto another line.
EOF

for public_sym in "$@" ; do
  cat <<EOF
  exported_symbols["${sym_prefix}${public_sym}"] = 1
EOF
done

cat <<"EOF"
}

# Process 'nm -P -t d <c_source.o>' output.  GNU nm omits a trailing size
# field when the ELF symbol size is zero, so accept both three and four fields.
#
# Handle lines like:
#   opt_junk D 8 1
#   tsd_tls L 0 1920
#   prof_active_get T 0
((NF == 3 || NF == 4) &&
 $2 ~ /^[ABCDGLNRSTVW]$/ &&
 !($1 in exported_symbols) &&
 $1 ~ /^[A-Za-z_][A-Za-z0-9_]*$/ &&
 $3 ~ /^[0-9]+$/) {
  print substr($1, 1+length(sym_prefix), length($1)-length(sym_prefix))
  next
}

# Process 'dumpbin /SYMBOLS <c_source.obj>' output.
#
# Handle lines like:
#   353 00008098 SECT4  notype       External     | opt_junk
#   3F1 00000000 SECT7  notype ()    External     | malloc_initialized
($3 ~ /^SECT[0-9]+/ && $(NF-2) == "External" && !($NF in exported_symbols) &&
 $NF ~ /^[A-Za-z_][A-Za-z0-9_]*$/) {
  print $NF
}
EOF
