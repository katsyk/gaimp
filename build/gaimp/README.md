# GAIMP rebrand tools

`rebrand-strings.py` re-applies GAIMP's "GIMP" → "GAIMP" string changes to
every `po*/` translation catalog, using the msgid list in
`rebrand-strings.json`. It renames the msgid and the msgstr together, so the
existing translations stay active. It is idempotent.

After an upstream GIMP sync, take the upstream `po*/` files, then run from the
source root:

    python3 build/gaimp/rebrand-strings.py          # rewrite the catalogs
    python3 build/gaimp/rebrand-strings.py --check  # exit 1 if one is stale

To find upstream strings that are new or that lost the rename in a merge,
generate the templates (`ninja -C _build gimp30-pot gimp30-libgimp-pot
gimp30-std-plug-ins-pot gimp30-python-pot gimp30-script-fu-pot gimp30-tips-pot`,
which write `po*/*.pot`) and run `python3 build/gaimp/rebrand-strings.py
--report .` (or pass a directory of `<domain>.pot` files).
Add each new msgid to `entries` (rename) or `keep` (names GIMP on purpose) in
the JSON file. A msgid that the sources use both as it is and renamed (the
"GIMP" and "GAIMP" search keywords) gets `"rule": "copy"`: the catalogs keep
the original entry and gain a renamed copy.
