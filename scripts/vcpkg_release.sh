#!/usr/bin/env bash
# bump the vcpkg port + registry versions to a released tag, no vcpkg binary needed.
# then pushes to master.
# usage: scripts/vcpkg_release.sh <version> [--dry-run]
# --dry-run commits locally and stops before any push or PR.
set -euo pipefail

ver="${1:?usage: $0 <version> [--dry-run]}"
dry="${2:-}"
cd "$(git rev-parse --show-toplevel)"

[ -z "$(git status --porcelain -- ports versions)" ] || { echo "ports/versions dirty" >&2; exit 1; }

git fetch --tags origin
git rev-parse -q --verify "refs/tags/$ver" >/dev/null || { echo "tag $ver not found" >&2; exit 1; }

# hash of the same tarball vcpkg_from_github downloads
sha=$(curl -fsSL "https://github.com/kevinkreiser/prime_server/archive/$ver.tar.gz" | sha512sum | cut -d' ' -f1)

# logging submodule pin at that tag
logging=$(git ls-tree "$ver" src/logging | awk '{print $3}')

port=ports/prime-server
sed -i -E "s/(\"version-semver\": )\"[^\"]*\"/\1\"$ver\"/" $port/vcpkg.json
sed -i -E "s/^(    SHA512 ).*/\1$sha/" $port/portfile.cmake
sed -i -E "/^vcpkg_from_git\(/,/^\)/ s/^(    REF ).*/\1$logging/" $port/portfile.cmake
sed -i -E "s/(\"baseline\": )\"[^\"]*\"/\1\"$ver\"/" versions/baseline.json

# git-tree must be computed from a commit that contains the port edits
git add $port versions/baseline.json
git commit -q -m "vcpkg port prime-server $ver"
tree=$(git rev-parse HEAD:$port)

# prepend new entry to the version db
f=versions/p-/prime-server.json
tmp=$(mktemp)
awk -v t="$tree" -v v="$ver" '
  {print}
  /"versions": \[/ {
    print "    {"
    print "      \"git-tree\": \"" t "\","
    print "      \"version-semver\": \"" v "\","
    print "      \"port-version\": 0"
    print "    },"
  }' $f > "$tmp" && mv "$tmp" $f

git add $f
git commit -q --amend --no-edit
echo "committed $(git rev-parse --short HEAD), port tree $tree"
new=$(git rev-parse HEAD)
echo "registry commit $new"
[ "$dry" = "--dry-run" ] && exit 0

git push origin HEAD:master

echo "downstream projects should use baseline sha: $new"
