#!/usr/bin/env bash
# RULE_LAUNCH_CUSTOM for cross builds: runs build-time Windows tools (*.exe) through Wine and
# passes absolute Linux paths as Z:\ paths (CLI11 on Windows reads "/mnt/..." as a /option).
# Any other command runs unchanged.
if [[ "${1:-}" == *.exe ]]; then
  args=()
  for a in "$@"; do
    if [[ "$a" == /* && -e "$a" ]]; then a="Z:${a//\//\\}"; fi
    args+=("$a")
  done
  exec wine "${args[@]}"
fi
exec "$@"
