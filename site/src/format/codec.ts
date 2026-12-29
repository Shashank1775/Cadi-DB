import type { Entry, EntryKind } from './types'

const KINDS: EntryKind[] = ['delete', 'put', 'purge']

export function readU32(b: Uint8Array, pos: number): number {
  return (b[pos]! | (b[pos + 1]! << 8) | (b[pos + 2]! << 16) | (b[pos + 3]! << 24)) >>> 0
}

/** Reads a u64 as a number. Null when it does not fit in 53 bits. */
export function readU64(b: Uint8Array, pos: number): number | null {
  const lo = readU32(b, pos)
  const hi = readU32(b, pos + 4)
  if (hi >= 0x200000) return null
  return hi * 4294967296 + lo
}

/** LEB128 at `pos`, reading no further than `end`. Null if truncated, too long, or too big. */
export function readUvarint(
  b: Uint8Array,
  pos: number,
  end: number,
): { value: number; next: number } | null {
  let value = 0
  let scale = 1
  for (let i = 0; i < 10; i++) {
    if (pos + i >= end) return null
    const byte = b[pos + i]!
    value += (byte & 0x7f) * scale
    if (!Number.isSafeInteger(value)) return null
    if (!(byte & 0x80)) return { value, next: pos + i + 1 }
    scale *= 128
  }
  return null
}

/** Decodes one entry at `pos`. Null when it is malformed or runs past `end`. */
export function readEntry(
  b: Uint8Array,
  pos: number,
  end: number,
  allowPurge: boolean,
): Entry | null {
  if (pos >= end) return null
  const kindByte = b[pos]!
  if (kindByte > (allowPurge ? 2 : 1)) return null
  const kind = KINDS[kindByte]!
  const klen = readUvarint(b, pos + 1, end)
  if (!klen) return null
  const vlen = readUvarint(b, klen.next, end)
  if (!vlen) return null
  if (kind !== 'put' && vlen.value !== 0) return null
  const keyOffset = vlen.next
  const valueOffset = keyOffset + klen.value
  const stop = valueOffset + vlen.value
  if (stop > end) return null
  return {
    offset: pos,
    length: stop - pos,
    kind,
    key: b.subarray(keyOffset, valueOffset),
    keyOffset,
    value: b.subarray(valueOffset, stop),
    valueOffset,
  }
}

/** Decodes consecutive entries in [start, end). `ok` is false if anything was left over. */
export function readEntries(
  b: Uint8Array,
  start: number,
  end: number,
  allowPurge: boolean,
): { entries: Entry[]; ok: boolean } {
  const entries: Entry[] = []
  let pos = start
  while (pos < end) {
    const entry = readEntry(b, pos, end, allowPurge)
    if (!entry) return { entries, ok: false }
    entries.push(entry)
    pos += entry.length
  }
  return { entries, ok: true }
}
