# SPDX-License-Identifier: GPL-2.0-or-later
"""Dynasty Warriors 8's PS4 trophies as the port's achievements (work/agents/extras.md).

    python tools/dw8_achievements.py [extract] --game <CUSA00365> --user <work/user> [--key HEX]
                                     [--lang N] [--names FILE] [--force]
    python tools/dw8_achievements.py list  --user <work/user>
    python tools/dw8_achievements.py reset --user <work/user>

extract (what boot.sh runs; quick when nothing changed: <user>/achievements/.stamp) writes, from the
player's own game files (sce_sys/trophy/trophy00.trp):
  <user>/achievements/TROP000.png ... TROPnnn.png, ICON0.png  the pictures (240 x 240 PNG)
  <user>/achievements/trophies.tsv   id, grade (P G S B ?), hidden, name, description; the runtime
                                     (src/runtime_achievements.c) reads it for its notices
  <user>/achievements.json           every trophy, one object per line:
     {"id", "name", "description", "grade" (platinum/gold/silver/bronze/unknown), "hidden",
      "icon" ("achievements/TROP012.png"), "unlocked_at" (ISO 8601 UTC or null), "unlocked_unix"}
     the launcher's Achievements page reads it; the runtime rewrites it when a trophy unlocks. The
     unlock times already there are kept.

Names and descriptions: the TRP's TROP*.ESFM files are encrypted with the console's trophy key, which
is not part of this port. With the player's own key (--key, DW8_TROPHY_KEY, or shadPS4's
keys.json "TrophyKeySet.ReleaseTrophyKey" in %APPDATA%/shadPS4) they are decrypted as shadPS4 does
and used in the chosen language (--lang 2 -> TROP_02.ESFM; default TROP.ESFM). Without a key a
trophy is "Trophy <id>", unless --names (default <user>/achievements/names.tsv: id<TAB>name<TAB>
description lines, written by hand) names it. Grades without a key: Dynasty Warriors 8 XL Complete
Edition's (NPWR06051_00) are read from the colour of each picture's frame (1 platinum, 3 gold,
12 silver, 28 bronze, matching the published counts); other games: id 0 platinum, the rest unknown.
The key is never written anywhere.

The AES-128 code and the ESFM decryption are adapted from OCTR (github.com/Ryu7w7/OCTR-NitroFueled-PC,
launcher/trophies.py, GPL-2.0-or-later), after shadPS4 (src/core/file_format/trp.cpp).
"""
import argparse
import hashlib
import json
import os
import re
import struct
import sys
import time
from pathlib import Path

TRP_MAGIC = 0xDCA24D00
STAMP_FORMAT = 1
GRADE_WORDS = {"P": "platinum", "G": "gold", "S": "silver", "B": "bronze"}
# NPWR06051_00 (CUSA00365), from the frame colour of TROP000-043.PNG: gold frame + game logo
# (platinum), gold 1-3, silver/blue 4-15, bronze/orange 16-43.
KNOWN_GRADES = {"NPWR06051_00": "P" + "G" * 3 + "S" * 12 + "B" * 28}

# --- AES-128 (FIPS-197), CBC without padding (OCTR launcher/trophies.py) -------------------------

_SBOX = bytes.fromhex(
    "637c777bf26b6fc53001672bfed7ab76ca82c97dfa5947f0add4a2af9ca472c0"
    "b7fd9326363ff7cc34a5e5f171d8311504c723c31896059a071280e2eb27b275"
    "09832c1a1b6e5aa0523bd6b329e32f8453d100ed20fcb15b6acbbe394a4c58cf"
    "d0efaafb434d338545f9027f503c9fa851a3408f929d38f5bcb6da2110fff3d2"
    "cd0c13ec5f974417c4a77e3d645d197360814fdc222a908846eeb814de5e0bdb"
    "e0323a0a4906245cc2d3ac629195e479e7c8376d8dd54ea96c56f4ea657aae08"
    "ba78252e1ca6b4c6e8dd741f4bbd8b8a703eb5664803f60e613557b986c11d9e"
    "e1f8981169d98e949b1e87e9ce5528df8ca1890dbfe6426841992d0fb054bb16")
_INV_SBOX = bytes(_SBOX.index(i) for i in range(256))
_RCON = (0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36)


def _xtime(a):
    a <<= 1
    return (a ^ 0x1B) & 0xFF if a & 0x100 else a


def _mul(a, b):
    out = 0
    while b:
        if b & 1:
            out ^= a
        a = _xtime(a)
        b >>= 1
    return out


def _expand(key):
    words = [list(key[i:i + 4]) for i in range(0, 16, 4)]
    for i in range(4, 44):
        w = list(words[i - 1])
        if i % 4 == 0:
            w = w[1:] + w[:1]
            w = [_SBOX[b] for b in w]
            w[0] ^= _RCON[i // 4 - 1]
        words.append([a ^ b for a, b in zip(words[i - 4], w)])
    return [sum(words[r * 4:r * 4 + 4], []) for r in range(11)]


def _encrypt_block(rounds, block):
    s = [a ^ b for a, b in zip(block, rounds[0])]
    for r in range(1, 11):
        s = [_SBOX[b] for b in s]
        s = [s[(i + 4 * (i % 4)) % 16] for i in range(16)]
        if r < 10:
            mixed = []
            for c in range(4):
                a = s[c * 4:c * 4 + 4]
                mixed += [_mul(a[0], 2) ^ _mul(a[1], 3) ^ a[2] ^ a[3],
                          a[0] ^ _mul(a[1], 2) ^ _mul(a[2], 3) ^ a[3],
                          a[0] ^ a[1] ^ _mul(a[2], 2) ^ _mul(a[3], 3),
                          _mul(a[0], 3) ^ a[1] ^ a[2] ^ _mul(a[3], 2)]
            s = mixed
        s = [a ^ b for a, b in zip(s, rounds[r])]
    return bytes(s)


def _decrypt_block(rounds, block):
    s = [a ^ b for a, b in zip(block, rounds[10])]
    for r in range(9, -1, -1):
        s = [s[(i - 4 * (i % 4)) % 16] for i in range(16)]
        s = [_INV_SBOX[b] for b in s]
        s = [a ^ b for a, b in zip(s, rounds[r])]
        if r > 0:
            mixed = []
            for c in range(4):
                a = s[c * 4:c * 4 + 4]
                mixed += [_mul(a[0], 14) ^ _mul(a[1], 11) ^ _mul(a[2], 13) ^ _mul(a[3], 9),
                          _mul(a[0], 9) ^ _mul(a[1], 14) ^ _mul(a[2], 11) ^ _mul(a[3], 13),
                          _mul(a[0], 13) ^ _mul(a[1], 9) ^ _mul(a[2], 14) ^ _mul(a[3], 11),
                          _mul(a[0], 11) ^ _mul(a[1], 13) ^ _mul(a[2], 9) ^ _mul(a[3], 14)]
            s = mixed
    return bytes(s)


def aes_cbc(key, iv, data, encrypt):
    """AES-128-CBC without padding (a library when one is installed, else the code above)."""
    if len(key) != 16 or len(iv) != 16 or len(data) % 16:
        raise ValueError("AES-128-CBC needs a 16-byte key and IV and whole blocks")
    try:
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        op = Cipher(algorithms.AES(key), modes.CBC(iv))
        op = op.encryptor() if encrypt else op.decryptor()
        return op.update(data) + op.finalize()
    except ImportError:
        pass
    try:
        from Crypto.Cipher import AES  # pycryptodome
        cipher = AES.new(key, AES.MODE_CBC, iv)
        return cipher.encrypt(data) if encrypt else cipher.decrypt(data)
    except ImportError:
        pass
    rounds = _expand(key)
    out, prev = bytearray(), iv
    for i in range(0, len(data), 16):
        block = data[i:i + 16]
        if encrypt:
            prev = _encrypt_block(rounds, bytes(a ^ b for a, b in zip(block, prev)))
            out += prev
        else:
            out += bytes(a ^ b for a, b in zip(_decrypt_block(rounds, block), prev))
            prev = block
    return bytes(out)


# --- the game's trophy file ---------------------------------------------------------------------

def read_trp(game):
    """{entry name: bytes} of sce_sys/trophy/trophy00.trp, or None."""
    try:
        data = (Path(game) / "sce_sys" / "trophy" / "trophy00.trp").read_bytes()
    except OSError:
        return None
    if len(data) < 0x60 or struct.unpack_from(">I", data, 0)[0] != TRP_MAGIC:
        return None
    count, entry_size = struct.unpack_from(">II", data, 0x10)
    entries = {}
    for i in range(min(count, 1024)):
        e = 0x60 + i * entry_size
        if e + 48 > len(data):
            break
        name = data[e:e + 32].split(b"\0", 1)[0].decode("ascii", "replace")
        pos, size = struct.unpack_from(">QQ", data, e + 32)
        if pos + size <= len(data):
            entries[name] = data[pos:pos + size]
    return entries


def np_comm_id(game):
    try:
        data = (Path(game) / "sce_sys" / "npbind.dat").read_bytes()
    except OSError:
        return ""
    found = re.search(rb"NPWR\d{5}_\d{2}", data)
    return found.group().decode() if found else ""


def key_bytes(text):
    clean = re.sub(r"[^0-9A-Fa-f]", "", text or "")
    return bytes.fromhex(clean) if len(clean) == 32 else None


def shadps4_key():
    """The trophy key from shadPS4's keys.json / config.toml (the player's own), or ""."""
    roots = [os.environ.get("APPDATA", ""), str(Path.home() / ".local" / "share")]
    for root in filter(None, roots):
        for name in ("keys.json", "config.toml"):
            path = Path(root) / "shadPS4" / name
            try:
                text = path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            try:
                data = json.loads(text)
            except ValueError:
                data = None
            if isinstance(data, dict):
                value = (data.get("TrophyKeySet") or {}).get("ReleaseTrophyKey") \
                    if isinstance(data.get("TrophyKeySet"), dict) else data.get("ReleaseTrophyKey")
                if isinstance(value, list):
                    value = "".join(f"{int(b) & 0xFF:02x}" for b in value if isinstance(b, int))
                if isinstance(value, str) and key_bytes(value):
                    return value
            found = re.search(r'(?:Release)?TrophyKey"?\s*[:=]\s*"([0-9A-Fa-f]{32})"', text)
            if found:
                return found.group(1)
    return ""


def decrypt_esfm(key, comm_id, entry):
    """An ESFM entry to its XML (shadPS4 DecryptEFSM): file key = NP communication id (16 bytes,
    zero-padded) AES-CBC-encrypted with the trophy key (zero IV); entry = IV + data. "" if not XML."""
    if len(entry) <= 32 or (len(entry) - 16) % 16:
        return ""
    file_key = aes_cbc(key, bytes(16), comm_id.encode()[:16].ljust(16, b"\0"), True)
    xml = aes_cbc(file_key, entry[:16], entry[16:], False)
    end = xml.rfind(b">")
    if end < 0:
        return ""
    text = xml[:end + 1].decode("utf-8", "replace")
    return text if text.startswith("<?xml") or "<trophyconf" in text else ""


def parse_trophy_xml(xml):
    """{id: (grade, hidden, name, detail)} of a decrypted TROP*.XML."""
    import xml.etree.ElementTree as ET
    try:
        root = ET.fromstring(xml.encode("utf-8"))
    except ET.ParseError:
        return {}
    found = {}
    for trophy in root.iter("trophy"):
        try:
            tid = int(trophy.get("id", ""))
        except ValueError:
            continue
        grade = (trophy.get("ttype") or "?")[:1].upper()
        found[tid] = (grade if grade in GRADE_WORDS else "?", trophy.get("hidden") == "yes",
                      (trophy.findtext("name") or "").strip(), (trophy.findtext("detail") or "").strip())
    return found


def read_names(path):
    """{id: (name, detail[, grade])} of a hand-written names file (id<TAB>name<TAB>detail[<TAB>grade])."""
    found = {}
    try:
        lines = Path(path).read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError):
        return found
    for line in lines:
        fields = line.split("\t")
        if len(fields) >= 2 and fields[0].strip().isdigit():
            found[int(fields[0])] = tuple(f.strip() for f in fields[1:4])
    return found


def read_unlocked(path):
    """{id: unix time} from an existing achievements.json."""
    try:
        items = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    out = {}
    for item in items if isinstance(items, list) else []:
        if isinstance(item, dict) and isinstance(item.get("id"), int) and item.get("unlocked_unix"):
            out[item["id"]] = int(item["unlocked_unix"])
    return out


def write_atomic(path, data):
    path = Path(path)
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, path)


def write_json(path, items, unlocked):
    lines = []
    for t in items:
        when = unlocked.get(t["id"], 0)
        obj = {"id": t["id"], "name": t["name"], "description": t["detail"],
               "grade": GRADE_WORDS.get(t["grade"], "unknown"), "hidden": t["hidden"],
               "icon": f"achievements/TROP{t['id']:03d}.png",
               "unlocked_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(when)) if when else None,
               "unlocked_unix": when}
        lines.append("  " + json.dumps(obj, ensure_ascii=False))
    write_atomic(path, ("[\n" + ",\n".join(lines) + "\n]\n").encode("utf-8"))


def clean(text):
    return re.sub(r"[\t\r\n]+", " ", text or "").strip()


def extract(args):
    game, user = Path(args.game), Path(args.user)
    out = user / "achievements"
    trp = game / "sce_sys" / "trophy" / "trophy00.trp"
    key_text = args.key or os.environ.get("DW8_TROPHY_KEY", "") or shadps4_key()
    key = key_bytes(key_text)
    names_file = Path(args.names) if args.names else out / "names.tsv"
    # Inputs digest: the trophy file, this tool, the names file, the key (hashed), the language.
    def ident(p):
        try:
            st = Path(p).stat()
            return [str(p), st.st_size, st.st_mtime_ns]
        except OSError:
            return [str(p), None]
    inputs = {"format": STAMP_FORMAT, "trp": ident(trp), "tool": ident(__file__), "names": ident(names_file),
              "key": hashlib.sha256(key).hexdigest()[:16] if key else "", "lang": args.lang}
    digest = hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest()
    stamp = out / ".stamp"
    if not args.force and (user / "achievements.json").is_file() and (out / "trophies.tsv").is_file():
        try:
            if stamp.read_text().strip() == digest:
                print("Achievements: up to date")
                return 0
        except OSError:
            pass
    entries = read_trp(game)
    if entries is None:
        print(f"Achievements: no trophy file at {trp}")
        return 1
    out.mkdir(parents=True, exist_ok=True)
    ids = sorted(int(m.group(1)) for m in (re.fullmatch(r"TROP(\d{3})\.PNG", n) for n in entries) if m)
    for name, data in entries.items():
        if name.endswith(".PNG"):
            target = out / (name[:-4] + ".png")
            if not target.is_file() or target.read_bytes() != data:
                write_atomic(target, data)
    comm = np_comm_id(game)
    known, source = {}, "no key: names are Trophy <id>"
    if key and comm:
        esfm = "TROP.ESFM" if args.lang is None else f"TROP_{args.lang:02d}.ESFM"
        if esfm not in entries:
            esfm = "TROP.ESFM"
        xml = decrypt_esfm(key, comm, entries.get(esfm, b""))
        known = parse_trophy_xml(xml) if xml else {}
        source = f"decrypted {esfm}" if known else "the key did not decrypt the trophy file"
    grades = KNOWN_GRADES.get(comm, "")
    names = read_names(names_file)
    items = []
    for tid in ids:
        grade, hidden, name, detail = known.get(tid, ("?", False, "", ""))
        if grade == "?":
            grade = grades[tid] if tid < len(grades) else ("P" if tid == 0 and len(ids) > 1 else "?")
        if tid in names:
            n = names[tid]
            name = n[0] or name
            detail = n[1] if len(n) > 1 and n[1] else detail
            if len(n) > 2 and n[2][:1].upper() in GRADE_WORDS:
                grade = n[2][:1].upper()
        items.append({"id": tid, "grade": grade, "hidden": hidden, "name": clean(name) or f"Trophy {tid}",
                      "detail": clean(detail)})
    tsv = "".join(f"{t['id']}\t{t['grade']}\t{int(t['hidden'])}\t{t['name']}\t{t['detail']}\n" for t in items)
    write_atomic(out / "trophies.tsv", tsv.encode("utf-8"))
    write_json(user / "achievements.json", items, read_unlocked(user / "achievements.json"))
    stamp.write_text(digest)
    counts = {g: sum(t["grade"] == g for t in items) for g in "PGSB?"}
    print(f"Achievements: {len(items)} trophies ({counts['P']} platinum, {counts['G']} gold, {counts['S']} silver, "
          f"{counts['B']} bronze), {source}{', names.tsv used' if names else ''} -> {out}")
    return 0


def list_cmd(args):
    unlocked = read_unlocked(Path(args.user) / "achievements.json")
    try:
        items = json.loads((Path(args.user) / "achievements.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        print("No achievements.json yet (run extract, or play once).")
        return 1
    for t in items:
        when = unlocked.get(t["id"])
        print(f"{t['id']:3d}  {t['grade']:8s}  {'X' if when else ' '}  {t['name']}"
              f"{'  (' + time.strftime('%Y-%m-%d %H:%M', time.localtime(when)) + ')' if when else ''}")
    print(f"{len(unlocked)} of {len(items)} unlocked")
    return 0


def reset_cmd(args):
    path = Path(args.user) / "achievements.json"
    if path.is_file():
        backup = path.with_name(f"achievements.json.{int(time.time())}.bak")
        path.rename(backup)
        stamp = Path(args.user) / "achievements" / ".stamp"
        if stamp.is_file():
            stamp.unlink()
        print(f"Moved to {backup}; the next start lists every trophy as locked.")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("command", nargs="?", default="extract", choices=["extract", "list", "reset"])
    p.add_argument("--game", default=str(Path(__file__).resolve().parents[2] / "CUSA00365"))
    p.add_argument("--user", default=str(Path(__file__).resolve().parents[2] / "work" / "user"))
    p.add_argument("--key", default="", help="the trophy key (hex); never stored")
    p.add_argument("--lang", type=int, default=None, help="TROP_<NN>.ESFM language (default TROP.ESFM)")
    p.add_argument("--names", default="", help="names file (default <user>/achievements/names.tsv)")
    p.add_argument("--force", action="store_true")
    args = p.parse_args(argv)
    return {"extract": extract, "list": list_cmd, "reset": reset_cmd}[args.command](args)


if __name__ == "__main__":
    sys.exit(main())
