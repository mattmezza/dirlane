#!/bin/sh
set -eu
root=$1
data=${DIRLANE_DATADIR:?}
command=${DIRLANE_EXEC:?}
case $command in
    *[!A-Za-z0-9_./-]*) printf '%s\n' 'Dirlane install paths must contain only letters, numbers, dots, slashes, hyphens or underscores.' >&2; exit 1 ;;
esac

template() {
    source=$1
    destination=$2
    dir=$(dirname "$destination")
    mkdir -p "$dir"
    stage=$(mktemp "$dir/.dirlane.XXXXXX")
    sed "s#@EXEC@#$command#g" "$source" > "$stage"
    chmod 644 "$stage"
    mv -f "$stage" "$destination"
}

template "$root/data/io.github.mattmezza.dirlane.desktop.in" "$data/applications/io.github.mattmezza.dirlane.desktop"
template "$root/data/org.freedesktop.impl.portal.desktop.dirlane.service.in" "$data/dbus-1/services/org.freedesktop.impl.portal.desktop.dirlane.service"
template "$root/data/org.freedesktop.FileManager1.service.in" "$data/dirlane/org.freedesktop.FileManager1.service"
install -Dm644 "$root/data/dirlane.portal" "$data/xdg-desktop-portal/portals/dirlane.portal"
install -Dm644 "$root/assets/dirlane.svg" "$data/icons/hicolor/scalable/apps/io.github.mattmezza.dirlane.svg"
for asset in Geist-Regular.ttf GeistMono-Regular.ttf OFL.txt HEROICONS-LICENSE; do
    install -Dm644 "$root/assets/$asset" "$data/dirlane/$asset"
done
install -Dm644 "$root/config.ini" "$data/dirlane/config.ini"
install -Dm644 "$root/LICENSE" "$data/dirlane/LICENSE"
