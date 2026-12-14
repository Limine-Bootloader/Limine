#! /bin/sh

srcdir="$(dirname "$0")"
test -z "$srcdir" && srcdir=.

cd "$srcdir"

if test -f version; then
    printf '%s' "$(cat version)"
    exit 0
fi

if ! test -e .git || ! git log -n1 --pretty='%h' >/dev/null 2>&1; then
    printf 'UNVERSIONED'
    exit 0
fi

commit="$(git -c log.showSignature=false log -n1 --pretty='%h')"
version="$(git describe --exact-match --tags "$commit" 2>/dev/null)" || version="g$commit"

printf '%s' "${version#v}"
