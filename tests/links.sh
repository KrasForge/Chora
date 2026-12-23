#!/bin/sh
# links.sh FILE...: each file needs only the C and C++ runtime (CHORA-INV-02).
set -eu
for file in "$@"; do
    ldd "$file" | awk '{print $1}' | while read -r lib; do
        case "${lib##*/}" in
        statically) ;; # "statically linked": the linker dropped what is not used
        linux-vdso.so.*|ld-linux*|ld-musl*|libc.so.*|libm.so.*|libstdc++.so.*|libgcc_s.so.*|libc.musl*) ;;
        *) echo "$file needs $lib"; exit 1 ;;
        esac
    done
    echo "${file##*/}: only the C and C++ runtime"
done
