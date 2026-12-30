#!/bin/sh
# manifest.sh <package.deb> <distro> <arch>: the small file, published next to
# the package, that tells a running FlexWeb which build is the newest.
set -e
printf '{"build": %s, "file": "%s", "size": %s, "sha256": "%s"}\n' "${FLEXWEB_BUILD:?}" "$(basename "$1")" \
    "$(stat -c %s "$1")" "$(sha256sum "$1" | cut -d' ' -f1)" > "flexweb-latest-$2_$3.json"
