# Shared by tools/*.sh and install.sh: pinned versions, release files, downloads.
PROFILE=${PROFILE:-macos-27.3-26C5035r} BUILD=${PROFILE##*-}   # see versions.txt
REPO=wf1nder/drakenfruit
RELEASE=${RELEASE:-$(cat "$ROOT/RELEASE")}
UNIXNU_COMMIT=$(sed -n 's/^ARG UNIXNU_COMMIT=//p' "$ROOT/docker/Dockerfile") ATH12K_COMMIT=aa9a1b0 QCABT_COMMIT=2e10ce0

fetch() { curl -fL --retry 4 --retry-all-errors --connect-timeout 20 -o "$2.part" "$1" && mv "$2.part" "$2"; }

# asset NAME FILE: a file of our release, checked against release.sha256. ASSETS=directory takes it from there instead.
asset() {
  local sum; sum=$(awk -v n="$1" '$2 == n { print $1 }' "$ROOT/release.sha256")
  [ -n "$sum" ] || { echo "$1 is not in release.sha256" >&2; return 1; }
  if [ -n "${ASSETS:-}" ]; then cp "$ASSETS/$1" "$2"; else fetch "https://github.com/$REPO/releases/download/$RELEASE/$1" "$2" || return 1; fi
  echo "$sum  $2" | sha256sum -c --quiet || { rm -f "$2"; return 1; }
}

# download SHA256 FILE URL: from its own site; a copy that is already there (from our source archive) is kept.
download() {
  if [ -f "$2" ] && echo "$1  $2" | sha256sum -c --status; then return; fi
  fetch "$3" "$2" && echo "$1  $2" | sha256sum -c --quiet || { rm -f "$2"; echo "cannot get $3" >&2; return 1; }
}

# checkout NAME COMMIT: a clone of github.com/UniXNU/NAME in $WORK.
checkout() {
  [ -d "$WORK/$1" ] || { git clone -q "https://github.com/UniXNU/$1" "$WORK/$1"; git -C "$WORK/$1" checkout -q "$2"; }
}
