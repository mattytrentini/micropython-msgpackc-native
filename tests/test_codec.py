from binascii import unhexlify
from collections import OrderedDict

import msgpackc as m


def raises(exc, func, *args, **kw):
    try:
        func(*args, **kw)
    except exc:
        return
    raise AssertionError("expected " + exc.__name__)


def wire(value, hex_data, **options):
    encoded = unhexlify(hex_data)
    assert m.dumps(value, **options) == encoded, (value, m.dumps(value), encoded)
    assert m.loads(encoded) == value, (value, m.loads(encoded))


for value, data in (
    (None, "c0"), (False, "c2"), (True, "c3"),
    (0, "00"), (127, "7f"), (128, "cc80"), (255, "ccff"), (256, "cd0100"),
    (65535, "cdffff"), (65536, "ce00010000"),
    (2**32 - 1, "ceffffffff"), (2**32, "cf0000000100000000"),
    (2**62 - 1, "cf3fffffffffffffff"), (2**62, "cf4000000000000000"),
    (2**63 - 1, "cf7fffffffffffffff"), (2**63, "cf8000000000000000"),
    (2**64 - 1, "cfffffffffffffffff"),
    (-1, "ff"), (-32, "e0"), (-33, "d0df"), (-128, "d080"), (-129, "d1ff7f"),
    (-32768, "d18000"), (-32769, "d2ffff7fff"),
    (-2**31, "d280000000"), (-2**31 - 1, "d3ffffffff7fffffff"),
    (-2**62, "d3c000000000000000"), (-2**62 - 1, "d3bfffffffffffffff"),
    (-2**63, "d38000000000000000"),
    (1.25, "cb3ff4000000000000"), (-0.0, "cb8000000000000000"),
    ("", "a0"), ("é🌲", "a6c3a9f09f8cb2"), (b"", "c400"), (b"\x00\xff", "c40200ff"),
    ([], "90"), ({}, "80"), ({"x": [1, None]}, "81a1789201c0"),
    ({(1, (2, 3)): False}, "819201920203c2"),
):
    wire(value, data)

for value in (-2**63 - 1, -2**64, -2**64 - 1, 2**64, 2**64 + 1, 2**128):
    raises(m.UnsupportedTypeException, m.dumps, value)

for n in (31, 32, 255, 256, 65535, 65536):
    for value, tags in (("x" * n, (0xd9, 0xda, 0xdb)), (b"x" * n, (0xc4, 0xc5, 0xc6))):
        encoded = m.dumps(value)
        if isinstance(value, str) and n < 32:
            assert encoded[0] == 0xa0 | n
        else:
            exponent = 0 if n <= 255 else 1 if n <= 65535 else 2
            width = 1 << exponent
            assert encoded[0] == tags[exponent]
            assert int.from_bytes(encoded[1:1 + width], "big") == n
        assert m.loads(encoded) == value

for n, array_tag, map_tag in ((15, 0x9f, 0x8f), (16, 0xdc, 0xde),
                              (65535, 0xdc, 0xde), (65536, 0xdd, 0xdf)):
    for value, tag in (([None] * n, array_tag), ({i: None for i in range(n)}, map_tag)):
        encoded = m.dumps(value)
        assert encoded[0] == tag
        assert m.loads(encoded) == value

wire(1.25, "ca3fa00000", force_float_precision="".join(("sin", "gle")))
wire(1.25, "cb3ff4000000000000", force_float_precision="double")
assert m.dumps(1, force_float_precision=None) == b"\x01"
raises(ValueError, m.dumps, [1.25], force_float_precision=None)
assert m.dumps(m.loads(unhexlify("cb8000000000000000"))) == unhexlify("cb8000000000000000")
assert m.loads(b"\x92\x90\x91\x01", use_tuple=True) == ((), (1,))
ordered = OrderedDict((("b", 0), ("a", (1, 2))))
encoded = unhexlify("82a16200a161920102")
assert m.dumps(ordered) == encoded
assert list(m.loads(encoded, use_ordered_dict=True, use_tuple=True).items()) == list(ordered.items())
assert m.dumps(bytearray(b"x")) == b"\xc4\x01x"
assert m.loads(memoryview(b"prefix\x01\x02")[6:]) == 1
assert m.loads(bytearray(b"\xc3")) is True
raises(TypeError, m.loads, "x")
raises(TypeError, m.dumps, 1, 2)
assert m.loads(b"\xc0", unknown=True) is None
assert m.dumps(None, unknown=True) == b"\xc0"
raises(m.PackException, m.dumps, {1, 2})
raises(m.UnsupportedTypeException, m.loads, b"\xd4\x01x")
raises(m.UnpackException, m.loads, b"\xc1")
raises(m.ReservedCodeException, m.loads, b"\xc1")
for data in ("8201000100", "820100c300", "82910100910100"):
    raises(m.DuplicateKeyException, m.loads, unhexlify(data))
    raises(m.DuplicateKeyException, m.loads, unhexlify(data), use_ordered_dict=True)
for data in ("818000", "81918000"):
    raises(m.UnhashableKeyException, m.loads, unhexlify(data))

# Match the stock runtime's UTF-8 structural checks.
for payload in ("ff", "80", "c241", "e24182", "efbfbf80", "f8908080", "e282"):
    raw = unhexlify(payload)
    encoded = bytes([0xa0 | len(raw)]) + raw
    raises(m.InvalidStringException, m.loads, encoded)
    assert m.loads(encoded, allow_invalid_utf8=True) == raw

for data in ("", "da00", "dbffffffff78", "c6ffffffff78", "ddffffffffc0", "dfffffffffc0c0"):
    raises(m.InsufficientDataException, m.loads, unhexlify(data))
encoded = m.dumps({"x": [2**64 - 1, "é", [True, b"x" * 128]]})
for end in range(len(encoded)):
    raises(m.InsufficientDataException, m.loads, encoded[:end])

nested = None
for _ in range(32):
    nested = [nested]
wire(nested, "91" * 32 + "c0")
raises(RuntimeError, m.dumps, [nested])
raises(RuntimeError, m.loads, b"\x91" * 33 + b"\xc0")
cycle = []
cycle.append(cycle)
raises(RuntimeError, m.dumps, cycle)

print("native codec tests passed")
