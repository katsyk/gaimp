# Contributing to GAIMP

GAIMP is a fork of GIMP that welcomes AI-assisted contributions alongside
contributions written entirely by hand. Both go through the same review.

Before you start, read [AGENTS.md](AGENTS.md). It covers the build, tests,
code style, how PDB procedures are added, and the commit format, and it is
the file AI agents are expected to follow.

## AI-assisted contributions

- AI assistance of any kind is welcome: code, tests, documentation,
  translations, reviews.
- Disclose it. Add a trailer to each commit that had AI help, for example:

  ```
  Co-Authored-By: <agent or model name> <email>
  ```

  or

  ```
  AI-Assisted: <tool or model>
  ```

- A human reviewer is responsible for every merged change. Whoever opens a
  pull request should understand it and be able to answer questions about
  it, whether or not an AI wrote parts of it.
- Run the build and tests (`meson test`) before asking for review, and say
  in the pull request what you verified.

## Licensing

By contributing you agree that your contribution is licensed under the
license of the files it touches:

- the application (`app/`, plug-ins and most other code): GNU GPL version 3
  or later (`COPYING`);
- the `libgimp*` libraries: GNU LGPL version 3 or later
  (`libgimp/COPYING`).

Keep the existing license headers and add the matching header to new files.

## Upstream

GAIMP regularly merges GIMP's `master` branch from GNOME's GitLab through
automated sync pull requests. Contributions flow one way: nothing from GAIMP
is sent upstream. Please do not open merge requests, issues or patches on
GNOME's GitLab on GAIMP's behalf, and do not file GAIMP bugs with the GIMP
project.

## Pull requests

- Open pull requests against `master` of `katsyk/gaimp` on GitHub. The
  repository is a GitHub fork of `GNOME/gimp`, so tools default to the
  parent: use `gh pr create --repo katsyk/gaimp` (or run
  `gh repo set-default katsyk/gaimp` once per clone), and on GitHub's
  compare page check that the base repository is `katsyk/gaimp`.
- Do not use GitHub's "Sync fork" button. Upstream changes arrive only
  through the automated sync pull requests, which must be merged with a
  merge commit (never squash or rebase). If one is squashed by mistake,
  merge the sync pull request that the next sync run reopens, using a merge
  commit (see `AGENTS.md`). Other pull requests are normally squashed or
  rebased.
- Keep each pull request focused on one change.
- Prefer new files over large edits to upstream files; it keeps upstream
  syncs easy.
- User-visible text says GAIMP, but internal identifiers and the plug-in
  API keep GIMP's names (`gimp_*`, `Gimp*`, libgimp, Script-Fu `gimp-*`).
  Do not rename them; see `AGENTS.md`. Credits, license headers and release
  history keep naming GIMP.
- CI (`.github/workflows/build.yml`) builds GAIMP and runs `meson test`; it
  must pass before merging.

Be kind and constructive in reviews and discussions.
