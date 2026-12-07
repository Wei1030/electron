#!/bin/bash
# CI: run after a failed Build step. Determines whether the failure was caused
# by hitting the step's timeout (so the workflow auto-continues in a new run
# using sccache) versus a real compiler/linker error.
#
# Unlike the cmd.exe wrapper bug ("The build failed with exit code ECHO is off."),
# this checks:
#   1. Missing, empty, or non-numeric $RUNNER_TEMP/build-exit
#   2. Termination signal exit codes (SIGINT=130, SIGKILL=137, SIGTERM=143,
#      Windows STATUS_CONTROL_C_EXIT=3221225786 / -1073741510)
#   3. Elapsed wall-clock time reaching BUILD_DEADLINE_MINUTES - 2
set -euo pipefail

elapsed=$(( ($(date +%s) - JOB_START) / 60 ))
deadline="${BUILD_DEADLINE_MINUTES:-335}"
exit_file="${RUNNER_TEMP}/build-exit"

is_timeout=false
reason=""

if [ ! -f "$exit_file" ]; then
  is_timeout=true
  reason="build-exit file not written (step terminated at time limit)"
else
  raw_rc="$(tr -d '\r\n ' < "$exit_file" || true)"
  if ! [[ "$raw_rc" =~ ^-?[0-9]+$ ]]; then
    is_timeout=true
    reason="non-numeric exit code '${raw_rc}' (interrupted by timeout)"
  elif [ "$raw_rc" = "130" ] || [ "$raw_rc" = "137" ] || [ "$raw_rc" = "143" ] || \
       [ "$raw_rc" = "3221225786" ] || [ "$raw_rc" = "-1073741510" ]; then
    is_timeout=true
    reason="interrupted with signal exit code ${raw_rc}"
  elif [ "$elapsed" -ge $(( deadline - 2 )) ]; then
    is_timeout=true
    reason="elapsed ${elapsed}m reached deadline ${deadline}m (exit code ${raw_rc})"
  else
    echo "The build failed with exit code ${raw_rc} after ${elapsed} min (deadline ${deadline} min)"
  fi
fi

if [ "$is_timeout" = true ]; then
  echo "::warning::The build reached its time limit (${reason}). Its compiled objects are cached; with sccache it will be continued in a new run."
  echo "$PLATFORM_KEY" > "${RUNNER_TEMP}/time-limit-marker"
  echo "reached=true" >> "$GITHUB_OUTPUT"
fi
