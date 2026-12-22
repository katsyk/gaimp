#!/bin/bash
# Merge GNOME/gimp master into GAIMP through a pull request.
# Run by .github/workflows/upstream-sync.yml; needs a full-history checkout
# of GAIMP, `gh` authenticated through GH_TOKEN, and GITHUB_REPOSITORY.
#
# - Upstream already in master: do nothing.
# - Upstream already in the sync branch: make sure its PR is open.
# - Clean merge: push it to $SYNC_BRANCH and open (or update) a PR to master.
# - Conflicts: push upstream's master unchanged to $CONFLICT_BRANCH and open
#   (or update) a PR explaining the conflicts, for a human to resolve. The
#   job fails once per new upstream commit, not on every run. Upstream
#   commits almost daily, so an unresolved conflict fails nearly every day.
# Nothing is ever force-pushed. Set DRY_RUN=1 to stop before pushing.
#
# PRs opened and branches pushed with GITHUB_TOKEN do not trigger other
# workflows, so the script starts build.yml on $SYNC_BRANCH itself whenever
# it opens a sync PR, pushes to it, or finds its head not built yet.
#
# If upstream ever adds or changes files under .github/workflows, pushes
# made with GITHUB_TOKEN are rejected (it has no `workflows` permission).
# A human with that permission then has to push the merge to $SYNC_BRANCH.

set -euo pipefail

UPSTREAM_URL="${UPSTREAM_URL:-https://gitlab.gnome.org/GNOME/gimp.git}"
UPSTREAM_BRANCH="${UPSTREAM_BRANCH:-master}"
BASE_BRANCH="${BASE_BRANCH:-master}"
SYNC_BRANCH="${SYNC_BRANCH:-upstream-sync}"
CONFLICT_BRANCH="${CONFLICT_BRANCH:-upstream-sync-conflict}"
DRY_RUN="${DRY_RUN:-0}"
REPO="${GITHUB_REPOSITORY:?GITHUB_REPOSITORY must be set (owner/name)}"

SETTING_HINT="If this is a permissions error, enable \"Allow GitHub Actions to create and approve pull requests\" in Settings > Actions > General of ${REPO}, then re-run this workflow."

# A dedicated remote, always pointed at $UPSTREAM_URL, so an existing
# `upstream` remote in the clone cannot redirect the fetch.
UPSTREAM_REMOTE=gnome-upstream
if git remote get-url "$UPSTREAM_REMOTE" >/dev/null 2>&1; then
  git remote set-url "$UPSTREAM_REMOTE" "$UPSTREAM_URL"
else
  git remote add "$UPSTREAM_REMOTE" "$UPSTREAM_URL"
fi
git fetch --no-tags "$UPSTREAM_REMOTE" "$UPSTREAM_BRANCH"
git fetch --no-tags origin "$BASE_BRANCH"
git fetch --no-tags origin "$SYNC_BRANCH" 2>/dev/null || true
git fetch --no-tags origin "$CONFLICT_BRANCH" 2>/dev/null || true

upstream_sha="$(git rev-parse "$UPSTREAM_REMOTE/$UPSTREAM_BRANCH")"
short="$(git rev-parse --short=10 "$upstream_sha")"
base_ref="origin/$BASE_BRANCH"
sync_ref="origin/$SYNC_BRANCH"
conflict_ref="origin/$CONFLICT_BRANCH"

has_ref () { git rev-parse --verify -q "$1" >/dev/null; }

# Open PR from a branch of this repository (PRs from forks are ignored).
# A failing gh call fails the caller's assignment, and so the script.
pr_for_head ()
{
  gh pr list --repo "$REPO" --head "$1" --base "$BASE_BRANCH" \
    --state open --json number,isCrossRepository \
    --jq '[.[] | select(.isCrossRepository == false)][0].number // empty'
}

create_pr ()  # head title body [extra gh pr create flags...]
{
  local head="$1" title="$2" pr_body="$3" out
  shift 3
  if ! out="$(gh pr create --repo "$REPO" --base "$BASE_BRANCH" --head "$head" \
                --title "$title" --body "$pr_body" "$@" 2>&1)"; then
    echo "$out" >&2
    echo "::error::Could not open a pull request from $head to $BASE_BRANCH: ${out//$'\n'/ }. $SETTING_HINT"
    exit 1
  fi
  echo "$out"
}

# Start build.yml on the sync branch: GITHUB_TOKEN pushes and PRs do not
# trigger it.
start_build ()
{
  gh workflow run build.yml --repo "$REPO" --ref "$SYNC_BRANCH" ||
    echo "::warning::Could not start build.yml for $SYNC_BRANCH; start it from the Actions tab."
}

# True if build.yml already ran (or is running) on commit $1 of the sync
# branch. Unknown counts as not built.
head_was_built ()
{
  local shas
  shas="$(gh run list --repo "$REPO" --workflow build.yml --branch "$SYNC_BRANCH" \
            --limit 100 --json headSha --jq '.[].headSha')" || return 1
  grep -qxF "$1" <<<"$shas"
}

close_conflict_pr ()
{
  local pr
  pr="$(pr_for_head "$CONFLICT_BRANCH")"
  if [ -n "$pr" ]; then
    gh pr close "$pr" --repo "$REPO" \
      --comment "Superseded: \`$SYNC_BRANCH\` now contains upstream $short." ||
      echo "::warning::Could not close conflict PR #$pr"
  fi
}

# Commits from upstream that master does not have yet.
count="$(git rev-list --count "$base_ref..$upstream_sha")"

sync_body="Automated merge of GNOME/gimp \`$UPSTREAM_BRANCH\` into GAIMP \`$BASE_BRANCH\`.

Merge this PR with **Create a merge commit** (never squash or rebase), so upstream history stays an ancestor of \`$BASE_BRANCH\`; otherwise every later sync conflicts."
sync_title="Upstream sync: GNOME/gimp $UPSTREAM_BRANCH"

if [ "$count" -eq 0 ]; then
  echo "GAIMP $BASE_BRANCH already contains upstream $short; nothing to do."
  exit 0
fi

# Reuse an unmerged sync branch (it may hold a human's conflict fixes);
# otherwise start fresh from master.
start="$base_ref"
if has_ref "$sync_ref" && ! git merge-base --is-ancestor "$sync_ref" "$base_ref"; then
  start="$sync_ref"
fi

if git merge-base --is-ancestor "$upstream_sha" "$start"; then
  # Already merged and pushed earlier. Make sure the PR exists: an earlier
  # run may have failed to open it, or it may have been closed.
  echo "$SYNC_BRANCH already contains upstream $short ($count commits not yet in $BASE_BRANCH)."
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY_RUN=1: not touching PRs."
    exit 0
  fi
  pr="$(pr_for_head "$SYNC_BRANCH")"
  if [ -z "$pr" ]; then
    echo "No open PR for $SYNC_BRANCH; opening one."
    create_pr "$SYNC_BRANCH" "$sync_title" "$sync_body"
    start_build
  elif ! head_was_built "$(git rev-parse "$sync_ref")"; then
    echo "PR #$pr: head of $SYNC_BRANCH has not been built; starting build.yml."
    start_build
  fi
  close_conflict_pr
  exit 0
fi

git checkout -q -B "$SYNC_BRANCH" "$start"

msg="Merge GNOME/gimp $UPSTREAM_BRANCH ($short) into GAIMP

Automated upstream sync from $UPSTREAM_URL ($UPSTREAM_BRANCH).
$count upstream commit(s) not yet in $BASE_BRANCH."

if git merge --no-ff --no-edit -m "$msg" "$upstream_sha"; then
  echo "Merged upstream $short cleanly."
  if [ "$DRY_RUN" = 1 ]; then
    echo "DRY_RUN=1: not pushing."
    exit 0
  fi
  git push origin "HEAD:refs/heads/$SYNC_BRANCH"

  pr="$(pr_for_head "$SYNC_BRANCH")"
  if [ -n "$pr" ]; then
    gh pr comment "$pr" --repo "$REPO" \
      --body "Updated to upstream $short ($count upstream commits not yet in \`$BASE_BRANCH\`)."
  else
    create_pr "$SYNC_BRANCH" "$sync_title" "$sync_body"
  fi
  # Dispatch the build first: a failure while closing the conflict PR (the
  # lookup aborts the script under set -e) must not skip the CI run.
  start_build
  close_conflict_pr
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

conflict_pr="$(pr_for_head "$CONFLICT_BRANCH")"

# Same upstream commit as last time and already reported: stay quiet.
if has_ref "$conflict_ref" && [ "$(git rev-parse "$conflict_ref")" = "$upstream_sha" ] &&
   [ -n "$conflict_pr" ]; then
  echo "Conflicts with upstream $short are already reported in PR #$conflict_pr."
  exit 0
fi

# Publish upstream's master as-is so a human can merge it locally. This is
# a fast-forward as long as upstream does not rewrite its history; if it
# did, the push fails and the job reports it instead of forcing.
git push origin "$upstream_sha:refs/heads/$CONFLICT_BRANCH"

start_branch="${start#origin/}"
sync_pr="$(pr_for_head "$SYNC_BRANCH")"
if [ -n "$sync_pr" ]; then
  finish="Pushing updates the existing sync PR #$sync_pr. Close this PR afterwards (the next scheduled run closes it automatically)."
else
  finish="Then open a PR from \`$SYNC_BRANCH\` to \`$BASE_BRANCH\` (or let the next scheduled run open it) and merge it with a merge commit. This PR is closed automatically once \`$SYNC_BRANCH\` contains upstream."
fi

body="Merging GNOME/gimp \`$UPSTREAM_BRANCH\` at $short into \`$start_branch\` has conflicts, so the automated sync stopped. Nothing was forced.

Conflicting files:

\`\`\`
$conflicts
\`\`\`

To resolve:

\`\`\`sh
git fetch origin $start_branch $CONFLICT_BRANCH
git checkout -B $SYNC_BRANCH origin/$start_branch
git merge origin/$CONFLICT_BRANCH   # resolve, then commit
git push origin $SYNC_BRANCH
\`\`\`

$finish"

if [ -n "$conflict_pr" ]; then
  gh pr comment "$conflict_pr" --repo "$REPO" --body "$body"
else
  # Draft and titled "DO NOT MERGE": its head is raw upstream, so merging it
  # as is would be wrong. The PR is found by head branch, never by title.
  create_pr "$CONFLICT_BRANCH" \
    "DO NOT MERGE: Upstream sync needs a human: conflicts with GNOME/gimp $UPSTREAM_BRANCH" \
    "$body" --draft
fi
# Fail once per new upstream commit so the conflict is noticed.
exit 1
