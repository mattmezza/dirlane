#!/bin/sh
set -eu

fail() {
    printf 'dirlane installer: %s\n' "$*" >&2
    exit 1
}
download() {
    curl --fail --silent --show-error --location --proto '=https' --proto-redir '=https' --retry 2 "$@"
}

[ "$#" -le 1 ] || fail 'Usage: sh install.sh [vX.Y.Z]'
case "$(uname -s)/$(uname -m)" in
    Linux/x86_64) arch=x86_64 ;;
    Linux/aarch64|Linux/arm64) arch=aarch64 ;;
    *) fail 'Supported platforms are Linux x86_64 and AArch64.' ;;
esac
releases=https://github.com/mattmezza/dirlane/releases
tag=${1:-}
if [ -z "$tag" ]; then
    url=$(download --output /dev/null --write-out '%{url_effective}' "$releases/latest") ||
        fail 'Could not find the latest release.'
    tag=${url#"$releases/tag/"}
fi
[ -n "$tag" ] && [ "$(printf '%s\n' "$tag" | LC_ALL=C grep -Ex 'v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)')" = "$tag" ] ||
    fail 'Expected a release tag such as v0.1.0.'

bin=${DIRLANE_INSTALL_DIR:-"$HOME/.local/bin"}
data=${XDG_DATA_HOME:-"$HOME/.local/share"}
case $bin in /*) ;; *) fail 'DIRLANE_INSTALL_DIR must be an absolute path.' ;; esac
case $data in /*) ;; *) fail 'XDG_DATA_HOME must be an absolute path.' ;; esac
mkdir -p "$bin" "$data"
[ ! -d "$bin/dirlane" ] || fail "$bin/dirlane is a directory."
tmp=$(mktemp -d "$bin/.dirlane.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

asset=dirlane-linux-$arch
base=$releases/download/$tag
download --output "$tmp/$asset-install.tar.gz" "$base/$asset-install.tar.gz"
download --output "$tmp/$asset.sha256" "$base/$asset.sha256"
expected=$(awk -v file="$asset-install.tar.gz" '$2 == file { print $1 }' "$tmp/$asset.sha256")
actual=$(sha256sum "$tmp/$asset-install.tar.gz" | cut -d ' ' -f 1)
[ "$expected" = "$actual" ] || fail 'Checksum verification failed.'
mkdir "$tmp/bundle"
tar -xzf "$tmp/$asset-install.tar.gz" --no-same-owner -C "$tmp/bundle"
[ "$("$tmp/bundle/dirlane" --version)" = "dirlane ${tag#v}" ] ||
    fail "The downloaded executable failed its $tag version check."

folder_handler=
if command -v xdg-mime >/dev/null 2>&1; then
    folder_handler=$(xdg-mime query default inode/directory 2>/dev/null || :)
fi
DIRLANE_DATADIR="$data" DIRLANE_EXEC="$bin/dirlane" sh "$tmp/bundle/tools/install-data.sh" "$tmp/bundle"
mv -fT "$tmp/bundle/dirlane" "$bin/dirlane"
if [ -n "$folder_handler" ] && command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$data/applications"
    # A user-level cache can take precedence over an implicit system-level default.
    current_handler=$(xdg-mime query default inode/directory 2>/dev/null || :)
    if [ "$current_handler" = io.github.mattmezza.dirlane.desktop ] && [ "$folder_handler" != "$current_handler" ]; then
        xdg-mime default "$folder_handler" inode/directory
    fi
fi
printf 'Installed Dirlane %s in %s\n' "$tag" "$bin"
