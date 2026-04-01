# patternarium-transfer

Converts [Patternarium](https://patternarium.com) `.mtpreset` files into PO-32 Tonic acoustic transfer audio. Works as a CLI tool and as a web app (WebAssembly).

## What it does

Reads a Microtonic `.mtpreset` file and produces the DPSK-encoded audio signal that the PO-32 Tonic accepts over its microphone input — the same signal Microtonic itself transmits. Supports single patterns and full chained pattern sequences.

## Dependencies

- [libpo32](https://github.com/ericlewis/libpo32) — PO-32 protocol library (DPSK encoder/decoder)

Set `LIBPO32_DIR` to the path of the `core/` subdirectory inside that repo.

---

## CLI

### Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DLIBPO32_DIR=/path/to/libpo32/core
cmake --build build
```

Or via environment variable:

```bash
LIBPO32_DIR=/path/to/libpo32/core cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

### Usage

```bash
./build/po32_transfer <input.mtpreset> <output.wav>
```

Example:

```bash
./build/po32_transfer "My Preset.mtpreset" transfer.wav
```

### Transferring to the PO-32

1. Put the PO-32 into receive mode: hold **Write** and press **Sound** — the display shows `rEc`
2. Play `transfer.wav` through speakers near the PO-32's microphone at a loud, clear volume
3. The PO-32 confirms a successful transfer

---

## Web app

Paste `.mtpreset` contents into the browser and click **Play** — no file required on disk.

### Build

Requires [Emscripten](https://emscripten.org):

```bash
brew install emscripten
# or via emsdk — see build_wasm.sh header for instructions
```

```bash
LIBPO32_DIR=/path/to/libpo32/core ./build_wasm.sh
```

Outputs `web/po32_transfer.js` and `web/po32_transfer.wasm`.

### Serve

The page must be served over HTTP (Web Audio requires a secure context or localhost):

```bash
npx serve web/
# or
python3 -m http.server 8080 --directory web/
```

Open `http://localhost:8080`, paste a `.mtpreset` file's contents, and click **Play**.

---

## Pattern chain support

When a preset has chained patterns (`Chained: true`), all patterns in the chain are included in the transfer (matching Microtonic's own export behaviour). Single-pattern presets send only the active pattern.
