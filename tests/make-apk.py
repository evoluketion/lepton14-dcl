"""Writes an APK holding only a binary AndroidManifest.xml, from indented lines on stdin."""

import struct
import sys
import zipfile

NONE = 0xFFFFFFFF
IDS = {"name": 0x01010003, "enabled": 0x0101000E}
pool = list(IDS)


def index(text):
    if text not in pool:
        pool.append(text)
    return pool.index(text)


def chunk(kind, header, body):
    return struct.pack("<HHI", kind, 8 + len(header), 8 + len(header) + len(body)) + header + body


def end(tag):
    return chunk(0x0103, struct.pack("<II", 1, NONE), struct.pack("<II", NONE, index(tag)))


body, stack = b"", []
for line in sys.stdin.read().splitlines():
    tag, *pairs = line.split()
    depth = len(line) - len(line.lstrip())
    while len(stack) > depth:
        body += end(stack.pop())
    stack.append(tag)
    attributes = b""
    for pair in pairs:
        key, value = pair.split("=", 1)
        if value in ("true", "false"):
            typed = (NONE, 8, 0, 0x12, NONE if value == "true" else 0)
        else:
            typed = (index(value), 8, 0, 0x03, index(value))
        attributes += struct.pack("<IIIHBBI", NONE, index(key), *typed)
    body += chunk(
        0x0102,
        struct.pack("<II", 1, NONE),
        struct.pack("<IIHHHHHH", NONE, index(tag), 20, 20, len(pairs), 0, 0, 0) + attributes,
    )
while stack:
    body += end(stack.pop())

offsets, text = [], b""
for item in pool:
    offsets.append(len(text))
    text += struct.pack("<H", len(item)) + item.encode("utf-16-le") + b"\0\0"
text += b"\0" * (-len(text) % 4)
table = struct.pack(f"<{len(offsets)}I", *offsets)
strings = chunk(0x0001, struct.pack("<5I", len(pool), 0, 0, 28 + len(table), 0), table + text)
resources = chunk(0x0180, b"", struct.pack(f"<{len(IDS)}I", *IDS.values()))
with zipfile.ZipFile(sys.argv[1], "w") as apk:
    apk.writestr("AndroidManifest.xml", chunk(0x0003, b"", strings + resources + body))
