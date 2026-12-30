#!/usr/bin/env python3
"""Makes another copy of a core that is linked into a WebAssembly program.

    linked_core_copy.py <core.o> <prefix> <copy.o>

A libretro core keeps its console in global variables, so one core linked
into a program is one console. On the desktop each more console of the link
cable loads a copy of the core's file; the browser build has no files to load
(libretro_linked_core.h). There the program links the core once per console,
and every copy but the first has <prefix> before each name it defines
(console2_retro_run, console2_GBARun...), so the copies share no function and
no variable. What the core uses from outside (libc, libm) keeps its name.

<core.o> is the whole core as one WebAssembly object:

    wasm-ld -r --whole-archive <core>.a -o <core.o>

One object, so a name the core defines is never also one it looks for
outside, and only the object's symbol table changes: a "linking" section, as
described in WebAssembly's tool-conventions, Linking.md. llvm-objcopy can't
rename symbols in WebAssembly objects.
"""

import sys

CUSTOM_SECTION = 0
LINKING_VERSION = 2

# The linking section's parts that hold names.
COMDAT_INFO = 7
SYMBOL_TABLE = 8

SYMBOL_FUNCTION = 0
SYMBOL_DATA = 1
SYMBOL_GLOBAL = 2
SYMBOL_SECTION = 3
SYMBOL_TAG = 4
SYMBOL_TABLE_KIND = 5

FLAG_UNDEFINED = 0x10
FLAG_EXPLICIT_NAME = 0x40


class CopyError(Exception):
    pass


class Reader:
    """Reads the integers and names a WebAssembly file is made of."""

    def __init__(self, data):
        self.data = data
        self.at = 0

    def left(self):
        return len(self.data) - self.at

    def take(self, count):
        if count > self.left():
            raise CopyError("the file ends in the middle of something")
        taken = self.data[self.at:self.at + count]
        self.at += count
        return taken

    def byte(self):
        return self.take(1)[0]

    def number(self):
        value = 0
        shift = 0
        while True:
            part = self.byte()
            value |= (part & 0x7F) << shift
            shift += 7
            if part & 0x80 == 0:
                return value

    def name(self):
        return self.take(self.number())


def number_bytes(value):
    out = bytearray()
    while True:
        part = value & 0x7F
        value >>= 7
        if value == 0:
            out.append(part)
            return bytes(out)
        out.append(part | 0x80)


def name_bytes(name):
    return number_bytes(len(name)) + name


def renamed_symbols(data, prefix):
    """The symbol table with `prefix` before every defined name, and how many."""
    reader = Reader(data)
    count = reader.number()
    out = bytearray(number_bytes(count))
    renamed = 0
    for _ in range(count):
        kind = reader.byte()
        flags = reader.number()
        out.append(kind)
        out += number_bytes(flags)
        defined = flags & FLAG_UNDEFINED == 0
        if kind == SYMBOL_SECTION:
            out += number_bytes(reader.number())
            continue
        if kind == SYMBOL_DATA:
            name = reader.name()
        elif kind in (SYMBOL_FUNCTION, SYMBOL_GLOBAL, SYMBOL_TAG, SYMBOL_TABLE_KIND):
            out += number_bytes(reader.number())
            if not defined and flags & FLAG_EXPLICIT_NAME == 0:
                continue   # its name is its import's
            name = reader.name()
        else:
            raise CopyError(f"a symbol of a kind this doesn't know ({kind})")
        if defined:
            if name.startswith(b"__em_"):
                raise CopyError(f"{name.decode()}: JavaScript in the core, which can't be copied")
            name = prefix + name
            renamed += 1
        out += name_bytes(name)
        if kind == SYMBOL_DATA and defined:
            for _ in range(3):   # segment, offset, size
                out += number_bytes(reader.number())
    if reader.left() != 0:
        raise CopyError("bytes left after the symbol table")
    return bytes(out), renamed


def renamed_comdats(data, prefix):
    """The COMDAT groups (C++'s inline functions) with `prefix` before their
    names: the linker keeps one group of each name, so a copy's would go."""
    reader = Reader(data)
    count = reader.number()
    out = bytearray(number_bytes(count))
    for _ in range(count):
        out += name_bytes(prefix + reader.name())
        out += number_bytes(reader.number())   # flags
        entries = reader.number()
        out += number_bytes(entries)
        for _ in range(entries):
            out.append(reader.byte())
            out += number_bytes(reader.number())
    if reader.left() != 0:
        raise CopyError("bytes left after the COMDAT groups")
    return bytes(out)


def renamed_linking(data, prefix):
    reader = Reader(data)
    version = reader.number()
    if version != LINKING_VERSION:
        raise CopyError(f"its linking section is version {version}, not {LINKING_VERSION}")
    out = bytearray(number_bytes(version))
    renamed = 0
    while reader.left() > 0:
        kind = reader.byte()
        part = reader.take(reader.number())
        if kind == SYMBOL_TABLE:
            part, renamed = renamed_symbols(part, prefix)
        elif kind == COMDAT_INFO:
            part = renamed_comdats(part, prefix)
        out.append(kind)
        out += number_bytes(len(part))
        out += part
    return bytes(out), renamed


def renamed_object(data, prefix):
    """The object with every name it defines renamed, and how many there were."""
    if data[:8] != b"\0asm\x01\0\0\0":
        raise CopyError("not a WebAssembly object (built with -flto?)")
    reader = Reader(data)
    out = bytearray(reader.take(8))
    renamed = 0
    while reader.left() > 0:
        kind = reader.byte()
        section = reader.take(reader.number())
        if kind == CUSTOM_SECTION:
            inside = Reader(section)
            name = inside.name()
            if name == b"linking":
                linking, renamed = renamed_linking(inside.take(inside.left()), prefix)
                section = name_bytes(name) + linking
        out.append(kind)
        out += number_bytes(len(section))
        out += section
    if renamed == 0:
        raise CopyError("it defines no names (not made with wasm-ld -r?)")
    return bytes(out), renamed


def main(arguments):
    if len(arguments) != 4:
        print(f"usage: {arguments[0]} <core.o> <prefix> <copy.o>", file=sys.stderr)
        return 2
    source, prefix, destination = arguments[1:]
    with open(source, "rb") as file:
        data = file.read()
    try:
        copy, renamed = renamed_object(data, prefix.encode())
    except CopyError as error:
        print(f"linked_core_copy.py: {source}: {error}", file=sys.stderr)
        return 1
    with open(destination, "wb") as file:
        file.write(copy)
    print(f"linked_core_copy.py: {destination}: {renamed} names with {prefix}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
