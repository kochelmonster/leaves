import 'fake-indexeddb/auto';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import vm from 'node:vm';
import { seekPrefix, readPrefixPage } from '../../tools/browserstore-inspector/cursor-prefix.js';

const wasmDir = process.argv[2] || '../../build-wasm-asyncify/';
const { default: createModule } = await import(new URL(`${wasmDir}leaves.js`, import.meta.url));
const { default: createInspectorModule } = await import(new URL(`${wasmDir}inspector.js`, import.meta.url));
const source = await readFile(new URL('../../tools/browserstore-inspector/background.js', import.meta.url), 'utf8');
const context = vm.createContext({
  indexedDB, IDBKeyRange, ArrayBuffer, Uint8Array, TextDecoder, btoa,
  chrome: { runtime: { onMessage: { addListener() {} } } },
});
vm.runInContext(source, context);
const commands = vm.runInContext('COMMANDS', context);
const name = 'leaves-inspector-test';
const writer = await createModule();
assert.equal(writer.LeavesStore.createInspector, undefined, 'production bindings must not expose inspector APIs');
const store = await writer.LeavesStore.create(name, 32 * 1024 * 1024);
const db = await store.open('regular');
const cursor = db.createCursor();
for (let i = 0; i < 2000; i++) {
  await cursor.find(`key${String(i).padStart(4, '0')}`);
  await cursor.setValue('v'.repeat(1024));
}
await cursor.find('zz-large');
const largeValue = new Uint8Array(35 * 1024 * 1024);
largeValue.fill(251);
await cursor.setValueBytes(largeValue);
const binaryKey = new Uint8Array([255, 0, 254]);
await cursor.find(binaryKey);
await cursor.setValueBytes(new Uint8Array([1, 128, 255]));
await cursor.commit(false);
cursor.delete();
db.delete();
const replica = await store.openReplication('profile');
const rc = replica.createCursor();
await rc.find('alpha');
await rc.setValueBytes(new Uint8Array([0, 1, 2, 255]));
for (const key of ['alphabet', 'é', 'éclair', 'ê']) {
  await rc.find(key);
  await rc.setValue('prefix-test');
}
await rc.commit(false);
rc.delete();
replica.delete();
const empty = await store.open('empty');
empty.delete();
await store.close();
store.delete();

function request(req) {
  return new Promise((resolve, reject) => {
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error);
  });
}
const idb = await request(indexedDB.open(name));
const keys = await request(idb.transaction('FILE_DATA').objectStore('FILE_DATA').getAllKeys());
const before = await request(idb.transaction('FILE_DATA').objectStore('FILE_DATA').getAll());
idb.close();

const reads = [];
const reader = await createInspectorModule({
  leavesInspectorRead: async (storeName, offset, size) => {
    reads.push({ offset, size });
    const bytes = new Uint8Array(size);
    let start;
    for (let copied = 0; copied < size || start === undefined;) {
      const count = Math.min(4 * 1024 * 1024, size - copied);
      const result = await commands.readRange.func(storeName, offset + copied, count, start);
      assert.equal(result.ok, true, result.error);
      const binary = atob(result.data.b64);
      assert.equal(binary.length, count);
      bytes.set(Uint8Array.from(binary, c => c.charCodeAt(0)), copied);
      if (start === undefined) start = result.data.start;
      copied += count;
      if (!size) break;
    }
    return { start, bytes };
  },
});
assert.equal(reader.LeavesStore, undefined, 'the inspector must not expose production write APIs');
const inspector = await reader.InspectorStore.create(name, 1024 * 1024);
const info = await inspector.listDbInfo();
assert.deepEqual(Object.fromEntries(info.map(x => [x.name, x.typeId])), { regular: 0, profile: 1, empty: 0 });
assert(reads.every(r => r.size <= 4096), 'opening a store must read metadata only');

const inspectedDb = await inspector.open('regular');
const ic = inspectedDb.createCursor();
await ic.first();
for (let i = 0; i < 100; i++) {
  assert.equal(ic.key(), `key${String(i).padStart(4, '0')}`);
  await ic.next();
}
const loadedAreas = new Set(reads.filter(r => r.size > 4096).map(r => r.offset));
assert(loadedAreas.size < keys.length - 1, 'first cursor page must not load all areas');
await ic.find('key1999');
assert(ic.isValid());
const value = await ic.getValuePreview(200);
assert.equal(value.size, 1024);
assert.equal(value.bytes.length, 200);
assert.equal(new TextDecoder().decode(value.bytes), 'v'.repeat(200));
const encode = text => new TextEncoder().encode(text);
const names = page => page.keys.map(key => new TextDecoder().decode(key));
assert.equal(await seekPrefix(ic, encode('key01')), true);
const firstPrefixPage = await readPrefixPage(ic, encode('key01'), 50);
assert.equal(firstPrefixPage.keys.length, 50);
assert.equal(firstPrefixPage.more, true);
assert.equal(names(firstPrefixPage)[0], 'key0100');
const lastPrefixPage = await readPrefixPage(ic, encode('key01'), 50);
assert.equal(lastPrefixPage.keys.length, 50);
assert.equal(lastPrefixPage.more, false);
assert.equal(names(lastPrefixPage).at(-1), 'key0199');
assert.equal(await seekPrefix(ic, encode('key0199x')), false);
assert.equal(await seekPrefix(ic, encode('key0199')), true);
assert.deepEqual(names(await readPrefixPage(ic, encode('key0199'), 100)), ['key0199']);
assert.equal(await seekPrefix(ic, encode('zzz-missing')), false);
assert.equal(await seekPrefix(ic, encode('')), true);
assert.equal(names(await readPrefixPage(ic, encode(''), 1))[0], 'key0000');
assert(reads.every(r => r.size <= 256 * 1024), 'unvisited large value must remain unloaded');
await ic.find('zz-large');
const largePreview = await ic.getValuePreview(200);
assert.equal(largePreview.size, largeValue.length);
assert.equal(largePreview.bytes.length, 200);
assert(largePreview.bytes.every(b => b === 251));
await ic.find(binaryKey);
assert(ic.isValid());
assert.deepEqual(Array.from((await ic.getValuePreview(200)).bytes), [1, 128, 255]);
await ic.find('missing');
assert.equal(ic.isValid(), false);
const regularStats = await inspectedDb.statistics();
assert.equal(regularStats.items, 2002);
assert.equal(regularStats.leafNodes, 2002);
assert(regularStats.trieNodes > 0);
assert(regularStats.areaBytes >= largeValue.length);
assert(regularStats.areas > 0);
assert(regularStats.nodePageBytes > 0);
ic.delete();
inspectedDb.delete();

const inspectedReplica = await inspector.open('profile');
const irc = inspectedReplica.createCursor();
await irc.first();
assert.equal(irc.key(), 'alpha');
assert.deepEqual(Array.from((await irc.getValuePreview(200)).bytes), [0, 1, 2, 255]);
assert.equal(await seekPrefix(irc, encode('alpha')), true);
assert.deepEqual(names(await readPrefixPage(irc, encode('alpha'), 100)), ['alpha', 'alphabet']);
assert.equal(await seekPrefix(irc, encode('é')), true);
const unicodePage = await readPrefixPage(irc, encode('é'), 100);
assert.deepEqual(names(unicodePage), ['é', 'éclair']);
assert.equal(unicodePage.more, false);
const replicaStats = await inspectedReplica.statistics();
assert.equal(replicaStats.items, 5);
assert.equal(replicaStats.leafNodes, 5);
irc.delete();
inspectedReplica.delete();
const inspectedEmpty = await inspector.open('empty');
const emptyCursor = inspectedEmpty.createCursor();
await emptyCursor.first();
assert.equal(emptyCursor.isValid(), false);
emptyCursor.delete();
const emptyStats = await inspectedEmpty.statistics();
assert.equal(emptyStats.items, 0);
assert.equal(emptyStats.trieNodes, 0);
assert.equal(emptyStats.leafNodes, 0);
assert(emptyStats.areaBytes > 0);
inspectedEmpty.delete();
await assert.rejects(async () => { await inspector.open('not-created'); }, /read-only/);
await inspector.close();
await assert.rejects(async () => { await inspector.open('regular'); }, /closed/);
inspector.delete();

const afterDb = await request(indexedDB.open(name));
const after = await request(afterDb.transaction('FILE_DATA').objectStore('FILE_DATA').getAll());
assert.deepEqual(after, before, 'inspection must not write or sanitize the source');
afterDb.close();

const open = indexedDB.open('inspector-large-range', 1);
open.onupgradeneeded = () => open.result.createObjectStore('FILE_DATA');
const large = await request(open);
const bytes = new Uint8Array(35 * 1024 * 1024);
bytes[bytes.length - 1] = 251;
await new Promise((resolve, reject) => {
  const tx = large.transaction('FILE_DATA', 'readwrite');
  tx.objectStore('FILE_DATA').put(bytes, 'area_524288');
  tx.oncomplete = resolve;
  tx.onerror = () => reject(tx.error);
});
const range = await commands.readRange.func('inspector-large-range', 524288 + bytes.length - 128, 128);
assert.equal(range.ok, true, range.error);
assert.equal(range.data.start, 524288);
assert.equal(atob(range.data.b64).length, 128);
assert.equal(atob(range.data.b64).charCodeAt(127), 251);
large.close();
await request(indexedDB.deleteDatabase('inspector-large-range'));
await writer.LeavesStore.deleteStorage(name);
console.log('PASS: metadata-only open, deferred prefix pages, bounded previews, read-only replication, and large-area range reads');
