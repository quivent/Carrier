```text
   ██████╗ █████╗ ██████╗ ██████╗ ██╗███████╗██████╗
  ██╔════╝██╔══██╗██╔══██╗██╔══██╗██║██╔════╝██╔══██╗
  ██║     ███████║██████╔╝██████╔╝██║█████╗  ██████╔╝
  ██║     ██╔══██║██╔══██╗██╔══██╗██║██╔══╝  ██╔══██╗
  ╚██████╗██║  ██║██║  ██║██║  ██║██║███████╗██║  ██║
   ╚═════╝╚═╝  ╚═╝╚═╝  ╚═╝╚═╝  ╚═╝╚═╝╚══════╝╚═╝  ╚═╝
   ~120 KB native webview host · C / Obj-C + JavaScript
```

# Carrier

Carrier is a minimal cross-platform desktop host that puts native OS windows, multi-webview layouts, and an in-process `carrier://` scheme handler under a plain JavaScript shell — with no Rust toolchain, no Chromium bundle, and no loopback sockets required between page and service.

## Architecture

```text
  ┌───────────────────────────────────────────────────────────┐
  │  Native Host  (carrier.m · carrier-linux.c · carrier.c)   │
  │  OS Window  ·  Native WebViews  ·  JS Engine  ·  Menus    │
  └──────────────┬─────────────────────────────┬──────────────┘
                 │ carrier:// (in-process)     │ carrierSend /
                 ▼                             │ carrierMessage
  ┌──────────────────────────────┐             ▼
  │  JS Shell  (shell/*.mjs)     │◄───────────────────────────┐
  │  carrierRequest()            │                            │
  │  Routes /api/* → Valence     │   WebView Pages            │
  │  Serves public/* from disk   │   HTML / CSS / ES Modules  │
  └──────────────────────────────┘────────────────────────────┘
```

| Platform | Native Host | WebView Engine | Size |
|---|---|---|---|
| **macOS** | `native/carrier.m` (Objective-C) | `WKWebView` + JavaScriptCore | ~120 KB `.app` |
| **Linux** | `native/carrier-linux.c` (C) | GTK + WebKitGTK | single C file |
| **Windows** | `native/windows/carrier.c` (C) | Win32 + WebView2 | single C file |

## Primitives

The native layer exposes a small set of globals to the JavaScript shell:

- **Windows & views:** `carrierWindow(options)`, `carrierView(windowId, url, frame)`, `carrierLoad(viewId, url)`, `carrierFrame(viewId, rect)`
- **Messaging & lifecycle:** `carrierSend(viewId, message)`, `carrierQuit(code)`
- **Shell callbacks:**
  - `carrierRequest({ view, method, url, headers, body })` — answers every `carrier://` request in-process (HTML, assets, `/api/*`)
  - `carrierMessage(viewId, message)` — receives messages posted from webviews

## Repository Layout

```text
native/
  carrier.m              macOS AppKit / WKWebView / JSC host
  carrier-linux.c        Linux GTK / WebKitGTK host
  windows/carrier.c      Windows Win32 / WebView2 host
  carrier.entitlements   macOS hardened-runtime JIT entitlement
  build-windows.mjs      x64 Windows cross-build script (Valence JS)
shell/
  bench.mjs              Reference shell mounting an in-process service
bench/
  service.mjs            Sample Valence-compatible route module
  public/index.html      Page-to-service latency microbenchmark
  loop.mjs               Loopback HTTP harness for A/B comparison
build.mjs                macOS assembler, signer, and notarizer (exportable)
build-tools.json         Declared host tool paths
```

## Building

### macOS

Assemble a standalone `.app` from any shell entry point:

```sh
# Build with the reference bench shell
valence-stdio --source build.mjs carrier ./build ./shell/bench.mjs
```

Environment overrides: `CARRIER_NAME`, `CARRIER_ID`, `CARRIER_ICON`, `CARRIER_DATA_DIR`, `CARRIER_NOTARY_PROFILE`.

App-specific build scripts can import `{ assemble, sign, notarize, program }` directly from `build.mjs`.

### Windows (cross-compiled from macOS)

```sh
valence native/build-windows.mjs ./build/win ./shell/bench.mjs
```

### Benchmark (`bench/`)

`bench/` times the exact same `service.mjs` (`/api/ping` and 196 KB `/api/bytes`) in-process over `carrier://bench/` versus loopback HTTP so you can measure the page-to-service crossing directly.

## Notes

- **WebGPU on macOS:** `native/carrier.m` enables WebKit's WebGPU feature flag for direct-distributed macOS apps. Guard that call if targeting the Mac App Store.
- **No browser globals in the shell:** The macOS shell runs in plain JavaScriptCore (not a DOM), so `build.mjs` rejects shells that reference `URL`, `URLSearchParams`, `document`, `localStorage`, or `sessionStorage`.
