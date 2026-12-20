"""Build clean, progression-safe Cosmetic Mod + All-DLC Unlocker Coalesced files for TFOC-VR installer."""
import os
import re
import struct
import sys

XOR_KEY = b"as;dwepo2345098]qw]{}p2039458pseasdfzcvvp;aseiurwefsdcfszdcvn"


def decode_coalesced(raw: bytes):
    pos = 0
    kidx = 0
    count, = struct.unpack_from("<i", raw, pos)
    pos += 4
    entries = []
    for _ in range(count):
        slen, = struct.unpack_from("<i", raw, pos)
        pos += 4
        if slen == 0:
            entries.append({"len": 0, "text": "", "null_hex": ""})
            continue
        if slen < 0:
            nchars = -slen
            nbytes = (nchars - 1) * 2
            enc = raw[pos : pos + nbytes]
            null_bytes = raw[pos + nbytes : pos + nchars * 2]
            pos += nchars * 2
            dec = bytearray(nbytes)
            for i in range(nchars - 1):
                dec[2 * i] = enc[2 * i] ^ XOR_KEY[(kidx + i) % len(XOR_KEY)]
                dec[2 * i + 1] = enc[2 * i + 1]
            kidx += nchars - 1
            text = bytes(dec).decode("utf-16le")
            entries.append({"len": slen, "text": text, "null_hex": null_bytes.hex()})
        else:
            nbytes = slen - 1
            enc = raw[pos : pos + nbytes]
            null_bytes = raw[pos + nbytes : pos + slen]
            pos += slen
            dec = bytes(enc[i] ^ XOR_KEY[(kidx + i) % len(XOR_KEY)] for i in range(nbytes))
            kidx += nbytes
            text = dec.decode("latin1")
            entries.append({"len": slen, "text": text, "null_hex": null_bytes.hex()})
    if pos != len(raw):
        raise ValueError(f"Trailing bytes: {pos} != {len(raw)}")
    return entries


def encode_coalesced(entries) -> bytes:
    out = bytearray()
    out += struct.pack("<i", len(entries))
    kidx = 0
    for e in entries:
        text = e["text"]
        if len(text) == 0 and e.get("len", 0) == 0:
            out += struct.pack("<i", 0)
            continue
        is_utf16 = e.get("len", 1) < 0 or any(ord(c) > 255 for c in text)
        if is_utf16:
            plain = text.encode("utf-16le")
            slen = -(len(text) + 1)
            null_b = bytes.fromhex(e.get("null_hex", "0000") or "0000")
            enc = bytearray(len(plain))
            for i in range(len(text)):
                enc[2 * i] = plain[2 * i] ^ XOR_KEY[(kidx + i) % len(XOR_KEY)]
                enc[2 * i + 1] = plain[2 * i + 1]
            kidx += len(text)
        else:
            plain = text.encode("latin1")
            slen = len(plain) + 1
            null_b = bytes.fromhex(e.get("null_hex", "00") or "00")
            enc = bytes(plain[i] ^ XOR_KEY[(kidx + i) % len(XOR_KEY)] for i in range(len(plain)))
            kidx += len(plain)
        out += struct.pack("<i", slen)
        out += enc
        out += null_b
    return bytes(out)


def to_map(entries):
    return {entries[i]["text"]: entries[i + 1] for i in range(0, len(entries), 2)}


def restore_shield_levels(custom_text: str) -> str:
    """Restore stock MP level gates on ShieldAbility & its 3 skills."""
    targets = {
        "ShieldAbility TnDataProvider_Ability": "RequiresLevel=11",
        "ShieldIncreasedMovement TnDataProvider_Skill": "RequiresLevel=12",
        "ShieldDecreaseDamage TnDataProvider_Skill": "RequiresLevel=17",
        "ShieldHealOnDamage TnDataProvider_Skill": "RequiresLevel=23",
    }
    lines = custom_text.splitlines(keepends=True)
    cur_sec = None
    out = []
    for line in lines:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            cur_sec = s[1:-1]
            out.append(line)
        elif cur_sec in targets and s.startswith("RequiresLevel="):
            nl = "\r\n" if line.endswith("\r\n") else ("\n" if line.endswith("\n") else "")
            out.append(targets[cur_sec] + nl)
        else:
            out.append(line)
    return "".join(out)


def parse_ini_ordered(text: str):
    """Return list of (sec_name, [(key_or_none, raw_line)]) preserving order."""
    sections = []
    sec_map = {}
    cur_name = ""
    cur_lines = []
    sections.append((cur_name, cur_lines))
    sec_map[cur_name] = cur_lines
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            cur_name = s[1:-1]
            if cur_name not in sec_map:
                cur_lines = []
                sections.append((cur_name, cur_lines))
                sec_map[cur_name] = cur_lines
            else:
                cur_lines = sec_map[cur_name]
        else:
            cur_lines.append(line)
    return sections, sec_map


def merge_rus_from_int(rus_text: str, int_text: str):
    """Append missing sections and missing keys from int_text into rus_text, preserving all Russian lines."""
    nl = "\r\n" if "\r\n" in rus_text else "\n"
    rus_sections, rus_map = parse_ini_ordered(rus_text)
    int_sections, _ = parse_ini_ordered(int_text)

    added_secs = 0
    added_keys = 0
    for sec_name, int_lines in int_sections:
        if not sec_name:
            continue
        int_kv = [(l.split("=", 1)[0].strip().lower(), l) for l in int_lines if "=" in l and not l.strip().startswith(";")]
        if not int_kv:
            continue
        if sec_name not in rus_map:
            new_lines = [l for _, l in int_kv]
            rus_sections.append((sec_name, new_lines))
            rus_map[sec_name] = new_lines
            added_secs += 1
            added_keys += len(new_lines)
        else:
            existing_keys = {
                l.split("=", 1)[0].strip().lower()
                for l in rus_map[sec_name]
                if "=" in l and not l.strip().startswith(";")
            }
            for k_low, raw_l in int_kv:
                if k_low not in existing_keys:
                    rus_map[sec_name].append(raw_l)
                    existing_keys.add(k_low)
                    added_keys += 1

    out_lines = []
    for sec_name, lines in rus_sections:
        if sec_name:
            out_lines.append(f"[{sec_name}]")
        out_lines.extend(lines)
    return nl.join(out_lines) + nl, added_secs, added_keys


def main():
    if len(sys.argv) != 5:
        print("Usage: build_cosmetic_coalesced.py <stock_ini> <cosmetic_ini> <cosmetic_int> <out_dir>")
        sys.exit(2)

    stock_ini_p, cosm_ini_p, cosm_int_p, out_dir = sys.argv[1:]
    os.makedirs(out_dir, exist_ok=True)

    # 1. Build clean DLC-Unlocker-Only Coalesced.ini strictly from stock_ini (NO Cosmetic Mod extra parts/overrides!)
    stock_ini = decode_coalesced(open(stock_ini_p, "rb").read())

    dlc_files = {
        r"%ROOTDIR%TransGame\Config\PC\Cooked\TransCustomization.ini",
        r"%ROOTDIR%TransGame\Config\PC\Cooked\TransLevels.ini",
        r"%ROOTDIR%TransGame\Config\PC\Cooked\TransWeapons.ini",
    }

    out_ini = []
    for i in range(0, len(stock_ini), 2):
        name_e = dict(stock_ini[i])
        body_e = dict(stock_ini[i + 1])
        name = name_e["text"]
        if name in dlc_files:
            body_text = body_e["text"]
            body_text = re.sub(r"(?i)(LockedForDLC\s*=\s*)true", r"\1false", body_text)
            body_text = re.sub(r"(?i)(HiddenForDLC\s*=\s*)true", r"\1false", body_text)
            body_text = re.sub(r"(?i)(AlternateCharacterOptionLocked\s*=\s*)true", r"\1false", body_text)
            if name.endswith("TransWeapons.ini"):
                body_text = re.sub(r"(?i)(RequiresCampaignComplete\s*=\s*)true", r"\1false", body_text)
            body_e["text"] = body_text
            body_e["len"] = len(body_text) + 1
            body_e["null_hex"] = "00"
        out_ini.extend([name_e, body_e])

    ini_bytes = encode_coalesced(out_ini)
    open(os.path.join(out_dir, "Coalesced.ini"), "wb").write(ini_bytes)

    # 2. Coalesced.int (stock untouched — no Cosmetic Mod part strings)
    stock_int_bytes = open(cosm_int_p, "rb").read()
    open(os.path.join(out_dir, "Coalesced.int"), "wb").write(stock_int_bytes)

    # Verification gate
    ver_ini = to_map(decode_coalesced(open(os.path.join(out_dir, "Coalesced.ini"), "rb").read()))
    stk_map = to_map(stock_ini)
    for untouched in [
        r"%ROOTDIR%TransGame\Config\PC\Cooked\PC-TransGame.ini",
        r"%ROOTDIR%TransGame\Config\PC\Cooked\PC-TransEngine.ini",
        r"%ROOTDIR%TransGame\Config\PC\Cooked\PC-TransInput.ini",
        r"%ROOTDIR%TransGame\Config\PC\Cooked\TransEngineUnitTesting.ini",
        r"%ROOTDIR%TransGame\Config\PC\Cooked\TransPlaylists.ini",
    ]:
        assert ver_ini[untouched]["text"] == stk_map[untouched]["text"], f"Unexpected change in {untouched}"

    def count_sections(txt: str) -> int:
        return sum(1 for l in txt.splitlines() if l.strip().startswith("[") and l.strip().endswith("]"))

    stk_custom = stk_map[r"%ROOTDIR%TransGame\Config\PC\Cooked\TransCustomization.ini"]["text"]
    ver_custom = ver_ini[r"%ROOTDIR%TransGame\Config\PC\Cooked\TransCustomization.ini"]["text"]
    assert count_sections(ver_custom) == count_sections(stk_custom), "Section count mismatch in TransCustomization.ini!"
    all_ini_txt = "\n".join(v["text"] for v in ver_ini.values())
    assert not re.search(r"(LockedForDLC|HiddenForDLC|AlternateCharacterOptionLocked)\s*=\s*true", all_ini_txt, re.I), "Found remaining DLC lock!"
    wep_txt = ver_ini[r"%ROOTDIR%TransGame\Config\PC\Cooked\TransWeapons.ini"]["text"]
    assert not re.search(r"RequiresCampaignComplete\s*=\s*true", wep_txt, re.I), "Found remaining campaign weapon lock!"

    print(f"VERIFIED OK: Coalesced.ini={len(ini_bytes)}B, Coalesced.int={len(stock_int_bytes)}B")


if __name__ == "__main__":
    main()
