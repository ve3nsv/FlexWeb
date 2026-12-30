#!/bin/sh
# add-to-deb.sh <package root> <release tag> <distro> <arch>
# Puts the browser upgrade into the Ubuntu package (.github/workflows/build.yml):
# the helper, its units, and where this build's successors are published.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$1; TAG=$2; NAME="$3_$4"
install -D -m 755 "$HERE/flexweb-upgrade" "$ROOT/usr/lib/flexweb/flexweb-upgrade"
install -D -m 644 "$HERE/flexweb-upgrade.path" "$ROOT/usr/lib/systemd/system/flexweb-upgrade.path"
install -D -m 644 "$HERE/flexweb-upgrade.service" "$ROOT/usr/lib/systemd/system/flexweb-upgrade.service"
mkdir -p "$ROOT/usr/share/flexweb" "$ROOT/DEBIAN"
printf '{"build": %s, "ready": 1, "base": "https://github.com/%s/releases/download/%s/", "manifest": "flexweb-latest-%s.json"}\n' \
    "${FLEXWEB_BUILD:?}" "${GITHUB_REPOSITORY:?}" "$TAG" "$NAME" > "$ROOT/usr/share/flexweb/build.json"
chmod 644 "$ROOT/usr/share/flexweb/build.json"
printf '#!/bin/sh\nset -e\nldconfig || true\n/usr/lib/flexweb/flexweb-upgrade --setup || true\n' > "$ROOT/DEBIAN/postinst"
printf '#!/bin/sh\nset -e\nif [ "$1" = remove ]; then systemctl disable -q --now flexweb-upgrade.path || true; fi\n' > "$ROOT/DEBIAN/prerm"
chmod 755 "$ROOT/DEBIAN/postinst" "$ROOT/DEBIAN/prerm"
