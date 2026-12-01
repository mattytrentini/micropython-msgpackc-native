# msgpackc as a loadable MicroPython module

This prototype ports the buffer codec from [Tangerino's `msgpackc`][upstream]
to a native `msgpackc.mpy`. It answers [jonnor's question][discussion]: can
users import the C codec without replacing their firmware? Yes, on the
unmodified MicroPython v1.29.0 Unix standard port (Linux x86-64). Other ports
and architectures have not been tested.

## Build and try it

Use a MicroPython [v1.29.0 source tree][release], GNU Make,
`x86_64-linux-gnu-gcc`, and Python 3 with `pyelftools` installed. From this
repository, with the stock Unix `micropython` executable on your `PATH`:

```sh
export MPY_DIR=/path/to/micropython-1.29.0
make
MICROPYPATH="$PWD" micropython -c 'import msgpackc; print(msgpackc.loads(msgpackc.dumps({"ok": True})))'
```

The example prints `{'ok': True}`. To use the module elsewhere, put the
resulting `msgpackc.mpy` on MicroPython's `sys.path` and `import msgpackc`.
Run `make test`, or `make test MICROPYTHON=/path/to/micropython` to select the
interpreter explicitly. The tests cover the integer and container-size
boundaries, malformed inputs, and codec options. The prototype also passed
262 non-extension checks from the [MessagePack test suite][suite].

## What works

- `dumps(obj, *, force_float_precision=...)` encodes built-in scalars, strings,
  bytes, bytearrays, lists, tuples, dicts, and `OrderedDict`. The integer range
  is `-2**63` through `2**64 - 1`; floats default to double precision.
- `loads(data, *, use_tuple=False, use_ordered_dict=False,
  allow_invalid_utf8=False)` decodes the first object from a bytes-like buffer
  and ignores trailing bytes. Nesting is limited to 32 containers.

This is **not** a drop-in replacement for the upstream module. It does not
implement `dump`, `load`, `Unpacker`, `ALoader`, extension types, or packing
subclasses of the supported types.

## Native `.mpy` vs. a firmware-linked C module

Both approaches run C as machine code. Here, *native module* means a
[dynamically loadable `.mpy`][natmod], and *C module* means a
[firmware-linked user C module][cmodules] (`USER_C_MODULES`), as used upstream.

| Trade-off | Loadable native `.mpy` | Firmware-linked C module |
| --- | --- | --- |
| Installation | Copy or update the file independently on compatible stock firmware. No reflash. | Build and flash firmware with the module included. The module is then available without a filesystem install. |
| Compatibility | Distribute a binary for each supported native architecture and compatible `.mpy` version, sub-version, and target flags. The firmware must support loading native code. | Rebuild from source for each target firmware. No native `.mpy` compatibility matrix for users. |
| Runtime API | Can call only the firmware's exported native runtime API. Missing helpers need a workaround or an API addition; the latter requires new firmware. | Can use MicroPython's internal C APIs directly. Those APIs can change between firmware releases. |
| Memory and performance | Import loads and relocates native code; memory placement is port-dependent. This codec also copies its encoder buffer into the returned `bytes` because the native API has no ownership-transfer constructor. | No filesystem load or runtime relocation for the module. The upstream codec hands its encoder buffer to `bytes` without copying it. |

Use the native build when installing on stock firmware is the priority. If
you already control the firmware and need full `msgpackc` compatibility or
want to avoid that extra output copy, use the upstream C module. Upstream
benchmarks apply to the firmware-linked build, not this prototype.

## License

[MIT](LICENSE). The codec is derived from Carlos Tangerino's `msgpackc` v1.0.0.

[upstream]: https://github.com/Tangerino/micropython-msgpackc
[discussion]: https://github.com/orgs/micropython/discussions/19787#discussioncomment-20002616
[release]: https://github.com/micropython/micropython/releases/tag/v1.29.0
[suite]: https://github.com/kawanet/msgpack-test-suite
[natmod]: https://docs.micropython.org/en/latest/develop/natmod.html
[cmodules]: https://docs.micropython.org/en/latest/develop/cmodules.html
