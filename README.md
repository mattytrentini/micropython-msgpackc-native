# msgpackc as a loadable MicroPython module

This port of [Tangerino's `msgpackc` v1.0.0][upstream] ships as a native
`msgpackc.mpy`. It answers [jonnor's question][discussion]: users can import
the C codec without replacing their firmware. It targets unmodified
MicroPython v1.29.0 Unix standard (Linux x86-64); other ports and architectures
are not supported by this build.

## Build and try it

Use a MicroPython [v1.29.0 source tree][release] with its `mpy-cross` built,
GNU Make, `x86_64-linux-gnu-gcc`, and Python 3 with `pyelftools` installed. From this
repository, with the stock Unix `micropython` executable on your `PATH`:

```sh
export MPY_DIR=/path/to/micropython-1.29.0
make
MICROPYPATH="$PWD" micropython -c 'import msgpackc; print(msgpackc.loads(msgpackc.dumps({"ok": True})))'
```

The example prints `{'ok': True}`. To use the module elsewhere, put the
resulting `msgpackc.mpy` on MicroPython's `sys.path` and `import msgpackc`.
Run `make test`, or `make test MICROPYTHON=/path/to/micropython` to select the
interpreter explicitly. To check parity against the original tests, initialize
the test submodules in a `msgpackc` v1.0.0 checkout and run
`make test-upstream MSGPACKC_UPSTREAM=/path/to/micropython-msgpackc`.

## API compatibility

The public API and wire format are the same as in the upstream
[usage guide][usage]:

- `dumps` and `loads` for buffers; `dump` and `load` for streams. `load`
  consumes one object without reading into the next one.
- `Unpacker` for incremental input, with `next_raw()`, `reset()`, and an
  optional `max_buffer_size`. `ALoader` provides async iteration and an
  optional observer; its Python bytecode is included in `msgpackc.mpy`.
- `ext_serializable` for custom classes and built-in types, with the
  `custom`, `builtins`, and `packers` registries. Extensions receive the
  same keyword options as upstream. Built-in subclasses and named tuples
  also pack as their base types.
- The same public exceptions, options and constants. The integer range
  is `-2**63` through `2**64 - 1`; floats default to double precision on
  this build. Packing and decoding limit nesting to 32 containers.

If application code uses `import umsgpack`, install the optional
[`umsgpack/`](umsgpack) compatibility package next to `msgpackc.mpy`.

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
you control the firmware and want to avoid the extra copy or the runtime
code load, use the firmware-linked build. Upstream benchmarks apply to the
firmware-linked build, not the loadable one.

## License

[MIT](LICENSE). The codec is derived from Carlos Tangerino's `msgpackc` v1.0.0.

[upstream]: https://github.com/Tangerino/micropython-msgpackc
[usage]: https://github.com/Tangerino/micropython-msgpackc/blob/v1.0.0/docs/USAGE.md
[discussion]: https://github.com/orgs/micropython/discussions/19787#discussioncomment-20002616
[release]: https://github.com/micropython/micropython/releases/tag/v1.29.0
[natmod]: https://docs.micropython.org/en/latest/develop/natmod.html
[cmodules]: https://docs.micropython.org/en/latest/develop/cmodules.html
