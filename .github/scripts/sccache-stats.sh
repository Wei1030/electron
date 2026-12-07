#!/bin/bash
# Prints sccache statistics and a summary of errors from SCCACHE_ERROR_LOG.
sccache --show-stats || true
log="${SCCACHE_ERROR_LOG:-}"
if [ -n "$log" ] && [ -f "$log" ]; then
  echo
  echo "$log: $(wc -c < "$log") bytes; most frequent errors:"
  grep -iE "error|fail" "$log" \
    | sed -E 's/\[[^]]*\] *:? *//g;s/[0-9a-f]{16,}/H/g; s/[0-9]+/N/g' \
    | cut -c1-300 | sort | uniq -c | sort -rn | head -30 || true
fi
exit 0
