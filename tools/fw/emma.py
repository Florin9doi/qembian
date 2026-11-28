#!/usr/bin/env python3
r"""Sony Ericsson Emma III service tool archives: get the firmware out of the local database.

  emma.py inventory DIR [--localdb SCRIPT] [--json OUT]      what the archive holds
  emma.py extract DIR -o OUT [--models M,M] [--all] [--icons] [--localdb SCRIPT]
                                                             every firmware file into OUT/<set>/...
  emma.py localdb DIR [-o OUT]                               that database, values in plain text
  emma.py blobs DIR -o OUT                                   decrypt every blob_fs entry, 1:1

DIR is an unpacked "Emma III-OFFLINE..." tree (db/<user id>/{local,blob_fs}); SCRIPT is its
db/<id>/local/ma3localdb.script as `localdb` writes it. What the archive holds, per phone, is in
docs/semc-emma.md; what the files themselves are, is tools/fw/semc.py (they are plain Sony Ericsson
images, no container).

[verified] on the 2009 Indonesian offline archive (617 firmware blobs, 3.3 GB):
  blob_fs names: FILE_<serverversion_id>_<serverfile_lastupdated>_<serverversion_lastupdated>_
    <servercontentinfo_id>_<contentlength>_<securityname> and ICON_<server id>_<lastupdated>.
  ICON_* are plain GIF/PNG. FILE_* are RC4 (24-byte key below) around a gzip stream; the gzip's
  payload is the file itself. <contentlength> is the plain length (the gzip is smaller).
  133 of 133 files came out byte-identical to the same decrypt done with the archive's own Java
  class (com.sonyericsson.cs.ma3.common.security.b), tests/emma_test.py pins an RC4 vector.
  the local DB: HSQLDB 1.8, VARCHAR values are base64 of SAFER+ (16-byte blocks, ECB, key from the
  client's serviceclient.core.h.a). That cipher is the archive's, not reimplemented: `localdb` runs
  the archive's own class over the archive's own script (JDK needed, nothing else).
"""
import argparse, base64, gzip, hashlib, json, os, re, sys

FW = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, FW)
sys.path.insert(0, os.path.dirname(FW))
import semc

# com.sonyericsson.cs.ma3.common.security.b: base64 "DoL6FBfnYcNJBjH31Vnz6lKATTaDGe4y" -> RC4 key
BLOB_KEY = base64.b64decode('DoL6FBfnYcNJBjH31Vnz6lKATTaDGe4y')
RE_FILE = re.compile(r'^FILE_([^_]+)_(\d+)_(\d+)_(\d+)_(\d+)_(.+)$')
RE_ICON = re.compile(r'^ICON_(\d+)_(\d+)$')


# ------------------------------------------------------------------------------------------- crypto

def rc4(key, data):
    s = list(range(256))
    j = 0
    for i in range(256):
        j = (j + s[i] + key[i % len(key)]) & 0xFF
        s[i], s[j] = s[j], s[i]
    out = bytearray(len(data))
    i = j = 0
    for n, b in enumerate(data):
        i = (i + 1) & 0xFF
        j = (j + s[i]) & 0xFF
        s[i], s[j] = s[j], s[i]
        out[n] = b ^ s[(s[i] + s[j]) & 0xFF]
    return bytes(out)


def decrypt_blob(raw):
    """a FILE_ blob -> the file: RC4, then gunzip when the plaintext is a gzip stream"""
    d = rc4(BLOB_KEY, raw)
    return gzip.decompress(d) if d[:2] == b'\x1f\x8b' else d


# ---------------------------------------------------------------------------------------- local db

def parse_script(path):
    """the decrypted HSQLDB 1.8 script -> {table: [row dict]}; one statement per line, '' quotes"""
    tables, rows = {}, {}
    buf = []
    text = open(path, 'rb').read().decode('iso-8859-1')
    for line in text.split('\n'):
        buf.append(line.rstrip('\r'))
        joined = '\n'.join(buf)
        if not balanced(joined):
            continue
        buf = []
        st = joined.strip()
        m = re.match(r'INSERT INTO (\w+) VALUES\((.*)\)$', st, re.S)
        if m:
            rows.setdefault(m.group(1), []).append(dict(zip(tables[m.group(1)], splits(m.group(2)))))
            continue
        m = re.match(r'CREATE (?:MEMORY )?TABLE (\w+)\((.*)\)$', st, re.S)
        if m:
            cols = []
            for part in splits(m.group(2)):
                words = part.split()
                if not words or words[0].upper() in ('CONSTRAINT', 'UNIQUE', 'FOREIGN', 'PRIMARY'):
                    break
                cols.append(words[0])
            tables[m.group(1)] = cols

    return rows


def balanced(text):
    i, n, inside = 0, len(text), False
    while i < n:
        if text[i] == "'":
            if i + 1 < n and text[i + 1] == "'":
                i += 2
                continue
            inside = not inside
        i += 1
    return not inside


def splits(body):
    """a VALUES(...) body -> its literals, quotes kept on the strings"""
    out, cur, i, n, inside = [], [], 0, len(body), False
    while i < n:
        c = body[i]
        if inside:
            if c == "'":
                if i + 1 < n and body[i + 1] == "'":
                    cur.append("''")
                    i += 2
                    continue
                cur.append("'")
                inside = False
                i += 1
                continue
            cur.append(c)
        elif c == "'":
            cur.append("'")
            inside = True
            i += 1
            continue
        elif c == ',':
            out.append(''.join(cur))
            cur = []
            i += 1
            continue
        else:
            cur.append(c)
        i += 1
    out.append(''.join(cur))
    return [unquote(v) for v in out]


def unquote(tok):
    tok = tok.strip()
    if tok.startswith("'") and tok.endswith("'") and len(tok) >= 2:
        return tok[1:-1].replace("''", "'")
    if tok.upper() == 'NULL':
        return None
    return int(tok) if re.fullmatch(r'-?\d+', tok) else tok


def localdb(script):
    """files, models and customisations of the local DB, plus the firmware sets they form.

    A file is looked up by the six components of its blob name (the columns TBLFILE is written
    from); a set is a (Model, CDA) pair of the scripts that use the file, and carries the version
    of its CoreOS/EROM image."""
    r = parse_script(script)
    files = {}
    for f in r.get('TBLFILE', []):
        pk = int(f['FIL_LOCAL_PK'])
        files[pk] = dict(pk=pk,
                         key=(f['FIL_SERVERVERSION_ID'], f['FIL_SERVERFILE_LASTUPDATED'],
                              f['FIL_SERVERVERSION_LASTUPDATED'], f['FIL_SERVERCONTENTINFO_ID'],
                              f['FIL_CONTENTLENGTH'], f['FIL_SECURITYNAME']),
                         name=f['FIL_NAME'], version=f['FIL_SERVERVERSIONNAME'],
                         type=f['FIL_TYPENAME'], fmt=f['FIL_FORMATNAME'],
                         length=int(f['FIL_CONTENTLENGTH'] or 0), models=set(), cdas=set())
    ids = {}
    for i in r.get('TBLIDENTIFIERSTOSCRIPT', []):
        ids.setdefault(int(i['ITS_SCR_LOCAL_FK']), []).append((i['ITS_IDENTIFIERCATEGORY'], i['ITS_IDENTIFIERVALUE']))
    for fs in r.get('TBLFILETOSCRIPT', []):
        pk = int(fs['FTS_FIL_LOCAL_FK'])
        if pk not in files:
            continue
        for cat, val in ids.get(int(fs['FTS_SCR_MAIN_LOCAL_FK']), []):
            if cat == 'Model' and val:
                files[pk]['models'].add(val)
            elif cat == 'CDA' and val:
                files[pk]['cdas'].add(val.replace('CDA', ''))
    for f in files.values():                     # the CDA is usually in the file name, not the script
        m = re.search(r'(?:CDA|CAH)?(16\d{4})/(\d+)', f['name'])
        if m:
            f['cdas'].add('%s/%s' % (m.group(1), m.group(2)))
    return files, sets(files)


def sets(files):
    """group files into (model, CDA) firmware sets: each customisation keeps the images it shares
    with the other customisations of the same model (core, ROFS1, ROFS1_EXT)"""
    bymodel = {}
    for f in files.values():
        for m in f['models']:
            bymodel.setdefault(m, []).append(f)
    byfiles = {}
    for model, fs in sorted(bymodel.items()):
        for cda in sorted({c for f in fs for c in f['cdas']}) or ['']:
            members = sorted(f['pk'] for f in fs if not f['cdas'] or cda in f['cdas'])
            if len(members) < 2:
                continue
            core = [files[pk] for pk in members
                    if 'CoreOS' in files[pk]['name'] or 'EROM' in files[pk]['name']]
            if not core:
                continue                  # a "set product to X" or "phone lock view" script
            ver = max((f['version'] for f in core), key=lambda v: (len(v), v)).rstrip('R')
            core_pks = frozenset(f['pk'] for f in core)
            group = byfiles.setdefault((core_pks, ver, cda), dict(models=set(), members=set()))
            group['models'].add(model)
            group['members'].update(members)
    out = {}
    for (core_pks, ver, cda), group in byfiles.items():
        name = 'SE-%s/%s%s' % ('_'.join(sorted(group['models'])), ver,
                               '-CDA' + cda.replace('/', '-') if cda else '')
        out[name] = sorted(group['members'])
    return out


# ----------------------------------------------------------------------------------------- decryption

# The local DB's VARCHAR values are SAFER+ (16-byte blocks, ECB) + base64, and the archive keeps that
# key inside obfuscated Java. Instead of reimplementing the cipher this runs the archive's own class
# over its own script; the blob cipher below needs no such help (RC4 is RC4).
LOCALDB_JAVA = r'''
import java.io.*;
import java.lang.reflect.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.regex.*;

public class EmmaLocalDb {
    public static void main(String[] a) throws Exception {
        Class<?> prov = Class.forName("com.sonyericsson.cs.ma3.serviceclient.core.h.a");
        Object h = prov.getDeclaredConstructor().newInstance();
        Class<?> keyc = Class.forName("com.sonyericsson.cs.ma3.common.security.ByteArrayKey");
        byte[] key = (byte[]) keyc.getMethod("getEncoded").invoke(
                prov.getMethod("h", new Class<?>[0]).invoke(h));
        System.out.println("# local db key: " + key.length + " bytes, from the client's own handler");
        Object d = Class.forName("com.sonyericsson.cs.ma3.core.localdb.a.d")
                .getConstructor(byte[].class).newInstance((Object) key);
        Method dec = d.getClass().getMethod("b", String.class);
        String s = new String(Files.readAllBytes(Paths.get(a[0])), StandardCharsets.ISO_8859_1);
        Matcher m = Pattern.compile("'([^']*)'").matcher(s);
        StringBuilder out = new StringBuilder(s.length());
        int last = 0, n = 0, bad = 0;
        while (m.find()) {
            out.append(s, last, m.start());
            String v = m.group(1), rep = v;
            if (v.length() >= 16 && v.length() % 4 == 0 && v.matches("[A-Za-z0-9+/]+=*")) {
                try { rep = (String) dec.invoke(d, v); n++; }
                catch (Throwable t) { bad++; }
            }
            out.append('\'').append(rep.replace("'", "''")).append('\'');
            last = m.end();
        }
        out.append(s.substring(last));
        Files.write(Paths.get(a[1]), out.toString().getBytes(StandardCharsets.ISO_8859_1));
        System.out.println("# decrypted " + n + " values, " + bad + " left as they were");
    }
}
'''


def cmd_localdb(a):
    """db/<id>/local/ma3localdb.script -> a script whose values are plain text (needs a JDK)"""
    import subprocess, tempfile, zipfile
    pdir = os.path.join(a.path, 'plugins')
    jars = sorted(os.path.join(pdir, n) for n in os.listdir(pdir) if n.endswith('.jar')) \
        if os.path.isdir(pdir) else []
    if not jars:
        raise SystemExit('%s: no plugins/*.jar (not an unpacked Emma tree)' % a.path)
    with tempfile.TemporaryDirectory() as tmp:
        for jar in jars:                              # the bundles' nested lib/*.jar come along
            with zipfile.ZipFile(jar) as z:
                z.extractall(tmp)
        src = os.path.join(tmp, 'EmmaLocalDb.java')
        with open(src, 'w') as f:
            f.write(LOCALDB_JAVA)
        libs = os.path.join(tmp, 'lib')
        cp = os.pathsep.join([tmp] + sorted(os.path.join(libs, n) for n in os.listdir(libs))) \
            if os.path.isdir(libs) else tmp
        subprocess.run(['javac', '-cp', cp, '-d', tmp, src], check=True)
        subprocess.run(['java', '-cp', cp, 'EmmaLocalDb', a.script, a.out], check=True)
    print(a.out)
    return 0


# ---------------------------------------------------------------------------------------------- blobs

def blobdir(root):
    db = os.path.join(root, 'db')
    for name in sorted(os.listdir(db)):
        b = os.path.join(db, name, 'blob_fs')
        if os.path.isdir(b):
            return b, os.path.join(db, name, 'local', 'ma3localdb.script')
    raise SystemExit('no db/*/blob_fs under %s' % root)


def blobmap(blobdir):
    """(serverversion_id, file ts, version ts, contentinfo id, length, security) -> blob path"""
    out, icons = {}, {}
    for name in os.listdir(blobdir):
        m = RE_FILE.match(name)
        if m:
            out[m.groups()] = os.path.join(blobdir, name)
            continue
        m = RE_ICON.match(name)
        if m:
            icons[name] = os.path.join(blobdir, name)
    return out, icons


def safe(text):
    text = re.sub(r'\\u000[ad]', '_', text or '')
    return (re.sub(r'[^A-Za-z0-9._+-]+', '_', text).strip('_')[:100] or 'file')


def extract_file(src, dst, cache=None):
    """one blob -> the file it holds. An image that serves several sets is written once and the
    other sets get a hard link (the archive repeats the same file in every customisation)."""
    with open(src, 'rb') as f:
        data = decrypt_blob(f.read())
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    digest = hashlib.sha256(data).hexdigest()
    if cache is not None and digest in cache:
        try:
            os.link(cache[digest], dst)
            return data
        except OSError:
            pass
    with open(dst, 'wb') as f:
        f.write(data)
    if cache is not None:
        cache[digest] = dst
    return data


# ---------------------------------------------------------------------------------------------- blobs

def blobdir(root):
    db = os.path.join(root, 'db')
    for name in sorted(os.listdir(db)):
        b = os.path.join(db, name, 'blob_fs')
        if os.path.isdir(b):
            return b, os.path.join(db, name, 'local', 'ma3localdb.script')
    raise SystemExit('no db/*/blob_fs under %s' % root)


def blobmap(blobdir):
    """(serverversion_id, file ts, version ts, contentinfo id, length, security) -> blob path"""
    out, icons = {}, {}
    for name in os.listdir(blobdir):
        m = RE_FILE.match(name)
        if m:
            out[m.groups()] = os.path.join(blobdir, name)
            continue
        m = RE_ICON.match(name)
        if m:
            icons[name] = os.path.join(blobdir, name)
    return out, icons


def safe(text):
    text = re.sub(r'\\u000[ad]', '_', text or '')
    return (re.sub(r'[^A-Za-z0-9._+-]+', '_', text).strip('_')[:100] or 'file')


# ----------------------------------------------------------------------------------------- commands

def cmd_inventory(a):
    bdir, script = blobdir(a.path)
    blobs, icons = blobmap(bdir)
    out = dict(blobs=len(blobs), icons=len(icons), sets={}, files=[])
    if not a.localdb:
        for name, path in sorted(list(blobs.items()) + list(icons.items())):
            out['files'].append(dict(blob=os.path.basename(path), bytes=os.path.getsize(path)))
    else:
        files, fwsets = localdb(a.localdb or script)
        for f in files.values():
            if f['key'] in blobs:
                out['files'].append(dict(blob=os.path.basename(blobs[f['key']]), **{
                    k: (sorted(v) if isinstance(v, set) else v) for k, v in f.items() if k != 'key'}))
        for name, pks in fwsets.items():
            out['sets'][name] = [files[pk]['name'] for pk in pks]
    if a.json:
        json.dump(out, open(a.json, 'w'), indent=1)
    for f in out['files']:
        print('%-8d %-14s %-9s %-6s %-56s %s' % (f.get('length') or f['bytes'], f.get('type', ''),
                                                 f.get('version', ''), f.get('fmt', ''), f.get('name', f['blob']),
                                                 ','.join(f.get('models', []))[:40]))
    for name, members in out['sets'].items():
        print('%-30s %2d files' % (name, len(members)))
    return 0


def cmd_blobs(a):
    bdir, _ = blobdir(a.path)
    blobs, icons = blobmap(bdir)
    n = 0
    if a.icons:
        for name, path in icons.items():
            dst = os.path.join(a.out, name)
            os.makedirs(a.out, exist_ok=True)
            with open(dst, 'wb') as f, open(path, 'rb') as g:
                f.write(g.read())
            n += 1
    for key, path in sorted(blobs.items()):
        extract_file(path, os.path.join(a.out, os.path.basename(path)))
        n += 1
        print(n, os.path.basename(path), flush=True)
    return 0


def cmd_extract(a):
    bdir, script = blobdir(a.path)
    blobs, icons = blobmap(bdir)
    files, fwsets = localdb(a.localdb or script)
    want = set(m for m in (a.models or '').split(',') if m)
    chosen = {}
    for name, pks in fwsets.items():
        if want and not want & set(name.split('/')[0][3:].split('_')):
            continue
        chosen.setdefault(name, pks)
    if a.all:                                   # everything the DB knows, sets or not
        chosen['all'] = sorted(files)
    manifest = dict(tool='tools/fw/emma.py', sets={}, inputs=[])
    seen, cache = set(), {}
    for name, pks in sorted(chosen.items()):
        d = os.path.join(a.out, name)
        manifest['sets'][name] = []
        for pk in pks:
            f = files[pk]
            src = blobs.get(f['key'])
            if src is None:
                manifest['inputs'].append(dict(pk=pk, name=f['name'], problem='no blob'))
                continue
            fn = '%04d__%s_%s_%s.%s' % (pk, f['type'], safe(f['name']), safe(f['version']), f['fmt'].lower())
            dst = os.path.join(d, fn)
            if not os.path.exists(dst):
                extract_file(src, dst, cache)
            kind = semc.classify(dst)[0]
            manifest['sets'][name].append(dict(pk=pk, file=fn, kind=kind, name=f['name'],
                                               version=f['version'], type=f['type'], fmt=f['fmt'],
                                               size=os.path.getsize(dst), models=sorted(f['models'])))
            seen.add(pk)
        print('%-32s %2d files -> %s' % (name, len(manifest['sets'][name]), d))
    if a.icons:
        d = os.path.join(a.out, 'icons')
        os.makedirs(d, exist_ok=True)
        for name, path in icons.items():
            with open(os.path.join(d, name), 'wb') as o, open(path, 'rb') as i:
                o.write(i.read())
    with open(os.path.join(a.out, 'manifest.json'), 'w') as f:
        json.dump(manifest, f, indent=1)
    print('%d distinct files written, manifest.json' % len(seen))
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('inventory', help='what the archive holds')
    p.add_argument('path')
    p.add_argument('--localdb')
    p.add_argument('--json')
    p.set_defaults(func=cmd_inventory)
    p = sub.add_parser('extract', help='firmware files, one directory per set')
    p.add_argument('path')
    p.add_argument('-o', '--out', required=True)
    p.add_argument('--localdb')
    p.add_argument('--models', help='comma separated, e.g. P1i,P990i')
    p.add_argument('--all', action='store_true', help='also files that belong to no set')
    p.add_argument('--icons', action='store_true')
    p.set_defaults(func=cmd_extract)
    p = sub.add_parser('localdb', help='decrypt a local DB script with the archive\'s own classes')
    p.add_argument('path', help='the unpacked Emma tree (for plugins/*.jar)')
    p.add_argument('--script', help='db/<id>/local/ma3localdb.script (default: the one in PATH)')
    p.add_argument('-o', '--out', required=True)
    p.set_defaults(func=cmd_localdb)
    p = sub.add_parser('blobs', help='decrypt every blob 1:1')
    p.add_argument('path')
    p.add_argument('-o', '--out', required=True)
    p.add_argument('--icons', action='store_true')
    p.set_defaults(func=cmd_blobs)
    a = ap.parse_args()
    if getattr(a, 'script', None) is None and a.cmd == 'localdb':
        a.script = blobdir(a.path)[1]
    sys.exit(a.func(a))


if __name__ == '__main__':
    main()
