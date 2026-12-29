import { readUvarint } from './codec'
import { parseLog } from './log'
import { parseTable } from './table'
import type { Entry, Region, RegionLabel } from './types'

function entrySpans(e: Entry, bytes: Uint8Array, out: Region[]): void {
  const add = (offset: number, length: number, label: RegionLabel) => {
    if (length > 0) out.push({ offset, length, label })
  }
  const klen = readUvarint(bytes, e.offset + 1, e.keyOffset)!
  add(e.offset, 1, 'kind')
  add(e.offset + 1, klen.next - (e.offset + 1), 'key-length')
  add(klen.next, e.keyOffset - klen.next, 'value-length')
  add(e.keyOffset, e.key.length, 'key')
  add(e.valueOffset, e.value.length, 'value')
}

/**
 * Splits a file into labelled byte ranges for a hex view. The result is sorted, has no gaps and
 * no overlaps, and covers every byte; anything that did not parse is labelled 'unknown'.
 */
export function regions(kind: 'log' | 'table', bytes: Uint8Array): Region[] {
  const spans: Region[] = []
  if (kind === 'log') {
    for (const r of parseLog(bytes).records) {
      spans.push({ offset: r.offset, length: 4, label: 'checksum' })
      spans.push({ offset: r.offset + 4, length: 4, label: 'length' })
      for (const e of r.entries) entrySpans(e, bytes, spans)
    }
  } else {
    const t = parseTable(bytes)
    for (const b of t.blocks) {
      for (const e of b.entries) entrySpans(e, bytes, spans)
      spans.push({ offset: b.offset + b.length, length: 4, label: 'checksum' })
    }
    if (t.bloom) {
      spans.push({ offset: t.bloom.offset, length: t.bloom.length, label: 'bloom' })
      spans.push({ offset: t.bloom.offset + t.bloom.length, length: 4, label: 'checksum' })
    }
    if (t.index) {
      spans.push({ offset: t.index.offset, length: t.index.length, label: 'index' })
      spans.push({ offset: t.index.offset + t.index.length, length: 4, label: 'checksum' })
    }
    if (t.footer) spans.push({ offset: t.footer.offset, length: 48, label: 'footer' })
  }
  return fill(spans, bytes.length)
}

// Sorts, clips overlaps (malformed files can have them) and fills the holes with 'unknown'.
function fill(spans: Region[], size: number): Region[] {
  spans.sort((a, b) => a.offset - b.offset)
  const out: Region[] = []
  let cursor = 0
  const push = (offset: number, end: number, label: RegionLabel) => {
    if (end <= offset) return
    const last = out[out.length - 1]
    if (label === 'unknown' && last?.label === 'unknown') last.length += end - offset
    else out.push({ offset, length: end - offset, label })
  }
  for (const s of spans) {
    const start = Math.max(s.offset, cursor)
    const end = Math.min(s.offset + s.length, size)
    if (end <= start) continue
    push(cursor, start, 'unknown')
    push(start, end, s.label)
    cursor = end
  }
  push(cursor, size, 'unknown')
  return out
}
