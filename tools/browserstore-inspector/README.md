# Leaves BrowserStore Inspector

A Chrome DevTools extension to browse [leaves](../../README.md) `_BrowserStore`
databases of any web page for debugging.

## Installation

Build the generated assets first (requires an activated Emscripten SDK, CMake,
and Ninja). Run these commands from the repository root:

```sh
emcmake cmake -S . -B build-wasm -G Ninja -DLEAVES_ASYNC_BACKEND=JSPI
cmake --build build-wasm --target browserstore_inspector
```

The target builds the inspector's independent WASM module and places
`inspector.js` and `inspector.wasm` in this extension directory. Generated files
are ignored by Git. The inspector does not modify production bindings or headers.

1. Open `chrome://extensions`, enable **Developer mode**.
2. Click **Load unpacked** and select this directory
   (`tools/browserstore-inspector`).
3. Open DevTools (F12) on a page that uses leaves — a **Leaves** panel appears.

## Usage

- Click a store, then a database (regular and replication databases are supported).
- Scroll the virtual table to load more keys and values on demand.
- Enter a key prefix to filter the table; clear it to browse all keys.
- Click a row for a text/hex preview. Table previews show up to 200 bytes;
  details show up to 4096 bytes.
- Use **⟳ Refresh** to discard cached data and rescan.
- Click **Calculate statistics** for the whole database's item count, allocated
  size, area count, trie/leaf node counts, page sizes, and transaction count.
  Statistics require an explicit full traversal and ignore the prefix filter.

## Notes

- Inspection is read-only, but not an atomic snapshot. Pause application writes
  and let pending writes finish before inspecting.
- The inspector's WASM build must match the database format used by the page.
- The table count shows loaded keys, not the database's total item count.
- Storage areas are loaded on demand; inspecting a large value can still load
  its entire area into the cursor cache.
- Statistics count main-trie nodes, not replication hash/deletion trie nodes.
  Allocated size includes reserved space but excludes the store directory and
  separately allocated replication hash areas.
- For `file://` pages, enable **Allow access to file URLs** for the extension.
  Chrome-internal and Chrome Web Store pages cannot be inspected.
