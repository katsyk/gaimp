# AGENTS.md

Instructions for AI coding agents (and humans) working on the GAIMP source
tree. This is the single source of agent instructions; `CLAUDE.md` and
`GEMINI.md` only point here.

## What GAIMP is

GAIMP is a fork of GIMP (GNU Image Manipulation Program), tracking the GIMP
3.3 development branch (`version: '3.3.1'` in `meson.build`). It is written in
C (plus Python 3 and Script-Fu plug-ins), built with Meson, and uses GTK 3,
GEGL and babl. GAIMP welcomes AI-assisted contributions; see
`CONTRIBUTING.md`.

User-visible names are GAIMP's: binaries `gaimp-3.3` and `gaimp-console-3.3`,
app ID `io.github.katsyk.GAIMP`, config dir `~/.config/GAIMP/3.3` (on first
run GAIMP imports settings from an earlier GAIMP version or an installed
GIMP, see `app/core/gimp-user-install.c`). Internal identifiers and the
plug-in API keep GIMP's names (`gimp_*`, `Gimp*`, `GIMP_*`, libgimp, the
Python `Gimp` module, Script-Fu `gimp-*` procedures). Do not rename them:
plug-ins and scripts written for GIMP must keep working, and every renamed
identifier makes upstream syncs conflict.

## Upstream rule

- We regularly merge GNOME/gimp `master` into GAIMP through sync pull requests
  (`.github/workflows/upstream-sync.yml`, branch `upstream-sync`).
- Sync PRs MUST be merged with "Create a merge commit", never squash or
  rebase. Otherwise upstream's history is not an ancestor of `master` and
  every later sync conflicts. If a sync PR was squashed or rebased by
  mistake, the next sync run reopens a sync PR from the same `upstream-sync`
  branch; merge that PR with a merge commit and history is repaired (as long as the
  `upstream-sync` branch was not deleted; otherwise the next run starts fresh
  from master).
  Deleting the `upstream-sync` branch resets the flow: the next run starts
  a fresh sync branch from `master`.
- To pause syncing, disable the "Upstream sync" workflow (Actions tab, or
  `gh workflow disable upstream-sync.yml --repo katsyk/gaimp`). To drop a
  pending sync instead, delete the `upstream-sync` branch; the next run
  starts over from `master`. Closing the sync PR alone does not stop
  anything: the next run opens it again.
- Other PRs: squash or rebase merges are preferred, keeping `master` linear
  apart from sync merges.
- We never send anything upstream: no merge requests, issues, patches or
  comments to GNOME's GitLab. Do not run `git push` to any GNOME remote.
- The GitHub repository `katsyk/gaimp` is a fork of `GNOME/gimp`, so `gh`
  and the web UI default to the parent. Always pass `--repo katsyk/gaimp`
  to `gh pr create` (or run `gh repo set-default katsyk/gaimp` once per
  clone), and check the base repository on GitHub's compare page. Do not
  use GitHub's "Sync fork" button; it bypasses the sync PR flow.
- After each sync merge, re-run the rebrand of inherited translations in
  `build/gaimp/` (see `build/gaimp/README.md`) and commit the result:

  ```sh
  python3 build/gaimp/rebrand-strings.py           # rewrite po*/*.po
  python3 build/gaimp/rebrand-strings.py --check   # exit 0: nothing stale
  ```

  Then generate the `.pot` templates (the `*-pot` ninja targets listed in
  `build/gaimp/README.md`) and run
  `python3 build/gaimp/rebrand-strings.py --report .`; it lists new
  upstream msgids that name GIMP and exits 0 when there are none; add each to `rebrand-strings.json` (rename
  or keep) and re-run. New user-visible strings that upstream adds in C or
  data files also need checking by hand: they should say GAIMP, while
  credits, history and the plug-in API keep GIMP.
- To keep syncs cheap, prefer adding GAIMP code in new files over editing
  upstream files, and keep edits to upstream files small and local.
- `.gitlab/` and `.gitlab-ci.yml` belong to upstream and do not run here.
  GAIMP CI lives in `.github/`. Leave the upstream files untouched.

## Dependencies

Minimum versions come from `meson.build` (`*_minver` variables). The ones that
usually matter:

| Dependency | Minimum |
| --- | --- |
| meson | 0.61.0 |
| babl (`babl-0.1`) | 0.1.118 |
| GEGL (`gegl-0.4`) | 0.4.66 |
| GLib / GObject | 2.70.0 |
| GTK 3 (`gtk+-3.0`) | 3.24.0 |
| gexiv2 | >= 0.14.0 and < 0.15.0 |
| exiv2 | 0.27.4 |
| cairo | 1.14.0 |
| pango | 1.50.0 |
| harfbuzz | 2.8.2 |
| lcms2 | 2.8 |
| json-glib | 1.8.0 |
| libmypaint | 1.5.0 (plus `mypaint-brushes-2.0`) |
| librsvg | 2.40.6 |
| appstream | 0.16.1 |
| libpng / libtiff | 1.6.25 / 4.0.0 |
| poppler-glib / poppler-data | 0.69.0 / 0.4.9 (required, PDF import) |
| Python 3 | 3.6, with PyGObject (`gi`), pycairo and the GExiv2 typelib |

Perl is required (PDB code generation). Most image-format libraries
(HEIF, JPEG XL, WebP, OpenEXR, ...) are optional `feature` options in
`meson_options.txt`.

babl and GEGL are usually newer than distribution packages; build them from
`https://gitlab.gnome.org/GNOME/babl.git` and
`https://gitlab.gnome.org/GNOME/gegl.git` into a prefix first. Debian 13
"trixie" is the baseline distribution (`devel-docs/os-support.txt`); Debian
testing currently ships gexiv2 0.16, which is above the allowed maximum.

The `gimp-data` directory is a git submodule (`.gitmodules`) and is required:

```sh
git submodule update --init
```

## Build, run and test

The CI recipe is `.github/ci/linux.sh`; it is the tested reference for a
Debian trixie build (`deps`, `babl-gegl`, `build`, `test`, `check-diff`).
Run it inside a `debian:trixie` container, not on a shared host.

Manual equivalent, with babl and GEGL installed in `$PREFIX`:

```sh
export PKG_CONFIG_PATH=$PREFIX/lib/$(gcc -print-multiarch)/pkgconfig:$PREFIX/share/pkgconfig
export LD_LIBRARY_PATH=$PREFIX/lib/$(gcc -print-multiarch)
export GI_TYPELIB_PATH=$PREFIX/lib/$(gcc -print-multiarch)/girepository-1.0
export XDG_DATA_DIRS=$PREFIX/share:/usr/share

meson setup _build -Dprefix=$PREFIX -Dgi-docgen=disabled
ninja -C _build
meson test -C _build --print-errorlogs
ninja -C _build install          # then run $PREFIX/bin/gaimp-3.3
```

- Unit tests live in `app/tests/`, `libgimp/tests/` (C and Python plug-in
  tests; see `libgimp/tests/README.md`), `app/config/` and `desktop/`.
  UI-dependent tests run under `xvfb-run` + `dbus-run-session` through
  `tools/run_test_env.sh` when `-Dheadless-tests` finds them.
- `app/tests/uitests/` drives a real GAIMP under headless mutter with
  dogtail; it disables itself unless mutter, dbus-run-session and dogtail
  are available.
- Headless batch mode: `gaimp-console-3.3 -i --batch-interpreter
  python-fu-eval -b - --quit`. Without `--quit` GAIMP keeps running after
  the batch commands until Ctrl-C (`app/app.c`). See `app/main.c` for all
  options.
- Useful build options (`meson_options.txt`): `-Dgi-docgen=disabled`,
  `-Dvala=disabled`, `-Djavascript=disabled`, `-Dheadless-tests=enabled`,
  `-Dfile-plug-ins-test=true`, `-Dgimpdir=...` (change the config dir).

A full build is heavy (thousands of C files). On shared machines limit
parallelism (`ninja -j4`) and memory.

## Code style

- C follows the GNU style with GIMP's conventions; `.clang-format` encodes
  most of it (`BasedOnStyle: GNU`, 2-space indent, space before parentheses,
  aligned declarations). The upstream guide is
  https://developer.gimp.org/core/coding_style/ .
- Format only the lines you change; do not reformat whole files (it creates
  sync conflicts). `clang-format-diff -p1` on your diff is the intended use.
- Keep lines around 80 columns, match the surrounding code, and keep the
  license header at the top of new files (GPLv3+ for `app/` and plug-ins,
  LGPLv3+ for `libgimp*`).
- User-visible strings go through gettext (`_()`, `N_()`, `C_()`, `NC_()`).

## PDB procedures

The Procedural Database (PDB) is the API that plug-ins and scripts use to
call into the core.

- Procedures are defined in Perl descriptors in `pdb/groups/*.pdb`.
  `pdb/README` describes pdbgen. `pdb/README_NEW_PDB_PROC` is a useful
  tutorial but dates from the autotools build: ignore its `make`/
  `Makefile.am` steps; with meson the build regenerates everything.
- To add a procedure to an existing group: write its `sub` in the group
  file and add its name to that file's `@procs` list.
- To add a new group `foo` (compare upstream commits 2b5ba7518a and
  ba1de3b68e):
  1. create `pdb/groups/foo.pdb`;
  2. add `foo` to `pdb_names` in `pdb/meson.build` and to the tracked
     `pdb/groups.pl` (pdbgen reads that file from the source tree; keep the
     same order);
  3. add `foo-cmds.c` to `app/pdb/meson.build`;
  4. for a libgimp-facing group, add `gimpfoo_pdb.c`/`gimpfoo_pdb.h` to
     `libgimp/meson.build` and `#include <libgimp/gimpfoo_pdb.h>` to
     `libgimp/gimp_pdb_headers.h` (if you also add a hand-written
     `gimpfoo.[ch]`, list it in `libgimp/meson.build` and include it from
     `libgimp/gimp.h`).
- Do not run `pdbgen.pl` by hand. `ninja -C _build` regenerates the
  generated sources in the source tree (`app/pdb/*-cmds.c`,
  `app/pdb/internal-procs.c`, `app/pdb/internal-procs.h`,
  `libgimp/gimp*_pdb.[ch]`) via `pdb/meson-pdbgen.py`. Commit the
  regenerated files together with the `.pdb` change. CI fails if a build
  leaves tracked files modified, but it only sees tracked files: newly
  generated files (such as those of a new group) must be added with
  `git add` by hand.
- New public libgimp functions must also be added to `libgimp/gimp.def`
  (or `libgimp/gimpui.def`), sorted.

## Directory map

| Path | Contents |
| --- | --- |
| `app/` | The application core and GUI (`core/`, `widgets/`, `display/`, `tools/`, `pdb/`, `plug-in/`, `config/`, `dialogs/`, ...). `devel-docs/README.md` has a per-folder table. |
| `libgimp/` | Library used by plug-ins (has generated PDB wrappers). |
| `libgimpbase/`, `libgimpcolor/`, `libgimpconfig/`, `libgimpmath/`, `libgimpmodule/`, `libgimpthumb/`, `libgimpwidgets/` | Libraries shared by core and plug-ins. |
| `plug-ins/` | Bundled plug-ins: C (`common/`, `file-*/`, ...), Python 3 (`python/`), Script-Fu (`script-fu/`). |
| `plug-ins/gaimp-mcp/` | MCP bridge (persistent Python plug-in, autostarted) and the `gaimp-mcp` stdio shim that let outside agents drive GAIMP; tests in `tests/`. See `devel-docs/agents/mcp.md`. |
| `pdb/` | PDB descriptors (`groups/*.pdb`) and the pdbgen generator. |
| `extensions/` | Example extension (`goat-exercises/`) and interpreter files. |
| `modules/` | Loadable color selectors, display filters and controllers. |
| `po*/` | Translations: `po/` core, `po-libgimp/`, `po-plug-ins/`, `po-python/`, `po-script-fu/`, `po-tags/`, `po-tips/`, `po-windows-installer/`. |
| `build/gaimp/` | GAIMP's rebrand tooling for inherited translations (`rebrand-strings.py`, `rebrand-strings.json`); re-run after each upstream sync. |
| `build/` | Packaging scripts: `linux/` (AppImage, Flatpak, Snap), `windows/` (MSYS2 `.ps1` scripts, installer, store), `macos/` (MacPorts, DMG). |
| `devel-docs/` | Module overview, OS support policy, API reference generation; `agents/mcp.md` is "Driving GAIMP from an agent", with one page per client (`claude-code.md`, `codex.md`, `grok-build.md`, `antigravity.md`, `gemini-cli.md`, `grok-bot.md`, `xai-api.md`); `assistant.md` is the AI Assistant dock and `providers.md` its direct provider backends. |
| `data/`, `gimp-data/`, `themes/`, `menus/`, `desktop/`, `etc/` | Data files, themes, menu XML, desktop integration, default config. |
| `tools/` | Developer tools (in-build GAIMP wrapper, test env, perf log tools). |
| `.github/` | GAIMP CI (`workflows/`, `ci/linux.sh`). |
| `.mcp.json`, `.codex/`, `.grok/`, `.agents/` | Project MCP configs (Claude Code, Codex, Grok Build, Antigravity) that launch the `gaimp-mcp` shim. |

## Commits and disclosure

- Commit subjects use upstream's format: `<dir>: <summary>` (for example
  `app: ...`, `plug-ins: ...`, `pdb, libgimp: ...`), not Conventional
  Commits. Wrap body lines at 80 columns.
- Disclose AI assistance with a trailer, for example
  `Co-Authored-By: <agent name> <email>` or `AI-Assisted: <tool>`.
- One logical change per commit. Commit regenerated files with their source.
- Never commit build directories, credentials or local config.
- A human reviewer is responsible for every merged change.
