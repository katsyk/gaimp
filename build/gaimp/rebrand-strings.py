#!/usr/bin/env python3
"""Re-apply GAIMP's GIMP -> GAIMP string changes to the translation catalogs.

GAIMP renames "GIMP" to "GAIMP" in the user-visible strings that name this
application (the msgids listed in rebrand-strings.json).  The C, XML and
desktop sources carry the new msgids in git; this script makes every po*/
catalog follow, by rewriting the msgid and the msgstr of each matching entry,
so that the existing translations stay active instead of being dropped.

Run it from the source root after merging upstream GIMP, once the po*/ files
have been taken from upstream:

    python3 build/gaimp/rebrand-strings.py            # rewrite the catalogs
    python3 build/gaimp/rebrand-strings.py --check    # exit 1 if any is stale
    python3 build/gaimp/rebrand-strings.py --report DIR
        # DIR holds freshly generated <domain>.pot files, or is the source
        # root after "ninja -C _build <package>-pot": lists mapped msgids
        # whose source lost the GAIMP rename, and new upstream msgids that
        # name GIMP and are in neither "entries" nor "keep" of the JSON file.

It is idempotent: an entry is only matched by its old (GIMP) msgid, so a
second run changes nothing.  Entries with rule "copy" (a msgid that the
sources use both as it is and renamed, e.g. the "GIMP" and "GAIMP" search
keywords) keep the original entry and add a renamed copy after it, unless the
catalog already has the new msgid.  Lines are edited in place, so wrapping, comments
and line endings are kept.  Obsolete (#~) entries are rewritten too.

msgstr rules: every Latin "GIMP" or "Gimp" token, including inflected forms
("Gimpa", "GIMPin"), becomes "GAIMP" / "Gaimp".  A translation that writes the
name in another script or leaves it out is kept as it is (it is still right).
"""
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DOMAINS = ('po', 'po-libgimp', 'po-plug-ins', 'po-python', 'po-script-fu',
           'po-tags', 'po-tips', 'po-windows-installer')

# "GIMP" as a word in a msgid
TOK = re.compile(r'(?<![A-Za-z0-9_./\-@])GIMP(?![A-Za-z0-9_])')
# translations inflect the name (GIMPin, GIMPs, Gimpa): allow lowercase after
MTOK = re.compile(r'(?<![A-Za-z0-9_./@])(?:GIMP(?![A-Z0-9_])|Gimp(?![A-Z0-9_]))')
# "GIMP %d.%d": the older GIMP version in the migration message
VER = re.compile(r'GIMP\s?%')

KEY = re.compile(r'^(msgctxt|msgid|msgid_plural|msgstr(?:\[\d+\])?)\s+"(.*)"\s*$')
CONT = re.compile(r'^"(.*)"\s*$')
OBS = '#~ '


def unesc(s):
    return re.sub(r'\\(.)', lambda m: {'n': '\n', 't': '\t', 'r': '\r'}.get(m.group(1), m.group(1)), s)


def esc(s):
    return s.replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n').replace('\t', '\\t')


def fields_of(block):
    fl = []
    for i, l in enumerate(block):
        m = KEY.match(l)
        if m:
            fl.append([m.group(1), [i]])
        elif CONT.match(l) and fl:
            fl[-1][1].append(i)
    return fl


def raw(block, f):
    return ''.join((KEY.match(block[i]) or CONT.match(block[i])).groups()[-1] for i in f[1])


def set_field(block, f, value):
    """Rewrite a field fully (only for URLs, which po may wrap mid-token)."""
    parts = [x for x in re.split(r'(?<=\n)', value) if x]
    new = ['%s ""' % f[0]] + ['"%s"' % esc(x) for x in parts]
    block[f[1][0]:f[1][-1] + 1] = new


def sub_lines(block, f, rx, which=None):
    """Rename the tokens of field f on its raw lines.  which: the 1-based
    token indexes to rename (None = all).  Returns how many were renamed."""
    n = [0, 0]

    def s(m):
        n[0] += 1
        if which is None or n[0] in which:
            n[1] += 1
            return 'Gaimp' if m.group(0) == 'Gimp' else 'GAIMP'
        return m.group(0)

    for i in f[1]:
        if i == f[1][0]:
            m = KEY.match(block[i])
            block[i] = block[i][:m.start(2)] + rx.sub(s, m.group(2)) + block[i][m.end(2):]
        else:
            block[i] = rx.sub(s, block[i])
    return n[1]


def prepend(block, f, text):
    for i in f[1]:
        m = KEY.match(block[i]) or CONT.match(block[i])
        if m.groups()[-1] != '':
            st = m.start(len(m.groups()))
            block[i] = block[i][:st] + text + block[i][st:]
            return


def transform_entry(b, entry, urls, stats):
    """Rewrite one entry (list of lines, #~ prefix already removed).
    Returns True if it was changed."""
    fl = fields_of(b)
    fd = {f[0]: f for f in fl}
    if 'msgid' not in fd:
        return False
    mid = unesc(raw(b, fd['msgid']))
    if mid == '':
        return False
    for u in urls:
        if u['old'] in mid:
            for f in fl:
                if f[0] == 'msgctxt':
                    continue
                v = unesc(raw(b, f))
                if u['old'] in v:
                    set_field(b, f, v.replace(u['old'], u['new']))
                    fl = fields_of(b)
            return True
    r = entry.get(mid)
    if r is None:
        return False
    rule = r.get('rule', 'all')
    if rule == 'copy':
        rule = 'all'    # the caller keeps the original entry
    if rule == 'prepend':
        prepend(b, fd['msgid'], 'GAIMP;')
    elif rule == 'migrate-message':
        sub_lines(b, fd['msgid'], TOK, {2})
    else:
        sub_lines(b, fd['msgid'], TOK)
    if 'msgid_plural' in fd:
        sub_lines(b, fd['msgid_plural'], TOK)
    for f in fields_of(b):
        if not f[0].startswith('msgstr'):
            continue
        v = unesc(raw(b, f))
        if v == '':
            continue
        if rule == 'prepend':
            prepend(b, f, 'GAIMP;')
            stats['msgstr'] += 1
            continue
        toks = list(MTOK.finditer(v))
        if rule == 'migrate-message':
            keep = [i for i, t in enumerate(toks, 1) if VER.match(v, t.start())]
            rest = [i for i in range(1, len(toks) + 1) if i not in keep]
            if len(keep) == 1 and len(rest) == 1:
                sub_lines(b, f, MTOK, set(rest))
                stats['msgstr'] += 1
            else:
                stats['kept'] += 1
            continue
        if not toks:
            stats['kept'] += 1
            continue
        sub_lines(b, f, MTOK)
        stats['msgstr'] += 1
    return True


def block_msgid(block):
    """Unescaped msgid of an entry (#~ prefix already removed), or None."""
    fd = {f[0]: f for f in fields_of(block)}
    return unesc(raw(block, fd['msgid'])) if 'msgid' in fd else None


def process_file(path, entry, urls, stats):
    text = open(path, encoding='utf-8', newline='').read()
    lines = text.split('\n')   # some catalogs mix CRLF and LF: keep each \r
    out, cur = [], []
    # msgids already in the catalog, so that "copy" entries are added once
    have = {unesc(m.group(2)) for m in
            (KEY.match(l[len(OBS):] if l.startswith(OBS) else l) for l in lines)
            if m and m.group(1) == 'msgid'}

    def flush():
        if not cur:
            return
        obs = any(l.startswith(OBS) for l in cur)
        if obs:
            b = [l[len(OBS):] if l.startswith(OBS) else l for l in cur]
            pre = [l.startswith(OBS) for l in cur]
        else:
            b = list(cur)
        r = entry.get(block_msgid(b))
        copy = r is not None and r.get('rule') == 'copy'
        if copy and r['new'] in have:
            out.extend(cur)
        elif transform_entry(b, entry, urls, stats):
            stats['entries'] += 1
            if obs:
                # set_field may change the line count: prefix all msg lines
                b = [OBS + l if (KEY.match(l) or CONT.match(l)) else l for l in b]
            if copy:
                # the original entry, a blank line, then the renamed copy
                out.extend(cur)
                out.append('\r' if cur[-1].endswith('\r') else '')
                have.add(r['new'])
            out.extend(b)
        else:
            out.extend(cur)
        cur.clear()

    for l in lines:
        if l.strip() == '':
            flush()
            out.append(l)
        else:
            cur.append(l)
    flush()
    new = '\n'.join(out)
    if new != text:
        stats['files'].append(path)
        return new
    return None


def load_map():
    return json.load(open(os.path.join(HERE, 'rebrand-strings.json'), encoding='utf-8'))


def pot_msgids(path):
    """msgids of a .pot file (enough of a parser for xgettext output)."""
    ids, cur, field = [], None, None
    for line in open(path, encoding='utf-8'):
        line = line.rstrip('\n')
        m = KEY.match(line)
        if m:
            field = m.group(1)
            if field == 'msgid':
                cur = unesc(m.group(2))
            elif cur is not None:
                ids.append(cur)
                cur = None
            continue
        m = CONT.match(line)
        if m and field == 'msgid':
            cur += unesc(m.group(1))
    return [i for i in ids if i]


def report(potdir, data):
    # "copy" msgids stay in the sources as they are: not a missed rename
    old = {(e['domain'], e['msgid']) for e in data['entries']
           if e.get('rule') != 'copy'}
    known = {(e['domain'], e[k]) for e in data['entries'] for k in ('msgid', 'new')} | \
        {(k['domain'], k['msgid']) for k in data['keep']}
    bad = 0
    for dom in DOMAINS:
        # either DIR/<domain>.pot, or the source root after the meson
        # "*-pot" targets wrote <domain>/*.pot
        pots = [os.path.join(potdir, dom + '.pot')]
        if os.path.isdir(os.path.join(potdir, dom)):
            pots += [os.path.join(potdir, dom, f)
                     for f in sorted(os.listdir(os.path.join(potdir, dom)))
                     if f.endswith('.pot')]
        mids = []
        for p in pots:
            if os.path.exists(p):
                mids += pot_msgids(p)
        for mid in dict.fromkeys(mids):
            if (dom, mid) in old:
                print('SOURCE NOT REBRANDED  %s: %r' % (dom, mid[:120]))
                bad += 1
            elif TOK.search(mid) and (dom, mid) not in known:
                print('NEW, DECIDE           %s: %r' % (dom, mid[:120]))
                bad += 1
    print('%d msgid(s) to look at' % bad)
    return 1 if bad else 0


def main(argv):
    root = '.'
    check = False
    if argv[:1] == ['--report']:
        if len(argv) != 2:
            sys.exit('usage: rebrand-strings.py --report POTDIR')
        return report(argv[1], load_map())
    for a in argv:
        if a == '--check':
            check = True
        elif a.startswith('-'):
            sys.exit(__doc__)
        else:
            root = a
    data = load_map()
    bydom = {}
    for e in data['entries']:
        bydom.setdefault(e['domain'], {})[e['msgid']] = e
    stats = {'entries': 0, 'msgstr': 0, 'kept': 0, 'files': []}
    for dom in DOMAINS:
        d = os.path.join(root, dom)
        if not os.path.isdir(d):
            continue
        urls = [u for u in data['urls'] if u['domain'] == dom]
        entry = bydom.get(dom, {})
        if not entry and not urls:
            continue
        for fn in sorted(os.listdir(d)):
            if not fn.endswith('.po'):
                continue
            p = os.path.join(d, fn)
            new = process_file(p, entry, urls, stats)
            if new is not None and not check:
                open(p, 'w', encoding='utf-8', newline='').write(new)
    print('%s %d entries in %d catalogs (%d msgstr renamed, %d kept: name '
          'not in Latin script)' % ('stale:' if check else 'rewrote', stats['entries'],
                                     len(stats['files']), stats['msgstr'], stats['kept']))
    if check and stats['files']:
        for f in stats['files']:
            print('  ' + f)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
