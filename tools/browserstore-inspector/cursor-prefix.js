function matchesPrefix(cursor, prefix) {
  if (!cursor.isValid()) return false;
  const key = cursor.keyBytes();
  return key.length >= prefix.length &&
    prefix.every((byte, index) => key[index] === byte);
}

export async function seekPrefix(cursor, prefix) {
  if (prefix.length) {
    await cursor.findPrefix(prefix);
  } else {
    await cursor.first();
  }
  return matchesPrefix(cursor, prefix);
}

export async function readPrefixPage(cursor, prefix, limit) {
  const keys = [];
  while (keys.length < limit && matchesPrefix(cursor, prefix)) {
    keys.push(cursor.keyBytes());
    await cursor.next();
  }
  return { keys, more: matchesPrefix(cursor, prefix) };
}
