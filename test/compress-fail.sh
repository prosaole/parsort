#!/bin/sh
# Failing "compressor" for tests: fails when decompressing (PROG -d).
[ "$1" = -d ] && exit 1
exec cat
