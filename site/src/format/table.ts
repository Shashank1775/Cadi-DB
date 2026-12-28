import { crc32c } from './crc32c'
import { readEntries, readU32, readU64, readUvarint } from './codec'
import type {
  BlockHandle,
  BloomRegion,
  DataBlock,
  Footer,
  IndexRegion,
  TableFile,
} from './types'

export const FOOTER_SIZE = 48
const MAGIC = 'CADICONT'

function hasMagic(bytes: Uint8Array): boolean {
  for (let i = 0; i < MAGIC.length; i++) {
    if (bytes[bytes.length - 8 + i] !== MAGIC.charCodeAt(i)) return false
  }
  return true
}

function readFooter(bytes: Uint8Array): Footer | null {
  if (bytes.length < FOOTER_SIZE || !hasMagic(bytes)) return null
  const offset = bytes.length - FOOTER_SIZE
  const f = [0, 1, 2, 3, 4].map((i) => readU64(bytes, offset + i * 8))
  if (f.some((v) => v === null)) return null
  const [bloomOff, bloomLen, indexOff, indexLen, entryCount] = f as number[]
  return {
    offset,
    bloomOff: bloomOff!,
    bloomLen: bloomLen!,
    indexOff: indexOff!,
    indexLen: indexLen!,
    entryCount: entryCount!,
  }
}

/** True when [off, off + len) plus its 4-byte checksum lies inside the data part of the file. */
function fits(off: number, len: number, limit: number): boolean {
  return off + len + 4 <= limit
}

function checksumOk(bytes: Uint8Array, off: number, len: number): boolean {
  return crc32c(bytes, off, off + len) === readU32(bytes, off + len)
}

function readIndex(bytes: Uint8Array, off: number, len: number): IndexRegion {
  const end = off + len
  const region: IndexRegion = {
    offset: off,
    length: len,
    crcOk: checksumOk(bytes, off, len),
    smallest: null,
    handles: [],
  }
  const slen = readUvarint(bytes, off, end)
  if (!slen || slen.next + slen.value > end) return region
  let pos = slen.next + slen.value
  const count = readUvarint(bytes, pos, end)
  if (!count) return region
  region.smallest = bytes.subarray(slen.next, pos)
  pos = count.next
  const handles: BlockHandle[] = []
  for (let i = 0; i < count.value; i++) {
    const klen = readUvarint(bytes, pos, end)
    if (!klen || klen.next + klen.value > end) break
    const keyEnd = klen.next + klen.value
    const boff = readUvarint(bytes, keyEnd, end)
    const blen = boff && readUvarint(bytes, boff.next, end)
    if (!boff || !blen) break
    handles.push({
      lastKey: bytes.subarray(klen.next, keyEnd),
      offset: boff.value,
      length: blen.value,
    })
    pos = blen.next
  }
  region.handles = handles
  return region
}

/** Parses an SSTable (docs/FORMAT.md section 4). Never throws. */
export function parseTable(bytes: Uint8Array): TableFile {
  const table: TableFile = {
    size: bytes.length,
    footer: readFooter(bytes),
    blocks: [],
    bloom: null,
    index: null,
    entryCount: 0,
  }
  const footer = table.footer
  if (!footer) return table
  table.entryCount = footer.entryCount
  const limit = footer.offset

  if (footer.bloomLen > 0 && fits(footer.bloomOff, footer.bloomLen, limit)) {
    const bloom: BloomRegion = {
      offset: footer.bloomOff,
      length: footer.bloomLen,
      crcOk: checksumOk(bytes, footer.bloomOff, footer.bloomLen),
      bytes: bytes.subarray(footer.bloomOff, footer.bloomOff + footer.bloomLen),
    }
    table.bloom = bloom
  }
  if (footer.indexLen > 0 && fits(footer.indexOff, footer.indexLen, limit)) {
    table.index = readIndex(bytes, footer.indexOff, footer.indexLen)
  }
  for (const h of table.index?.handles ?? []) {
    if (!fits(h.offset, h.length, limit)) continue
    const { entries, ok } = readEntries(bytes, h.offset, h.offset + h.length, false)
    table.blocks.push({
      offset: h.offset,
      length: h.length,
      crcOk: checksumOk(bytes, h.offset, h.length),
      entriesOk: ok,
      entries,
    } satisfies DataBlock)
  }
  return table
}
