#!/usr/bin/env python3
"""update_bosskeys.py - rebuild BossRush's BossKeys from the Nioh 3 game data.

Run it after a game update:

    py plugins/BossRush/tools/update_bosskeys.py
    py plugins/BossRush/tools/update_bosskeys.py --game "E:/SteamLibrary/steamapps/common/Nioh3" --ini "E:/SteamLibrary/steamapps/common/Nioh3/plugins/BossRush.ini"

It reads the LFM data straight from <game>/archive (stdlib only, read-only) and finds tables by
structure, so a patch that moves/renames the files does not matter:
  * boss roster: an uncompressed table with magic 00 22 04 20, records of 28 bytes; a record is a
    Boss when +0x08 != 0xFFFFFFFF and +0x0C == 4.0f.  +0x04 is the enemy/character key.
  * chara table: magic 00 22 04 20, records of 0x39C bytes; +0x64 is the character key and +0xA0
    is the name text id.
  * text table: {u32 id, u32 utf16_length, UTF-16LE text} records; the English name is picked the
    same way as Nioh-3-Engine's auto_arena.py.

Writes BossRush.bosskeys.tsv and updates the BossKeys= line of BossRush.template.ini (and, unless
--no-game-ini, <game>/plugins/BossRush.ini when it exists).  Existing Chinese/Japanese name columns
are kept for keys that were already listed; new keys get their English name from the text table.
"""

import argparse
import collections
import os
import re
import struct
import sys
import zlib

MAGIC = b"\x00\x22\x04\x20"
BOSS_REC = 28
CHARA_REC = 0x39C
CHARA_KEY_OFF = 0x64
CHARA_NAME_OFF = 0xA0


# --------------------------------------------------------------------------- LFM reader (same format as n3lfm.py)
def _inflate(a, off, usize, csize):
    out = bytearray()
    p, end = off, off + csize
    while len(out) < usize and p + 4 <= end:
        if a[p + 4] == 0x78:
            d = zlib.decompressobj()
            out += d.decompress(a[p + 4:end])
            used = (end - (p + 4)) - len(d.unused_data)
            p += 4 + used
        else:
            n = struct.unpack_from("<I", a, p)[0] & 0x7FFF or min(0x4000, usize - len(out))
            out += a[p + 4:p + 4 + n]
            p += 4 + n
        p = (p + 15) & ~15
    if len(out) != usize:
        raise ValueError("LFM entry at 0x%X: inflated %d of %d bytes" % (off, len(out), usize))
    return bytes(out)


class Lfm:
    """path ('/52/...') -> bytes, over every archive_*.bin + loose file of <game>/archive."""

    def __init__(self, game):
        self.root = os.path.join(game, "archive") if os.path.isdir(os.path.join(game, "archive")) else game
        self.index = {}
        self._blobs = {}
        names = sorted(f for f in os.listdir(self.root) if f.startswith("archive_") and f.endswith(".bin"))
        if not names:
            raise FileNotFoundError("no archive_*.bin in %s" % self.root)
        for f in names:
            nn = f[len("archive_"):-len(".bin")]
            ap, op = os.path.join(self.root, f), os.path.join(self.root, "lfm_order_%s.bin" % nn)
            if not os.path.exists(op):
                continue
            with open(ap, "rb") as fh:
                head = fh.read(0x20)
                if head[:4] != b"LFMB":
                    continue
                cnt = struct.unpack_from("<I", head, 8)[0]
                tab = fh.read(cnt * 0x20)
            o = open(op, "rb").read()
            if o[:4] != b"LFMO":
                continue
            ocnt, toff = struct.unpack_from("<I", o, 8)[0], struct.unpack_from("<I", o, 0x10)[0]
            for k in range(ocnt):
                _z, idx, so = struct.unpack_from("<III", o, toff + 12 * k)
                if idx >= cnt or so >= len(o):
                    continue
                path = o[so:o.index(b"\0", so)].decode("latin1").upper()
                eo, us, cs, cp = struct.unpack_from("<QQQI", tab, 0x20 * idx)
                self.index[path] = (ap, eo, us, cs, cp)
        for d in os.listdir(self.root):
            dp = os.path.join(self.root, d)
            if len(d) == 2 and os.path.isdir(dp):
                for f in os.listdir(dp):
                    self.index["/%s/%s" % (d.upper(), f.upper())] = (os.path.join(dp, f),)

    def _blob(self, ap):
        b = self._blobs.get(ap)
        if b is None:
            b = self._blobs[ap] = open(ap, "rb").read()
        return b

    def get(self, path):
        e = self.index.get(path.upper())
        if e is None:
            return None
        if len(e) == 1:
            return open(e[0], "rb").read()
        ap, eo, us, cs, cp = e
        a = self._blob(ap)
        return _inflate(a, eo, us, cs) if cp else bytes(a[eo:eo + us])

    def size(self, path):
        e = self.index.get(path.upper())
        if e is None:
            return None
        return os.path.getsize(e[0]) if len(e) == 1 else e[2]

    def heads(self, want):
        """Yield (path, uncompressed_size, first 16 bytes) for bundled entries matching want(head, size)."""
        for p, e in self.index.items():
            if len(e) == 1:
                continue
            ap, eo, us, cs, cp = e
            if us < 16:
                continue
            a = self._blob(ap)
            try:
                h = zlib.decompressobj().decompress(a[eo + 4:eo + min(cs, 4096)], 64) if cp else bytes(a[eo:eo + 16])
            except Exception:
                continue
            if want(h, us):
                yield p, us, h


def _u32(b, off):
    return struct.unpack_from("<I", b, off)[0]


def find_game(arg):
    candidates = [arg, os.environ.get("NIOH3_DIR")]
    candidates += [
        r"E:\SteamLibrary\steamapps\common\Nioh3",
        r"D:\SteamLibrary\steamapps\common\Nioh3",
        r"C:\Program Files (x86)\Steam\steamapps\common\Nioh3",
        r"C:\Program Files\Steam\steamapps\common\Nioh3",
        os.path.expanduser("~/.local/share/Steam/steamapps/common/Nioh3"),
    ]
    for d in candidates:
        if d and os.path.isdir(os.path.join(d, "archive")):
            return d
    raise SystemExit("game folder not found; pass --game <Nioh3 folder> or set NIOH3_DIR")


# --------------------------------------------------------------------------- table discovery
def find_boss_table(L, log):
    """Return [(key, flags, cat14, cat18)] from the uncompressed 28-byte boss roster table."""
    best = None
    for p, us, h in L.heads(lambda h, us: h[:4] == MAGIC and 512 <= us <= 4 * 1024 * 1024):
        b = L.get(p)
        if not b or len(b) < 8 or b[:4] != MAGIC:
            continue
        n = _u32(b, 4)
        if n <= 0 or len(b) != 8 + n * BOSS_REC:
            continue
        bosses = []
        for i in range(n):
            off = 8 + i * BOSS_REC
            key, flags = struct.unpack_from("<II", b, off + 4)
            val = struct.unpack_from("<f", b, off + 0xC)[0]
            if key and flags != 0xFFFFFFFF and abs(val - 4.0) < 1e-4:
                p14 = struct.unpack_from("<I", b, off + 0x14)[0]
                p18 = struct.unpack_from("<I", b, off + 0x18)[0]
                bosses.append((key, flags, p14, p18))
        if len(bosses) < 10:
            continue
        uniq = len({k for k, *_ in bosses})
        if best is None or uniq > best[0]:
            best = (uniq, p, bosses, n)
    if best is None:
        raise SystemExit("boss roster table not found (structure changed in this game version?)")
    uniq, p, bosses, n = best
    log("boss roster: %s (%d records, %d boss rows, %d unique keys)" % (p, n, len(bosses), uniq))
    return bosses


def find_chara_table(L, boss_keys, log):
    """Return (path, data, count) of the 0x39C-stride chara parameter table containing boss_keys."""
    best = None
    for p, us, h in L.heads(lambda h, us: h[:4] == MAGIC and us >= 100_000 and us <= 16 * 1024 * 1024):
        b = L.get(p)
        if not b or len(b) < 8 or b[:4] != MAGIC:
            continue
        n = _u32(b, 4)
        if not (100 <= n <= 20_000) or len(b) < 8 + n * CHARA_REC:
            continue
        keys = {_u32(b, 8 + i * CHARA_REC + CHARA_KEY_OFF) for i in range(n)}
        match = len(keys & boss_keys)
        if best is None or match > best[0]:
            best = (match, p, b, n)
    if best is None or best[0] < max(10, len(boss_keys) // 2):
        raise SystemExit("chara parameter table not found (no table matched the boss keys)")
    log("chara table: %s (%d records, matched %d boss keys)" % (best[1], best[3], best[0]))
    return best[1], best[2], best[3]


def boss_name_ids(L, boss_keys, chara_path, chara, n, log):
    """key -> name text id (first record holding the key)."""
    ids = {}
    for i in range(n):
        rec = 8 + i * CHARA_REC
        key = _u32(chara, rec + CHARA_KEY_OFF)
        if key in boss_keys and key not in ids:
            ids[key] = _u32(chara, rec + CHARA_NAME_OFF)
    missing = sorted(set(boss_keys) - set(ids))
    if missing:
        log("warning: %d boss key(s) have no chara record: %s" % (
            len(missing), ",".join("0x%X" % k for k in missing[:12])))
    return ids


# --------------------------------------------------------------------------- name text (same heuristics as auto_arena.py)
STOP_WORDS = set(
    "the and to of you your a in is for with that this it be on are as at from will can his her he she by or an not "
    "have has was their into".split()
)
MARKUP = re.compile(r"\^[0-9A-Fa-f]{2}~[A-Z_]+~")


def parse_text(b):
    out, p, n_b = {}, 0, len(b)
    while p + 8 <= n_b:
        i, n = struct.unpack_from("<II", b, p)
        if n == 0 or n > 100000 or p + 8 + 2 * n > n_b:
            break
        s = b[p + 8:p + 8 + 2 * n].decode("utf-16le", "replace")
        if s[-1:] != "\0":
            break
        out[i] = s[:-1]
        p += 8 + 2 * n
    if not out or any(b[p:]):
        return None
    return out


def english_text(L, ids):
    def looks(h, us):
        if len(h) < 12:
            return False
        i, n = struct.unpack_from("<II", h, 0)
        return 0 < n < 4096 and us >= 8 + 2 * n and h[9] == 0

    cand = collections.defaultdict(list)
    prose = []
    for p, us, h in L.heads(looks):
        t = parse_text(L.get(p))
        if not t:
            continue
        allt = " ".join(t.values())
        words = re.findall(r"[a-z']+", allt.lower())
        score = sum(w in STOP_WORDS for w in words) / (len(words) or 1)
        asc = sum(ord(c) < 0x180 for c in allt) / (len(allt) or 1)
        if score >= 0.2 and asc >= 0.97 and len(words) >= 200:
            prose.append(MARKUP.sub("", allt))
        for i in ids & set(t):
            v = MARKUP.sub("", t[i]).strip()
            if v and not v.startswith("UNUSED") and all(ord(c) < 0x180 for c in v):
                cand[i].append((v, score))
    corpus = "\n".join(prose)
    out = {}
    for i, cs in cand.items():
        cnt = collections.Counter(v for v, _ in cs)
        inp = {v: v in corpus for v in cnt}
        out[i] = max(cs, key=lambda c: (inp[c[0]], cnt[c[0]], c[1], c[0]))[0]
    return out


# --------------------------------------------------------------------------- output
def read_old_names(path):
    old = {}
    if not os.path.exists(path):
        return old
    for ln in open(path, encoding="utf-8-sig"):
        c = ln.rstrip("\r\n").split("\t")
        if len(c) >= 4:
            try:
                old[int(c[0], 0)] = (c[1], c[2], c[3])
            except ValueError:
                pass
    return old


def write_tsv(path, rows):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        for key, en, zh, ja, src in rows:
            f.write("0x%X\t%s\t%s\t%s\t%s\n" % (key, en, zh, ja, src))


def _set_ini_value(text, name, value):
    pat = r"^%s=.*$" % re.escape(name)
    if re.search(pat, text, flags=re.M):
        return re.sub(pat, name + "=" + value, text, count=1, flags=re.M)
    if "[BossRush]" in text:
        return text.replace("[BossRush]", "[BossRush]\n" + name + "=" + value, 1)
    return "[BossRush]\n" + name + "=" + value + "\n" + text


def update_ini(path, pool, log):
    if not path or not os.path.exists(path):
        log("ini not found, skipped: %s" % path)
        return
    text = open(path, encoding="utf-8-sig").read()
    text = _set_ini_value(text, "BossKeys", ",".join("0x%X" % k for k in pool))
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    log("updated BossKeys in %s (%d bosses)" % (path, len(pool)))


def main(argv=None):
    here = os.path.dirname(os.path.abspath(__file__))
    plugin_dir = os.path.dirname(here)
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--game", help="Nioh 3 game folder (contains archive/); default NIOH3_DIR or the usual Steam paths")
    ap.add_argument("--out", default=os.path.join(plugin_dir, "BossRush.bosskeys.tsv"), help="output TSV")
    ap.add_argument("--template-ini", default=os.path.join(plugin_dir, "BossRush.template.ini"),
                    help="plugin template ini to update ('' = skip)")
    ap.add_argument("--ini", help="installed BossRush.ini to update; default <game>/plugins/BossRush.ini")
    ap.add_argument("--no-game-ini", action="store_true", help="do not touch <game>/plugins/BossRush.ini")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args(argv)
    log = (lambda s: None) if a.quiet else (lambda s: print(s, file=sys.stderr))

    game = find_game(a.game)
    log("game: %s" % game)
    L = Lfm(game)

    bosses = find_boss_table(L, log)
    boss_keys = {k for k, *_ in bosses}
    chara_path, chara, chara_n = find_chara_table(L, boss_keys, log)
    name_ids = boss_name_ids(L, boss_keys, chara_path, chara, chara_n, log)
    names = english_text(L, set(name_ids.values()))

    old = read_old_names(a.out)
    rows = []
    for key in sorted(boss_keys):
        nid = name_ids.get(key, 0)
        en = names.get(nid) or (old.get(key, ("", "", ""))[0] if key in old else "") or "key 0x%X" % key
        zh = old.get(key, ("", "", ""))[1] if key in old else ""
        ja = old.get(key, ("", "", ""))[2] if key in old else ""
        rows.append((key, en, zh, ja, "game-data boss roster"))
    write_tsv(a.out, rows)
    log("wrote %s (%d bosses)" % (a.out, len(rows)))
    log("BossKeys pool: " + ",".join("0x%X" % k for k in sorted(boss_keys)))

    pool = sorted(boss_keys)
    if a.template_ini:
        update_ini(a.template_ini, pool, log)
    if not a.no_game_ini:
        game_ini = a.ini or os.path.join(game, "plugins", "BossRush.ini")
        update_ini(game_ini, pool, log)
    return 0


if __name__ == "__main__":
    sys.exit(main())
