#!/bin/bash
# CI: computes the remaining minutes the Build step may run (step output
# "minutes"), so it stops BUILD_DEADLINE_MINUTES after JOB_START while leaving
# enough margin to report sccache stats and upload the time-limit marker.
set -euo pipefail
elapsed=$(( ($(date +%s) - JOB_START) / 60 ))
minutes=$(( BUILD_DEADLINE_MINUTES - elapsed ))
[ "$minutes" -ge 1 ] || minutes=1
echo "Job running for ${elapsed} min; the build may run for ${minutes} min"
echo "minutes=$minutes" >> "$GITHUB_OUTPUT"
