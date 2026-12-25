#!/bin/sh
# CHORA-INV-02 Pure-Core Header & Compiler-Flag Firewall Gate (ADR-0017 CHORA-230)
set -eu

REPO_ROOT="${1:-.}"
CORE_DIR="$REPO_ROOT/src/core"
CMAKE_FILE="$REPO_ROOT/CMakeLists.txt"

if [ ! -d "$CORE_DIR" ]; then
    echo "FAIL: missing $CORE_DIR"
    exit 1
fi

FORBIDDEN_HEADERS='(<fstream>|<filesystem>|<iostream>|<chrono>|<sys/socket\.h>|<pthread\.h>|<unistd\.h>|<cstdio>|<stdio\.h>|<fcntl\.h>|<sys/file\.h>|<thread>)'

HITS=$(grep -rnE "^[[:space:]]*#[[:space:]]*include[[:space:]]*$FORBIDDEN_HEADERS" "$CORE_DIR" || true)
if [ -n "$HITS" ]; then
    echo "FAIL CHORA-INV-02: forbidden header(s) found under src/core/:"
    echo "$HITS"
    exit 1
fi

# Verify no forbidden fast-math flags in src/core/
CORE_FM=$(grep -rnE '(-ffast-math|-Ofast|-funsafe-math-optimizations|-fassociative-math|-ffp-contract=(fast|on))' "$CORE_DIR" || true)
if [ -n "$CORE_FM" ]; then
    echo "FAIL CHORA-INV-02: fast-math directive found under src/core/:"
    echo "$CORE_FM"
    exit 1
fi

# Verify CMakeLists.txt enforces strict IEEE-754 flags and never enables fast-math outside the guard check
if ! grep -q -- '-ffp-contract=off' "$CMAKE_FILE" || \
   ! grep -q -- '-fno-fast-math' "$CMAKE_FILE" || \
   ! grep -q -- '-fno-associative-math' "$CMAKE_FILE"; then
    echo "FAIL CHORA-INV-02: CMakeLists.txt missing required strict FP flags"
    exit 1
fi

BAD_CMAKE=$(grep -nE 'target_compile_options|add_compile_options|CMAKE_CXX_FLAGS' "$CMAKE_FILE" \
    | grep -v 'MATCHES' \
    | grep -E '(-ffast-math|-Ofast|-funsafe-math-optimizations|-fassociative-math|-ffp-contract=(fast|on))' || true)
if [ -n "$BAD_CMAKE" ]; then
    echo "FAIL CHORA-INV-02: fast-math enabled in CMakeLists.txt:"
    echo "$BAD_CMAKE"
    exit 1
fi

echo "pure_core_firewall: ok"
