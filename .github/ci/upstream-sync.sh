#!/bin/bash
# Merge GNOME/gimp master into GAIMP through a pull request.
# Run by .github/workflows/upstream-sync.yml; needs a full-history checkout
# of GAIMP, `gh` authenticated through GH_TOKEN, and GITHUB_REPOSITORY.
#
# - No upstream changes: do nothing.
# - Clean merge: push it to $SYNC_BRANCH and open (or update) a PR to master.
# - Conflicts: push upstream's master unchanged to $CONFLICT_BRANCH and open
#   (or update) a PR explaining which files conflict, for a human to resolve.
# Nothing is ever force-pushed. Set DRY_RUN=1 to stop before pushing.

set -euo pipefail

UPSTREAM_URL="${UPSTREAM_URL:-https://gitlab.gnome.org/GNOME/gimp.git}"
UPSTREAM_BRANCH="${UPSTREAM_BRANCH:-master}"
BASE_BRANCH="${BASE_BRANCH:-master}"
SYNC_BRANCH="${SYNC_BRANCH:-upstream-sync}"
CONFLICT_BRANCH="${CONFLICT_BRANCH:-upstream-sync-conflict}"
DRY_RUN="${DRY_RUN:-0}"

git remote get-url upstream >/dev/null 2>&1 || git remote add upstream "$UPSTREAM_URL"
git fetch --no-tags upstream "$UPSTREAM_BRANCH"
git fetch --no-tags origin "$BASE_BRANCH"
git fetch --no-tags origin "$SYNC_BRANCH" 2>/dev/null || true

upstream_sha="$(git rev-parse "upstream/$UPSTREAM_BRANCH")"
short="$(git rev-parse --short=10 "$upstream_sha")"
base_ref="origin/$BASE_BRANCH"

if git merge-base --is-ancestor "$upstream_sha" "$base_ref"; then
  echo "GAIMP $BASE_BRANCH already contains upstream $short; nothing to do."
  exit 0
fi

# Reuse an unmerged sync branch (it may hold a human's conflict fixes);
# otherwise start fresh from master.
start="$base_ref"
if git rev-parse --verify -q "origin/$SYNC_BRANCH" >/dev/null &&
   ! git merge-base --is-ancestor "origin/$SYNC_BRANCH" "$base_ref"; then
  start="origin/$SYNC_BRANCH"
fi
if git merge-base --is-ancestor "$upstream_sha" "$start"; then
  echo "$SYNC_BRANCH already contains upstream $short; nothing to do."
  exit 0
fi

git checkout -q -B "$SYNC_BRANCH" "$start"

count="$(git rev-list --count "$start..$upstream_sha")"
msg="Merge GNOME/gimp $UPSTREAM_BRANCH ($short) into GAIMP

Automated upstream sync: $count new upstream commit(s) from
$UPSTREAM_URL ($UPSTREAM_BRANCH)."

pr_for_head ()
{
  gh pr list --repo "$GITHUB_REPOSITORY" --head "$1" --base "$BASE_BRANCH" \
    --state open --json number --jq '.[0].number // empty'
}

if git merge --no-ff --no-edit -m "$msg" "$upstream_sha"; then
  echo "Merged upstream $short cleanly."
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY_RUN=1: not pushing."
    exit 0
  fi
  git push origin "HEAD:refs/heads/$SYNC_BRANCH"

  body="Automated merge of GNOME/gimp \`$UPSTREAM_BRANCH\` at $short into GAIMP \`$BASE_BRANCH\` ($count new upstream commits).

The merge was clean. Review the CI result before merging this PR with a merge commit (not squash or rebase), so upstream history is kept."
  pr="$(pr_for_head "$SYNC_BRANCH")"
  if [ -n "$pr" ]; then
    gh pr comment "$pr" --repo "$GITHUB_REPOSITORY" \
      --body "Updated to upstream $short ($count upstream commits not yet in \`$BASE_BRANCH\`)."
  else
    gh pr create --repo "$GITHUB_REPOSITORY" --base "$BASE_BRANCH" \
      --head "$SYNC_BRANCH" --title "Upstream sync: GNOME/gimp $UPSTREAM_BRANCH" \
      --body "$body"
  fi

  # Pushes made with GITHUB_TOKEN do not trigger other workflows, so start
  # the build for the sync branch explicitly.
  gh workflow run build.yml --repo "$GITHUB_REPOSITORY" --ref "$SYNC_BRANCH" ||
    echo "::warning::Could not start build.yml for $SYNC_BRANCH"
  exit 0
fi

conflicts="$(git diff --name-only --diff-filter=U)"
git merge --abort
echo "::warning::Merging upstream $short conflicts in:"
echo "$conflicts"

if [ "$DRY_RUN" = 1 ]; then
  echo "DRY_RUN=1: not pushing."
  exit 0
fi

# Publish upstream's master as-is so a human can merge it locally. This is
# a fast-forward as long as upstream does not rewrite its history; if it
# did, the push fails and the job reports it instead of forcing.
git push origin "$upstream_sha:refs/heads/$CONFLICT_BRANCH"

body="Merging GNOME/gimp \`$UPSTREAM_BRANCH\` at $short into GAIMP \`$BASE_BRANCH\` has conflicts, so the automated sync stopped. Nothing was forced.

Conflicting files:

\`\`\`
$conflicts
\`\`\`

To resolve, a human should:

\`\`\`sh
git fetch origin $BASE_BRANCH $CONFLICT_BRANCH
git checkout -B $SYNC_BRANCH origin/$BASE_BRANCH
git merge origin/$CONFLICT_BRANCH   # resolve, then commit
git push origin $SYNC_BRANCH
\`\`\`

then open a PR from \`$SYNC_BRANCH\` (the next scheduled run continues from that branch) and close this one."

pr="$(pr_for_head "$CONFLICT_BRANCH")"
if [ -n "$pr" ]; then
  gh pr comment "$pr" --repo "$GITHUB_REPOSITORY" --body "$body"
else
  gh pr create --repo "$GITHUB_REPOSITORY" --base "$BASE_BRANCH" \
    --head "$CONFLICT_BRANCH" \
    --title "Upstream sync needs a human: conflicts with GNOME/gimp $UPSTREAM_BRANCH" \
    --body "$body"
fi
exit 1
