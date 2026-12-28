// Turns a slice of a file into rows of hex and text, grouped into runs of equal meaning so the
// page draws a few elements per row instead of one per byte.
import type { Region, RegionLabel } from '../format'

export type ByteClass = 'hit' | 'strong' | 'frame'

export interface Run {
  text: string
  cls: ByteClass
  /** What this range of bytes is, for the tooltip. */
  title: string
}

export interface HexRow {
  offset: number
  count: number
  hex: Run[]
  text: Run[]
}

export const LABEL_TITLES: Record<RegionLabel, string> = {
  checksum: 'Checksum: lets the engine notice a damaged record',
  length: 'Length of the record that follows',
  kind: 'Entry kind: put, delete or purge',
  'key-length': 'Length of the key',
  'value-length': 'Length of the value',
  key: 'Key',
  value: 'Value',
  bloom: 'Bloom filter: a compact summary of which keys this table may hold',
  index: 'Index: where each block of the table starts',
  footer: 'Footer: where to find the filter and the index',
  unknown: 'Bytes the page could not place',
}

const HIT_TITLE = 'Your text, exactly as it is stored'

function isStrong(label: RegionLabel): boolean {
  return label === 'key' || label === 'value'
}

function printable(b: number): string {
  return b >= 0x20 && b < 0x7f ? String.fromCharCode(b) : '.'
}

/**
 * Rows for bytes [from, to) of a file. `regions` may be empty (a manifest), `hits` are the
 * offsets of the secret and `needleLength` its length in bytes.
 */
export function buildRows(
  bytes: Uint8Array,
  regions: Region[],
  hits: number[],
  needleLength: number,
  from: number,
  to: number,
  perRow: number,
): HexRow[] {
  const end = Math.min(to, bytes.length)
  const labels: (RegionLabel | null)[] = new Array(Math.max(0, end - from)).fill(null)
  const hit = new Uint8Array(labels.length)
  for (const r of regions) {
    if (r.offset + r.length <= from || r.offset >= end) continue
    for (let i = Math.max(r.offset, from); i < Math.min(r.offset + r.length, end); i++)
      labels[i - from] = r.label
  }
  for (const h of hits) {
    if (h + needleLength <= from || h >= end) continue
    for (let i = Math.max(h, from); i < Math.min(h + needleLength, end); i++) hit[i - from] = 1
  }

  const rows: HexRow[] = []
  for (let start = from; start < end; start += perRow) {
    const stop = Math.min(start + perRow, end)
    const hex: Run[] = []
    const text: Run[] = []
    let current: { cls: ByteClass; title: string; hex: string[]; text: string } | null = null
    const flush = () => {
      if (!current) return
      hex.push({ text: current.hex.join(' '), cls: current.cls, title: current.title })
      text.push({ text: current.text, cls: current.cls, title: current.title })
      current = null
    }
    for (let i = start; i < stop; i++) {
      const label = labels[i - from] ?? null
      const cls: ByteClass = hit[i - from] ? 'hit' : label && isStrong(label) ? 'strong' : 'frame'
      const title = cls === 'hit' ? HIT_TITLE : LABEL_TITLES[label ?? 'unknown']
      if (!current || current.cls !== cls || current.title !== title) {
        flush()
        current = { cls, title, hex: [], text: '' }
      }
      const b = bytes[i]!
      current.hex.push(b.toString(16).padStart(2, '0'))
      current.text += printable(b)
    }
    flush()
    rows.push({ offset: start, count: stop - start, hex, text })
  }
  return rows
}

/** The byte range of the preview: a few rows around the first hit, or the first rows. */
export function previewRange(
  size: number,
  firstHit: number | null,
  perRow: number,
  rows = 6,
): [number, number] {
  const hitRow = firstHit === null ? 0 : Math.floor(firstHit / perRow)
  const firstRow = Math.max(0, hitRow - 2)
  return [firstRow * perRow, Math.min(size, (firstRow + rows) * perRow)]
}
