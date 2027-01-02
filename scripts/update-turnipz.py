#!/usr/bin/env python3
"""Lists a TurnipZ release in lepton14_dcl/tested-drivers.json as the one this version was tested with.

Usage: scripts/update-turnipz.py [version]   (the listed one without an argument, which is how CI checks the file)

TurnipZ is built for Android 11, and Mesa then hides VK_KHR_map_memory2, which apps need for the placed memory maps
that TurnipZ does offer. Without them an emulator shares all its memory through files, which makes each submission to
the GPU six times as slow. The driver has the code, so Decky Compat Loader turns the entry on in its copy.
"""
import hashlib
import io
import json
import struct
import sys
import urllib.request
import zipfile
from pathlib import Path

LIST = Path(__file__).resolve().parent.parent / "lepton14_dcl" / "tested-drivers.json"
REPO = "https://github.com/AlexSanz0902/turnip-sd865-z"
HIDDEN, NEEDS = b"VK_KHR_map_memory2", b"VK_EXT_map_memory_placed"
ENTRY = 260  # VkExtensionProperties: a name of 256 bytes and a version


def symbols(elf, wanted):
    """{name: (offset in the file, size)} of an ELF64 library's symbols"""
    start, count = struct.unpack_from("<Q", elf, 0x28)[0], struct.unpack_from("<H", elf, 0x3C)[0]
    sections = [struct.unpack_from("<IIQQQQIIQQ", elf, start + 64 * i) for i in range(count)]
    found = {}
    for section in sections:
        if section[1] not in (2, 11):  # SHT_SYMTAB, SHT_DYNSYM
            continue
        names = sections[section[6]][4]
        for at in range(section[4], section[4] + section[5], 24):
            name, _, _, index, address, size = struct.unpack_from("<IBBHQQ", elf, at)
            text = elf[names + name:elf.index(b"\0", names + name)].decode()
            if text in wanted and 0 < index < count:
                found[text] = address - sections[index][3] + sections[index][4], size
    return found


def hidden_entry(library):
    """Where the driver says that Android may not see VK_KHR_map_memory2, or None when nothing has to change"""
    tables = symbols(library, {"vk_device_extensions", "vk_android_allowed_device_extensions"})
    if len(tables) != 2:
        sys.exit("The driver's extension tables weren't found. Look at how Mesa hides extensions now.")
    (names, size), (allowed, entries) = tables["vk_device_extensions"], tables["vk_android_allowed_device_extensions"]
    if size != entries * ENTRY:
        sys.exit("The driver's extension tables don't match each other.")
    listed = [library[names + i * ENTRY:names + i * ENTRY + 256].split(b"\0")[0] for i in range(entries)]
    hidden, needs = allowed + listed.index(HIDDEN), allowed + listed.index(NEEDS)
    return hidden if library[hidden] == 0 and library[needs] == 1 else None


def main():
    version = sys.argv[1].removeprefix("v") if len(sys.argv) > 1 else json.loads(LIST.read_text())[0]["version"]
    url = f"{REPO}/releases/download/v{version}/TurnipZ-{version}.zip"
    with urllib.request.urlopen(url, timeout=60) as response:
        archive = response.read()
    with zipfile.ZipFile(io.BytesIO(archive)) as files:
        name = json.loads(files.read("meta.json"))["libraryName"]
        library = bytearray(files.read(name))
    driver = {"id": "turnipz", "name": "TurnipZ", "version": version, "page": REPO, "url": url, "size": len(archive),
              "sha256": hashlib.sha256(archive).hexdigest(), "library": name}
    offset = hidden_entry(bytes(library))
    if offset is not None:
        library[offset] = 1
        driver["change"] = {"offset": offset, "from": 0, "to": 1}
    driver["library_sha256"] = hashlib.sha256(library).hexdigest()
    LIST.write_text(json.dumps([driver], indent=2) + "\n")
    print(f"TurnipZ {version}: {'one byte to change' if offset is not None else 'nothing to change'}")


main()
