#!/usr/bin/env python3
"""OpenHaldex Gen5 edition: one-file flash image and OTA release publishing.

Used by the cloud build (.github/workflows/build.yml), and runnable by hand.

  factory  --bins DIR
      Joins bootloader.bin, partitions.bin, firmware.bin and littlefs.bin from DIR
      into DIR/full-flash-0x0.bin: one file to flash at address 0x0 on a new or
      erased board (settings start from the edition defaults). The offsets come
      from partitions.bin itself.

  check
      Firmware version (include/OpenHaldexC6_ver.h) and web UI version
      (data/version.json) must match - the OTA page refuses a web UI image whose
      version differs - and CHANGELOG-GEN5.md must have a section for it.

  publish  --bins DIR --ota-dir DIR
      Adds this version to the OTA release folder (the gen5-ota branch's Releases/):
      V<version>/firmware.bin, littlefs.bin and full-flash-0x0.bin, plus its entry in
      releases.json. A version that is already published is left alone, so only a
      version bump makes a new release. Writes published=true/false and version=...
      to $GITHUB_OUTPUT when it is set.
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import shutil
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VER_H = os.path.join(ROOT, "include", "OpenHaldexC6_ver.h")
VERSION_JSON = os.path.join(ROOT, "data", "version.json")
CHANGELOG = os.path.join(ROOT, "CHANGELOG-GEN5.md")
FACTORY_NAME = "full-flash-0x0.bin"
PARTITION_TABLE_OFFSET = 0x8000  # ESP-IDF default (CONFIG_PARTITION_TABLE_OFFSET)
BOOTLOADER_OFFSET = 0x0          # ESP32-C6: the second-stage bootloader sits at 0x0


def fail(msg):
    print("ERROR: " + msg, file=sys.stderr)
    if os.environ.get("GITHUB_ACTIONS"):
        print("::error title=Gen5 release::" + msg.replace("%", "%25").replace("\n", "%0A"))
    sys.exit(1)


def firmware_version():
    m = re.search(r'#define\s+FW_VERSION\s+"([^"]+)"', open(VER_H, encoding="utf-8").read())
    if not m:
        fail("FW_VERSION not found in " + VER_H)
    return m.group(1)


def webui_version():
    return json.load(open(VERSION_JSON, encoding="utf-8")).get("fs", "")


def changelog_entry(version):
    """(date, channel, notes) from the '## <version> ...' section of CHANGELOG-GEN5.md, or None."""
    if not os.path.exists(CHANGELOG):
        return None
    text = open(CHANGELOG, encoding="utf-8").read()
    sections = re.split(r"^## ", text, flags=re.M)[1:]
    for sec in sections:
        head, _, body = sec.partition("\n")
        m = re.match(r"(\d+(?:\.\d+)+)\b(.*)$", head.strip())
        if not m or m.group(1) != version:
            continue
        rest = m.group(2)
        date = re.search(r"\d{4}-\d{2}-\d{2}", rest)
        channel = "beta" if re.search(r"\bbeta\b", rest, re.I) else "stable"
        # one paragraph, as the OTA page shows it: lines joined, list dashes dropped
        lines = [re.sub(r"^\s*[-*]\s+", "", l).strip() for l in body.strip().splitlines()]
        notes = " ".join(l for l in lines if l)
        return (date.group(0) if date else datetime.date.today().isoformat()), channel, notes
    return None


def partitions(bins):
    """{label: (type, subtype, offset, size)} from partitions.bin."""
    raw = open(os.path.join(bins, "partitions.bin"), "rb").read()
    out = {}
    for i in range(0, len(raw) - 31, 32):
        magic, ptype, subtype, offset, size, label, _flags = struct.unpack("<HBBII16sI", raw[i:i + 32])
        if magic != 0x50AA:  # 0xAA 0x50 little-endian; the MD5 entry (0xEBEB) / 0xFF padding end the table
            break
        out[label.rstrip(b"\0").decode("ascii", "replace")] = (ptype, subtype, offset, size)
    if not out:
        fail("partitions.bin has no entries")
    return out


def layout(bins):
    """(app offset, app slot size, filesystem offset, filesystem size)."""
    parts = partitions(bins)
    apps = sorted((v for v in parts.values() if v[0] == 0x00), key=lambda v: v[2])  # app partitions, lowest first
    fs = [v for v in parts.values() if v[0] == 0x01 and v[1] in (0x82, 0x83)]        # data spiffs / littlefs
    if not apps or not fs:
        fail("partitions.bin has no app or no filesystem partition: %r" % parts)
    return apps[0][2], apps[0][3], fs[0][2], fs[0][3]


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def cmd_factory(args):
    bins = args.bins
    app_off, app_size, fs_off, fs_size = layout(bins)
    pieces = [
        (BOOTLOADER_OFFSET, "bootloader.bin", PARTITION_TABLE_OFFSET),
        (PARTITION_TABLE_OFFSET, "partitions.bin", 0x1000),
        (app_off, "firmware.bin", app_size),
        (fs_off, "littlefs.bin", fs_size),
    ]
    image = bytearray()
    for off, name, room in pieces:
        data = open(os.path.join(bins, name), "rb").read()
        if len(data) > room:
            fail("%s is %d bytes, more than the %d bytes at 0x%X" % (name, len(data), room, off))
        if len(image) > off:
            fail("%s at 0x%X overlaps the previous piece" % (name, off))
        image += b"\xff" * (off - len(image))  # erased flash between the pieces
        image += data
    out = os.path.join(bins, FACTORY_NAME)
    open(out, "wb").write(image)
    print("%s: %d bytes (bootloader 0x%X, partition table 0x%X, app 0x%X, web UI 0x%X)"
          % (out, len(image), BOOTLOADER_OFFSET, PARTITION_TABLE_OFFSET, app_off, fs_off))


def cmd_check(_args):
    fw, fs = firmware_version(), webui_version()
    if fw != fs:
        fail("firmware is %s but data/version.json says %s - they must match (the OTA page checks)" % (fw, fs))
    entry = changelog_entry(fw)
    if entry is None:
        fail("CHANGELOG-GEN5.md has no '## %s' section (its text becomes the OTA release notes)" % fw)
    print("version %s, %s, %s: %s" % (fw, entry[1], entry[0], entry[2][:100]))
    return fw, entry


def set_output(**kv):
    path = os.environ.get("GITHUB_OUTPUT")
    if path:
        with open(path, "a", encoding="utf-8") as f:
            for k, v in kv.items():
                f.write("%s=%s\n" % (k, v))


def cmd_publish(args):
    version, (date, channel, notes) = cmd_check(args)
    bins, ota = args.bins, args.ota_dir
    os.makedirs(ota, exist_ok=True)
    folder = os.path.join(ota, "V" + version)
    if os.path.exists(folder):
        print("V%s is already published - nothing to do (bump FW_VERSION to make a new release)" % version)
        set_output(published="false", version=version)
        return

    _app_off, app_size, _fs_off, fs_size = layout(bins)
    fw_bin, fs_bin = os.path.join(bins, "firmware.bin"), os.path.join(bins, "littlefs.bin")
    if os.path.getsize(fw_bin) > app_size:
        fail("firmware.bin (%d bytes) doesn't fit the %d-byte app slot" % (os.path.getsize(fw_bin), app_size))
    if os.path.getsize(fs_bin) > fs_size:
        fail("littlefs.bin (%d bytes) doesn't fit the %d-byte web UI partition" % (os.path.getsize(fs_bin), fs_size))
    if not os.path.exists(os.path.join(bins, FACTORY_NAME)):
        cmd_factory(args)

    os.makedirs(folder)
    for name in ("firmware.bin", "littlefs.bin", FACTORY_NAME):
        shutil.copyfile(os.path.join(bins, name), os.path.join(folder, name))

    def info(name):
        p = os.path.join(folder, name)
        return {"path": "V%s/%s" % (version, name), "size": os.path.getsize(p), "sha256": sha256(p)}

    entry = {
        "version": version,
        "channel": channel,
        "date": date,
        "ota": True,
        "notes": notes,
        "firmware": info("firmware.bin"),
        "filesystem": info("littlefs.bin"),
        "full_flash": info(FACTORY_NAME),  # not used by the OTA page: the one-file USB flash image
    }
    if args.commit:
        entry["commit"] = args.commit

    index_path = os.path.join(ota, "releases.json")
    index = {"product": "OpenHaldex-C6", "edition": "Gen5", "releases": []}
    if os.path.exists(index_path):
        index = json.load(open(index_path, encoding="utf-8"))
    releases = [r for r in index.get("releases", []) if r.get("version") != version] + [entry]

    def key(r):
        return [int(p) if p.isdigit() else 0 for p in str(r.get("version", "0")).split(".")]
    releases.sort(key=key, reverse=True)
    stable = [r for r in releases if r.get("ota") and r.get("channel") != "beta"]
    index["releases"] = releases
    index["latest"] = (stable or releases)[0]["version"]
    with open(index_path, "w", encoding="utf-8") as f:
        json.dump(index, f, indent=2)
        f.write("\n")

    readme = os.path.join(os.path.dirname(os.path.abspath(ota)), "README.md")
    if not os.path.exists(readme):
        with open(readme, "w", encoding="utf-8") as f:
            f.write("# OpenHaldex Gen5 edition - OTA releases\n\n"
                    "Written by the cloud build (`tools/gen5_release.py` on the `gen5` branch); not edited by hand.\n"
                    "The OTA page on the controller reads `Releases/releases.json` and the `V<version>` folders.\n\n"
                    "`full-flash-0x0.bin` in each folder is the whole flash in one file, for a new board:\n"
                    "flash it at address 0x0 (for example with https://espressif.github.io/esptool-js/).\n")
    print("published V%s (%s): %s" % (version, channel, ", ".join("%s %d B" % (k, entry[k]["size"])
                                                                 for k in ("firmware", "filesystem", "full_flash"))))
    set_output(published="true", version=version)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    f = sub.add_parser("factory")
    f.add_argument("--bins", required=True)
    sub.add_parser("check")
    p = sub.add_parser("publish")
    p.add_argument("--bins", required=True)
    p.add_argument("--ota-dir", required=True)
    p.add_argument("--commit", default="")
    args = ap.parse_args()
    {"factory": cmd_factory, "check": cmd_check, "publish": cmd_publish}[args.cmd](args)


if __name__ == "__main__":
    main()
