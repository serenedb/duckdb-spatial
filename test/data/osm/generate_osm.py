#!/usr/bin/env python3
# Writes small.osm.pbf: an OSMHeader block and one OSMData block with dense nodes, a plain node, a way and a
# relation, encoded by hand from osmformat.proto and fileformat.proto so the reader is checked against the format.
import os
import struct
import zlib


def varint(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def zigzag(value):
    return (value << 1) ^ (value >> 63)


def key(tag, wire_type):
    return varint((tag << 3) | wire_type)


def uint(tag, value):
    return key(tag, 0) + varint(value)


def sint(tag, value):
    return key(tag, 0) + varint(zigzag(value))


def nested(tag, body):
    return key(tag, 2) + varint(len(body)) + body


def string(tag, text):
    return nested(tag, text.encode())


def packed(tag, values, encode=varint):
    return nested(tag, b"".join(encode(v) for v in values))


def deltas(values):
    previous = 0
    out = []
    for value in values:
        out.append(value - previous)
        previous = value
    return out


def packed_sint(tag, values):
    return packed(tag, values, lambda v: varint(zigzag(v)))


def blob(kind, payload, claimed_extra=0):
    compressed = zlib.compress(payload)
    body = uint(2, len(payload) + claimed_extra) + nested(3, compressed)
    header = string(1, kind) + uint(3, len(body))
    return struct.pack(">i", len(header)) + header + body


STRINGS = ["", "highway", "residential", "name", "Main", "amenity", "cafe", "inner", "type", "multipolygon"]


def index(text):
    return STRINGS.index(text)


def main():
    header_block = string(4, "OsmSchema-V0.6") + string(4, "DenseNodes")

    dense = (
        packed_sint(1, deltas([1, 2, 3]))
        + packed_sint(8, deltas([520000000, 520010000, 520020000]))
        + packed_sint(9, deltas([40000000, 40010000, 40020000]))
        + packed(10, [index("amenity"), index("cafe"), 0, 0, 0])
    )
    node = (
        sint(1, 10) + packed(2, [index("name")]) + packed(3, [index("Main")]) + sint(8, 520030000) + sint(9, 40030000)
    )
    way = (
        uint(1, 100)
        + packed(2, [index("highway"), index("name")])
        + packed(3, [index("residential"), index("Main")])
        + packed_sint(8, deltas([1, 2, 3]))
    )
    relation = (
        uint(1, 200)
        + packed(2, [index("type")])
        + packed(3, [index("multipolygon")])
        + packed(8, [index("inner"), index("")])
        + packed_sint(9, deltas([100, 10]))
        + packed(10, [1, 0])
    )
    group = nested(2, dense) + nested(1, node) + nested(3, way) + nested(4, relation)
    string_table = b"".join(string(1, text) for text in STRINGS)
    data_block = nested(1, string_table) + nested(2, group)

    directory = os.path.dirname(os.path.abspath(__file__))
    with open(os.path.join(directory, "small.osm.pbf"), "wb") as f:
        f.write(blob("OSMHeader", header_block) + blob("OSMData", data_block))
    with open(os.path.join(directory, "wrong_raw_size.osm.pbf"), "wb") as f:
        f.write(blob("OSMHeader", header_block) + blob("OSMData", data_block, 1))


if __name__ == "__main__":
    main()
