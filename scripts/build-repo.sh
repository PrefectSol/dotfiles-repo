#!/bin/bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
source "$repo/install/lib.sh"
out=${DISTRO_REPO:-$repo/out/repo}
db=$out/$REPO_NAME.db.tar.gz
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
mkdir -p "$out"

for arg in "$@"; do
	[[ -f $repo/pkgs/$arg/PKGBUILD ]] || die "unknown package: $arg"
done

pkgs=()
for d in "$repo"/pkgs/*/; do
	p=$(basename "$d")
	[[ -f $d/PKGBUILD ]] || continue
	(($#)) && [[ " $* " != *" $p "* ]] && continue
	k=0
	grep -q '^arch=(any)' "$d/PKGBUILD" && k=1
	[[ $p == distro-desktop ]] && k=2
	pkgs+=("$k $p")
done
((${#pkgs[@]})) || die "no packages found"

pconf=$build/pacman.conf
printf '[options]\nArchitecture = auto\n[%s]\nSigLevel = Optional TrustAll\nServer = file://%s\n' "$REPO_NAME" "$out" >"$pconf"
sync_local=0
grep -qxF "Server = file://$out" /etc/pacman.conf 2>/dev/null && sync_local=1

mapfile -t ordered < <(printf '%s\n' "${pkgs[@]}" | sort | cut -d' ' -f2)
for p in "${ordered[@]}"; do
	echo "==> $p"
	(cd "$repo/pkgs/$p" && BUILDDIR=$build PKGDEST=$out SRCDEST=$build makepkg -fcs --noconfirm --needed)
	mapfile -t files < <(cd "$repo/pkgs/$p" && PKGDEST=$out makepkg --packagelist)
	repo-add -q -n -R "$db" "${files[@]}"
	if ((sync_local)); then
		sudo pacman --config "$pconf" -Sy >/dev/null
	fi
done
