"""Rebuild the checked-in data from the two pinned npm archives. Never run by MSBuild."""
import hashlib
import json
from pathlib import Path
import re
import sys
import tarfile

vendor = Path(__file__).resolve().parents[3] / "third_party"
out = vendor / "joypixels-11.0.0"
out.mkdir(exist_ok=True)


def package(name, digest):
    archive = Path(sys.argv[1]) / (name + ".tgz")
    if hashlib.sha256(archive.read_bytes()).hexdigest() != digest:
        raise ValueError(f"Unexpected {name} archive")
    source = tarfile.open(archive)
    license_file = "emojione-2.2.7" if name == "emojione" else "joypixels-11.0.0"
    (vendor / "licenses" / (license_file + ".md")).write_bytes(source.extractfile("package/LICENSE.md").read())
    return source


with package("emoji-toolkit", "fb31f2e045c565a177812b2acd10ecc74dde894b7a4195a580a659dd93134cbc") as kit:
    data = json.load(kit.extractfile("package/emoji.json"))

with package("emojione", "5fe002738e6e276f49ac37783799d2feab99a6131fdedccfa56569d745449ae5") as old:
    png = {Path(m.name).stem: old.extractfile(m).read() for m in old
           if m.name.startswith("package/assets/png/") and m.name.endswith(".png")}

# Preserve existing spellings on collisions, including Rocket.Chat-specific aliases.
existing = set(re.findall(r'\{L"([^"]+)"', (vendor / "gemoji/aliases.inc").read_text(encoding="utf-8")))
aliases = {}
sprites = {}
with (out / "emojione-2.2.7.bin").open("wb") as blob:
    for key, entry in data.items():
        text = "".join(chr(int(c, 16)) for c in entry["code_points"]["fully_qualified"].split("-"))
        for name in [entry["shortname"], *entry["shortname_alternates"]]:
            name = name.strip(":")
            if name not in existing:
                aliases.setdefault(name, text)
        image = png.get(key, b"")
        sprites[text] = (key, blob.tell(), len(image))
        blob.write(image)

with (out / "aliases.inc").open("w", encoding="utf-8", newline="\n") as output:
    for name, text in sorted(aliases.items()):
        output.write(f'    {{L"{name}", L"{text}"}},\n')
with (out / "sprites.inc").open("w", encoding="utf-8", newline="\n") as output:
    for text in sorted(sprites, key=lambda s: s.encode("utf-16-be")):
        key, offset, size = sprites[text]
        output.write(f'    {{L"{text}", L"{key}", {offset}, {size}}},\n')
