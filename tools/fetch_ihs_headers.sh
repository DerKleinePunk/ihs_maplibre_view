#!/bin/sh
# Fetches the public headers of ivi-homescreen (shared/include) at a pinned
# commit, for the analysis in CI (tools/analyze.sh, IHS_SOURCE_DIR).
#
#   tools/fetch_ihs_headers.sh <dir>
#
# IHS_REPO and IHS_COMMIT choose the repository and commit (see ci.yml).
set -eu

dir=${1:?usage: $0 <dir>}
repo=${IHS_REPO:-https://github.com/toyota-connected/ivi-homescreen.git}
commit=${IHS_COMMIT:?IHS_COMMIT is not set}

git init -q "$dir"
git -C "$dir" remote add origin "$repo"
git -C "$dir" sparse-checkout set shared/include
git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$commit" ||
  git -C "$dir" fetch -q --filter=blob:none origin
git -C "$dir" checkout -q "$commit"
test -f "$dir/shared/include/ihs/platform_view.h"
echo "ivi-homescreen $(git -C "$dir" rev-parse --short HEAD): $dir/shared/include"
