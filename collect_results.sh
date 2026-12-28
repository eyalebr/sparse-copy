#!/bin/bash
# Runs the verification protocol (section 5 of the exercise) and saves all the
# output to results.txt, for pasting into the design document.
# Run it in the folder that holds sparse_copy.c, Makefile and
# sparse_input_10mb.txt:   bash collect_results.sh
set -u
IN=sparse_input_10mb.txt
OUT=sparse_output.bin
TRACE=sparse_output_trace.bin

[ -f "$IN" ] || { echo "Missing $IN in this folder"; exit 1; }
command -v strace >/dev/null || { echo "Run first: sudo apt install strace"; exit 1; }

run() { echo; echo "\$ $*"; "$@" 2>&1; }

{
    rm -f "$OUT" "$TRACE"
    run gcc -std=c17 -Wall -Wextra -Werror -pedantic sparse_copy.c -o sparse_copy
    run ./sparse_copy "$IN" "$OUT"; echo "exit code: $?"
    run ls -lh "$IN" "$OUT"
    run du -h "$IN" "$OUT"
    run stat "$IN" "$OUT"
    run strace -c ./sparse_copy "$IN" "$TRACE"

    echo
    echo "=== Integrity: source with '0' turned into NUL, compared with the copy ==="
    if tr '0' '\000' < "$IN" | cmp - "$OUT"; then echo "IDENTICAL"; else echo "DIFFERENT"; fi

    echo
    echo "=== Effect of buffer size ==="
    printf '%10s %8s %8s %8s %12s\n' buffer read write lseek "disk(KiB)"
    for b in 64 512 1024 4096 16384 65536 1048576; do
        rm -f "$TRACE"
        strace -o trace.tmp ./sparse_copy "$IN" "$TRACE" "$b"
        printf '%10s %8s %8s %8s %12s\n' "$b" "$(grep -c '^read(' trace.tmp)" \
            "$(grep -c '^write(' trace.tmp)" "$(grep -c '^lseek(' trace.tmp)" \
            "$(du -k "$TRACE" | cut -f1)"
    done
    rm -f trace.tmp "$TRACE"
} 2>&1 | tee results.txt
