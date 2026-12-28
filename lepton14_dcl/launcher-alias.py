"""Prints the activity-alias an APK is launched by, if it has one.

Valve's apk-info-extractor only looks at activity elements, but Android also accepts an
activity-alias as an app's launcher entry, and starts it by its own name.
"""

import struct
import sys
import zipfile

STRING_POOL, RESOURCE_MAP, START, END = 0x0001, 0x0180, 0x0102, 0x0103
TYPE_STRING, TYPE_BOOLEAN = 0x03, 0x12
# Android reads attributes by resource id; shrunk APKs can leave their names out.
ATTRIBUTES = {0x01010003: "name", 0x0101000E: "enabled"}


def strings(data, start):
    count, _, flags, base = struct.unpack_from("<4I", data, start + 8)
    header = struct.unpack_from("<H", data, start + 2)[0]
    found = []
    for offset in struct.unpack_from(f"<{count}I", data, start + header):
        at = start + base + offset
        if flags & 0x100:
            at += 2 if data[at] & 0x80 else 1
            size = data[at]
            at += 1
            if size & 0x80:
                size = (size & 0x7F) << 8 | data[at]
                at += 1
            found.append(data[at : at + size].decode("utf-8", "replace"))
        else:
            size = struct.unpack_from("<H", data, at)[0]
            at += 2
            if size & 0x8000:
                size = (size & 0x7FFF) << 16 | struct.unpack_from("<H", data, at)[0]
                at += 2
            found.append(data[at : at + size * 2].decode("utf-16-le", "replace"))
    return found


def elements(data):
    """Yields (tag, attributes) at each element's start and (tag, None) at its end."""
    pool, ids = [], ()
    at = struct.unpack_from("<H", data, 2)[0]
    while at + 8 <= len(data):
        kind, header, size = struct.unpack_from("<HHI", data, at)
        if size < 8:
            raise ValueError("bad chunk size")
        if kind == STRING_POOL:
            pool = strings(data, at)
        elif kind == RESOURCE_MAP:
            ids = struct.unpack_from(f"<{(size - header) // 4}I", data, at + header)
        elif kind == END:
            yield pool[struct.unpack_from("<I", data, at + 20)[0]], None
        elif kind == START:
            tag, first, width, count = struct.unpack_from("<IHHH", data, at + 20)
            values = {}
            for i in range(count):
                _, key, _, _, _, value_type, value = struct.unpack_from(
                    "<IIIHBBI", data, at + 16 + first + i * width
                )
                name = ATTRIBUTES.get(ids[key]) if key < len(ids) else pool[key]
                if value_type == TYPE_STRING:
                    value = pool[value]
                elif value_type == TYPE_BOOLEAN:
                    value = value != 0
                values[name] = value
            yield pool[tag], values
        at += size


def launcher_alias(data):
    package, alias, filters = "", None, set()
    for tag, values in elements(data):
        if tag == "manifest" and values is not None:
            package = values.get("package", "")
        elif tag == "activity-alias":
            alias = values
        elif alias is None:
            continue
        elif tag == "intent-filter":
            if values is None and filters >= {
                "android.intent.action.MAIN",
                "android.intent.category.LAUNCHER",
            }:
                # Apps ship switched-off aliases for their other icons.
                if alias.get("enabled") is not False and alias.get("name"):
                    name = alias["name"]
                    if name.startswith("."):
                        return package + name
                    return name if "." in name else f"{package}.{name}"
            filters = set()
        elif tag in ("action", "category") and values is not None:
            filters.add(values.get("name"))
    return None


if __name__ == "__main__":
    with zipfile.ZipFile(sys.argv[1]) as apk:
        found = launcher_alias(apk.read("AndroidManifest.xml"))
    if found:
        print(found)
