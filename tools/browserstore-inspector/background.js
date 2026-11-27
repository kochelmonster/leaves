async function pageDiscover() {
  try {
    const names = [];
    for (const info of await indexedDB.databases()) {
      if (!info.name) continue;
      const db = await new Promise((resolve, reject) => {
        const req = indexedDB.open(info.name);
        req.onupgradeneeded = () => req.transaction.abort();
        req.onsuccess = () => resolve(req.result);
        req.onerror = () => reject(req.error);
      });
      try {
        if (!db.objectStoreNames.contains('FILE_DATA')) continue;
        const head = await new Promise((resolve, reject) => {
          const req = db.transaction('FILE_DATA').objectStore('FILE_DATA').get('area_0');
          req.onsuccess = () => resolve(req.result);
          req.onerror = () => reject(req.error);
        });
        const bytes = head instanceof ArrayBuffer ? new Uint8Array(head)
          : ArrayBuffer.isView(head)
            ? new Uint8Array(head.buffer, head.byteOffset, head.byteLength) : null;
        if (bytes && new TextDecoder().decode(bytes.subarray(0, 24))
          .startsWith('leaves-browserstore\0')) names.push(info.name);
      } finally {
        db.close();
      }
    }
    return { ok: true, data: names };
  } catch (error) {
    return { ok: false, error: String(error.message || error) };
  }
}

// IndexedDB stores whole areas, but only the requested range crosses the
// extension boundary. Multi-area values are owned by an earlier aligned key.
async function pageReadRange(name, offset, size, areaStart) {
  try {
    if (!Number.isSafeInteger(offset) || offset < 0 ||
        !Number.isSafeInteger(size) || size < 0 || size > 4 * 1024 * 1024) {
      throw new Error('Invalid inspector storage range');
    }
    if (areaStart != null &&
        (!Number.isSafeInteger(areaStart) || areaStart < 0 ||
         areaStart > offset || areaStart % (256 * 1024) !== 0)) {
      throw new Error('Invalid inspector area start');
    }
    const db = await new Promise((resolve, reject) => {
      const req = indexedDB.open(name);
      req.onupgradeneeded = () => req.transaction.abort();
      req.onsuccess = () => resolve(req.result);
      req.onerror = () => reject(req.error);
    });
    try {
      const alignment = 256 * 1024;
      for (let start = areaStart ?? offset - offset % alignment;
           start >= 0; start -= alignment) {
        const value = await new Promise((resolve, reject) => {
          const req = db.transaction('FILE_DATA').objectStore('FILE_DATA').get(`area_${start}`);
          req.onsuccess = () => resolve(req.result);
          req.onerror = () => reject(req.error);
        });
        if (value === undefined) continue;
        const bytes = value instanceof ArrayBuffer ? new Uint8Array(value)
          : ArrayBuffer.isView(value)
            ? new Uint8Array(value.buffer, value.byteOffset, value.byteLength) : null;
        if (!bytes) throw new Error(`Invalid area_${start} value`);
        const within = offset - start;
        if (within >= bytes.length || within + size > bytes.length) {
          throw new Error(`Storage range at ${offset} is outside area_${start}`);
        }
        let binary = '';
        for (let i = within; i < within + size; i += 0x8000) {
          binary += String.fromCharCode.apply(
            null, bytes.subarray(i, Math.min(i + 0x8000, within + size))
          );
        }
        return { ok: true, data: { start, b64: btoa(binary) } };
      }
      throw new Error(`No stored area contains offset ${offset}`);
    } finally {
      db.close();
    }
  } catch (error) {
    return { ok: false, error: String(error.message || error) };
  }
}

const COMMANDS = {
  discover: { func: pageDiscover, args: () => [] },
  readRange: {
    func: pageReadRange,
    args: (a) => [a.name, a.offset, a.size, a.areaStart ?? null],
  },
};

chrome.runtime.onMessage.addListener((msg, _sender, sendResponse) => {
  const cmd = msg && COMMANDS[msg.cmd];
  if (!cmd) return;
  (async () => {
    try {
      const res = await chrome.scripting.executeScript({
        target: { tabId: msg.tabId },
        func: cmd.func,
        args: cmd.args(msg.args || {}),
      });
      const result = res[0]?.result;
      if (!result?.ok) throw new Error(result?.error || 'No result from inspected page');
      sendResponse({ ok: true, result: result.data });
    } catch (error) {
      sendResponse({ ok: false, error: String(error.message || error) });
    }
  })();
  return true;
});
