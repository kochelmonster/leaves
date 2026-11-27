import createModule from './inspector.js';
import { seekPrefix, readPrefixPage } from './cursor-prefix.js';

const ROW_H = 22;
const OVERSCAN = 10;
const PAGE_SIZE = 100;
const READ_CHUNK = 4 * 1024 * 1024;
const el = {};
for (const id of [
  'refresh', 'status', 'stores', 'search', 'count', 'viewport', 'spacer',
  'rows', 'detail', 'detail-title', 'detail-body', 'detail-close',
  'statistics', 'statistics-output',
]) el[id.replace(/-(\w)/g, (_, c) => c.toUpperCase())] = document.getElementById(id);

let storeNames = [];
const stores = new Map();
let active = null;
let busy = false;
let selected = -1;
let chain = Promise.resolve();
let modulePromise;

function enqueue(fn) {
  const result = chain.then(fn);
  chain = result.catch(() => {});
  return result;
}

function status(text, error = false) {
  el.status.textContent = text;
  el.status.classList.toggle('error', error);
}

function bg(cmd, args) {
  return new Promise((resolve, reject) => {
    chrome.runtime.sendMessage({
      cmd, args, tabId: chrome.devtools.inspectedWindow.tabId,
    }, (response) => {
      if (chrome.runtime.lastError) reject(new Error(chrome.runtime.lastError.message));
      else if (!response?.ok) reject(new Error(response?.error || 'No response'));
      else resolve(response.result);
    });
  });
}

function fromB64(text) {
  const binary = atob(text);
  const bytes = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i++) bytes[i] = binary.charCodeAt(i);
  return bytes;
}

async function readStorage(name, offset, size) {
  const bytes = new Uint8Array(size);
  let start;
  for (let copied = 0; copied < size || start === undefined;) {
    const count = Math.min(READ_CHUNK, size - copied);
    const result = await bg('readRange', {
      name, offset: offset + copied, size: count, areaStart: start,
    });
    const part = fromB64(result.b64);
    if (part.length !== count) throw new Error('Incomplete inspector storage read');
    if (start === undefined) start = result.start;
    bytes.set(part, copied);
    copied += count;
    if (!size) break;
  }
  return { start, bytes };
}

function getModule() {
  if (!modulePromise) modulePromise = createModule({ leavesInspectorRead: readStorage });
  return modulePromise;
}

function displayKey(bytes) {
  try {
    return new TextDecoder('utf-8', { fatal: true }).decode(bytes);
  } catch {
    return Array.from(bytes, b => b >= 32 && b < 127
      ? String.fromCharCode(b) : '\\x' + b.toString(16).padStart(2, '0')).join('');
  }
}

function hex(bytes) {
  return Array.from(bytes, b => b.toString(16).padStart(2, '0')).join(' ');
}

function preview(value) {
  const text = new TextDecoder().decode(value.bytes.subarray(0, 200));
  return `(${value.size} B) ${text.replace(/[\u0000-\u001f]/g, '.')}` +
    (value.size > 200 ? ' ...' : '');
}

async function activateStore(name) {
  if (busy) return;
  const existing = stores.get(name);
  if (existing) {
    existing.expanded = !existing.expanded;
    renderSidebar();
    return;
  }
  busy = true;
  let store;
  try {
    status(`Opening "${name}" read-only...`);
    const module = await getModule();
    store = await enqueue(() => module.InspectorStore.create(name, 32 * 1024 * 1024));
    const dbs = await enqueue(() => store.listDbInfo());
    stores.set(name, { store, dbs, expanded: true });
    status(`${dbs.length} database(s)`);
    renderSidebar();
  } catch (error) {
    if (store) await enqueue(() => store.delete());
    status(`Failed to open "${name}": ${error.message}`, true);
  } finally {
    busy = false;
  }
}

function closeActive() {
  const ctx = active;
  active = null;
  if (!ctx) return Promise.resolve();
  ctx.cancelled = true;
  return enqueue(() => {
    ctx.cursor.delete();
    ctx.valueCursor.delete();
    ctx.db.delete();
  });
}

async function openDb(storeName, info) {
  if (busy) return;
  busy = true;
  try {
    await closeActive();
    hideDetail();
    el.search.value = '';
    el.search.disabled = false;
    el.statistics.disabled = false;
    el.statisticsOutput.hidden = true;
    el.viewport.scrollTop = 0;
    const db = await enqueue(() => stores.get(storeName).store.open(info.name));
    active = {
      storeName, name: info.name, db, cursor: db.createCursor(),
      valueCursor: db.createCursor(), keys: [], cache: new Map(),
      cancelled: false, loading: false, more: true, revision: 0,
      prefix: new Uint8Array(),
    };
    await enqueue(() => active.cursor.first());
    renderSidebar();
    await loadMore(active);
  } catch (error) {
    status(`Failed to open database "${info.name}": ${error.message}`, true);
  } finally {
    busy = false;
  }
}

async function loadMore(ctx) {
  if (ctx !== active || ctx.loading || !ctx.more) return;
  ctx.loading = true;
  const revision = ctx.revision;
  try {
    await enqueue(async () => {
      if (ctx.cancelled || ctx.revision !== revision) return;
      const page = await readPrefixPage(ctx.cursor, ctx.prefix, PAGE_SIZE);
      ctx.keys.push(...page.keys.map(raw => ({ raw, text: displayKey(raw) })));
      ctx.more = page.more;
    });
    if (ctx === active && ctx.revision === revision) {
      status(`"${ctx.name}": ${ctx.keys.length} keys loaded${ctx.more ? ' (scroll for more)' : ''}`);
      renderTable();
    }
  } catch (error) {
    if (ctx === active) {
      ctx.more = false;
      status(`Cursor read failed: ${error.message}`, true);
    }
  } finally {
    ctx.loading = false;
  }
}

async function search() {
  const ctx = active;
  if (!ctx || busy) return;
  const query = el.search.value;
  const revision = ++ctx.revision;
  try {
    await enqueue(async () => {
      if (ctx.cancelled || ctx.revision !== revision) return;
      ctx.keys = [];
      ctx.cache.clear();
      ctx.prefix = new TextEncoder().encode(query);
      ctx.more = await seekPrefix(ctx.cursor, ctx.prefix);
    });
    if (ctx !== active || ctx.revision !== revision) return;
    hideDetail();
    el.viewport.scrollTop = 0;
    renderTable();
    await loadMore(ctx);
    if (!ctx.keys.length) status(query ? 'No keys match this prefix' : 'Database is empty');
  } catch (error) {
    status(`Search failed: ${error.message}`, true);
  }
}

function getValue(ctx, index, limit = 200) {
  const key = ctx.keys[index];
  const revision = ctx.revision;
  return enqueue(async () => {
    if (ctx.cancelled || ctx.revision !== revision) return null;
    await ctx.valueCursor.find(key.raw);
    if (!ctx.valueCursor.isValid()) throw new Error('Key no longer exists; refresh the view');
    return await ctx.valueCursor.getValuePreview(limit);
  });
}

async function fillValue(ctx, index, cell) {
  const revision = ctx.revision;
  try {
    let promise = ctx.cache.get(index);
    if (!promise) {
      promise = getValue(ctx, index);
      if (ctx.cache.size >= 100) ctx.cache.delete(ctx.cache.keys().next().value);
      ctx.cache.set(index, promise);
    }
    const value = await promise;
    if (value && ctx === active && ctx.revision === revision && cell.isConnected) {
      cell.textContent = preview(value);
    }
  } catch (error) {
    ctx.cache.delete(index);
    if (cell.isConnected) cell.textContent = `Error: ${error.message}`;
  }
}

function renderTable() {
  const ctx = active;
  el.rows.textContent = '';
  el.spacer.style.height = ((ctx?.keys.length || 0) + (ctx?.more ? 1 : 0)) * ROW_H + 'px';
  el.count.textContent = ctx ? `${ctx.keys.length}${ctx.more ? '+' : ''} keys loaded` : '';
  if (!ctx) return;
  const first = Math.max(0, Math.floor(el.viewport.scrollTop / ROW_H) - OVERSCAN);
  const last = Math.min(ctx.keys.length,
    Math.ceil((el.viewport.scrollTop + el.viewport.clientHeight) / ROW_H) + OVERSCAN);
  for (let index = first; index < last; index++) {
    const row = document.createElement('div');
    row.className = 'row' + (selected === index ? ' selected' : '');
    row.style.top = index * ROW_H + 'px';
    const key = document.createElement('span');
    key.className = 'c-key';
    key.textContent = ctx.keys[index].text;
    key.title = key.textContent;
    const value = document.createElement('span');
    value.className = 'c-val';
    value.textContent = '...';
    row.append(key, value);
    row.addEventListener('click', () => showDetail(index));
    el.rows.append(row);
    fillValue(ctx, index, value);
  }
}

async function showDetail(index) {
  const ctx = active;
  const revision = ctx.revision;
  selected = index;
  el.detail.hidden = false;
  el.detailTitle.textContent = ctx.keys[index].text;
  el.detailBody.textContent = 'Loading...';
  try {
    const value = await getValue(ctx, index, 4096);
    if (!value || ctx !== active || ctx.revision !== revision || selected !== index) return;
    el.detailBody.textContent = `Size: ${value.size} bytes\n\nText:\n` +
      `${new TextDecoder().decode(value.bytes)}\n\nHex:\n${hex(value.bytes)}` +
      (value.size > value.bytes.length ? '\n(Preview limited to 4096 bytes)' : '');
  } catch (error) {
    if (ctx === active) el.detailBody.textContent = `Error: ${error.message}`;
  }
}

function hideDetail() {
  selected = -1;
  el.detail.hidden = true;
}

function renderSidebar() {
  el.stores.textContent = '';
  for (const name of storeNames) {
    const handle = stores.get(name);
    const item = document.createElement('div');
    item.className = 'store-item';
    item.textContent = (handle?.expanded ? '- ' : '+ ') + name;
    item.addEventListener('click', () => activateStore(name));
    el.stores.append(item);
    if (!handle?.expanded) continue;
    for (const info of handle.dbs) {
      const child = document.createElement('div');
      child.className = 'db-item' +
        (active?.storeName === name && active.name === info.name ? ' selected' : '');
      child.textContent = info.name;
      child.title = `${info.name} (type ${info.typeId})`;
      child.addEventListener('click', () => openDb(name, info));
      el.stores.append(child);
    }
  }
}

async function refresh() {
  if (busy) return;
  busy = true;
  try {
    await closeActive();
    hideDetail();
    for (const handle of stores.values()) {
      await enqueue(async () => {
        await handle.store.close();
        handle.store.delete();
      });
    }
    stores.clear();
    el.search.disabled = true;
    el.statistics.disabled = true;
    el.statisticsOutput.hidden = true;
    el.search.value = '';
    renderTable();
    status('Scanning inspected page...');
    storeNames = await bg('discover', {});
    renderSidebar();
    status(storeNames.length ? 'Click a store to browse' : 'No leaves stores found');
  } catch (error) {
    status(`Refresh failed: ${error.message}`, true);
  } finally {
    busy = false;
  }
}

el.refresh.addEventListener('click', refresh);
el.statistics.addEventListener('click', async () => {
  const ctx = active;
  if (!ctx || busy) return;
  busy = true;
  el.statistics.disabled = true;
  el.search.disabled = true;
  try {
    status(`Calculating statistics for "${ctx.name}" (full traversal)...`);
    const stat = await enqueue(() => ctx.db.statistics());
    const bytes = value => `${value.toLocaleString()} B (${(value / 1024 / 1024).toFixed(2)} MiB)`;
    el.statisticsOutput.textContent = [
      `Items: ${stat.items.toLocaleString()}`,
      `Allocated area size: ${bytes(stat.areaBytes)} (${stat.areas} ${stat.areas === 1 ? 'area' : 'areas'})`,
      `Nodes: trie ${stat.trieNodes.toLocaleString()}, leaf ${stat.leafNodes.toLocaleString()}`,
      `Node page size: ${bytes(stat.nodePageBytes)}`,
      `Reusable page size: ${bytes(stat.reusablePageBytes)}`,
      `Transaction records: ${stat.transactions.toLocaleString()}`,
    ].join('\n');
    el.statisticsOutput.hidden = false;
    status(`Statistics for "${ctx.name}" calculated`);
    renderTable();
  } catch (error) {
    status(`Statistics failed: ${error.message}`, true);
  } finally {
    busy = false;
    el.statistics.disabled = false;
    el.search.disabled = false;
  }
});
el.detailClose.addEventListener('click', hideDetail);
el.viewport.addEventListener('scroll', () => {
  renderTable();
  if (active && el.viewport.scrollTop + el.viewport.clientHeight >=
      active.keys.length * ROW_H - ROW_H * OVERSCAN) loadMore(active);
});
window.addEventListener('resize', renderTable);
let searchTimer;
el.search.addEventListener('input', () => {
  clearTimeout(searchTimer);
  searchTimer = setTimeout(search, 150);
});
refresh();
