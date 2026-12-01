# Run one make test stage, preserving its diagnostics and exit status.
stage=$1
shift

if [ "${V:-0}" = 1 ]; then
    printf '%s: %s\n' "$stage" "$*"
    "$@" && exit 0
    status=$?
    printf 'FAIL: %s (exit %s)\n' "$stage" "$status" >&2
else
    if output=$("$@" 2>&1); then
        printf '[       OK ] %s\n' "$stage"
        exit 0
    else
        status=$?
    fi
    printf 'FAIL: %s (exit %s)\n%s\n' "$stage" "$status" "$output" >&2
fi
exit "$status"
