"""An independent reader for the write-ahead log.

Written from docs/persistence.md rather than from the C++ code, so that a mistake
shared by the server's writer and reader does not go unnoticed.
"""

import struct


def _make_table():
    table = []
    for i in range(256):
        for _ in range(8):
            i = (i >> 1) ^ (0x82F63B78 if i & 1 else 0)
        table.append(i)
    return table


_TABLE = _make_table()
_NO_DEADLINE = -(2**63)


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc = (crc >> 8) ^ _TABLE[(crc ^ byte) & 0xFF]
    return crc ^ 0xFFFFFFFF


def read_operations(data):
    """Returns the complete operations in the bytes of a log.

    Each is a list of ("set", key, value, deadline or None), ("expire", key,
    deadline) and ("erase", key, reason). An incomplete final record is ignored; any
    other flaw raises ValueError.
    """
    if len(data) < 16:
        return []
    magic, version, crc = struct.unpack_from("<8sII", data)
    if (magic, version, crc) != (b"QSILVWAL", 1, crc32c(data[:12])):
        raise ValueError("bad file header")
    operations = []
    offset = 16
    while len(data) - offset >= 20:
        size, payload_crc, sequence, header_crc = struct.unpack_from("<IIQI", data, offset)
        if header_crc != crc32c(data[offset:offset + 16]):
            raise ValueError(f"bad record header at {offset}")
        if sequence != len(operations) + 1:
            raise ValueError(f"unexpected sequence {sequence} at {offset}")
        payload = data[offset + 20:offset + 20 + size]
        if len(payload) < size:
            break
        if payload_crc != crc32c(payload):
            raise ValueError(f"bad payload at {offset}")
        operations.append(_read_changes(payload))
        offset += 20 + size
    return operations


def _read_changes(payload):
    changes = []
    at = 0
    while at < len(payload):
        kind = payload[at]
        if kind == 1:
            deadline, key_size, value_size = struct.unpack_from("<qII", payload, at + 1)
            at += 17
            key = payload[at:at + key_size]
            value = payload[at + key_size:at + key_size + value_size]
            at += key_size + value_size
            changes.append(("set", key, value, None if deadline == _NO_DEADLINE else deadline))
        elif kind == 2:
            deadline, key_size = struct.unpack_from("<qI", payload, at + 1)
            at += 13
            changes.append(("expire", payload[at:at + key_size], deadline))
            at += key_size
        elif kind == 3:
            reason, key_size = struct.unpack_from("<BI", payload, at + 1)
            at += 6
            changes.append(("erase", payload[at:at + key_size], reason))
            at += key_size
        else:
            raise ValueError(f"unknown change type {kind}")
    if at != len(payload) or not changes:
        raise ValueError("malformed payload")
    return changes


def replay(operations):
    """Returns the resulting {key: (value, deadline or None)}, ignoring the time."""
    state = {}
    for operation in operations:
        for change in operation:
            if change[0] == "set":
                state[change[1]] = change[2:]
            elif change[0] == "expire":
                state[change[1]] = (state[change[1]][0], change[2])
            else:
                del state[change[1]]
    return state
