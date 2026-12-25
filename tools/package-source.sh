#!/bin/bash
set -euo pipefail
tag=${1:?Supply a release tag}
[[ "$tag" =~ ^v[0-9][a-zA-Z0-9.-]*$ ]]
archive=collab-for-git.tar.gz
mkdir -p dist
git archive --prefix=collab-for-git/ HEAD | gzip -n > "dist/$archive"
url="https://github.com/he1d1/collab/releases/download/$tag/$archive"
sha=$(shasum -a 256 "dist/$archive" | cut -d' ' -f1)
sed -e "s|@ARCHIVE_URL@|$url|" -e "s/@SHA256@/$sha/" tools/install-source.sh > dist/install.sh
(cd dist && shasum -a 256 "$archive" install.sh > SHA256SUMS.source)
