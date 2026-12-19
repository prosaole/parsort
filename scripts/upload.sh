#!/bin/bash
# Upload the newest parsort-debug-*.tar.gz to the branch 'debug-uploads' on origin.
# Does not touch your working tree, index or current branch.
set -eu
cd "$(git rev-parse --show-toplevel)"
F=$(ls -t parsort-debug-*.tar.gz 2>/dev/null | head -1)
[ -n "$F" ] || { echo "No parsort-debug-*.tar.gz found; run 'make debug-info' first" >&2; exit 1; }
BR=debug-uploads
PARENT=""
if git fetch -q origin "$BR" 2>/dev/null; then PARENT=$(git rev-parse FETCH_HEAD); fi
BLOB=$(git hash-object -w "$F")
# Keep earlier uploads: start from parent tree, add this file.
TMPIDX=$(mktemp); trap 'rm -f "$TMPIDX"' EXIT
export GIT_INDEX_FILE=$TMPIDX
if [ -n "$PARENT" ]; then git read-tree "$PARENT"; else git read-tree --empty; fi
git update-index --add --cacheinfo 100644,"$BLOB","$(basename "$F")"
# also the newest test-failure tarball, if any
FT=${FAILDIR:-${TMPDIR:-/tmp}/parsort-fail}.tar.gz
if [ -f "$FT" ]; then
    FB=$(git hash-object -w "$FT")
    FN="$(basename "${F%.tar.gz}")-test-failures.tar.gz"
    git update-index --add --cacheinfo 100644,"$FB","$FN"
    echo "including $FT as $FN"
fi
TREE=$(git write-tree)
unset GIT_INDEX_FILE
C=$(git commit-tree "$TREE" ${PARENT:+-p "$PARENT"} -m "debug upload: $(basename "$F")")
git push -q origin "$C:refs/heads/$BR"
echo "Uploaded $F to branch '$BR' ($C)."
echo "Tell Claude: uploaded $(basename "$F")"
