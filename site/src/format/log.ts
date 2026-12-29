import { crc32c } from './crc32c'
import { readEntries, readU32 } from './codec'
import type { LogFile, LogRecord } from './types'

const HEADER = 8

/** Parses a write-ahead log (docs/FORMAT.md section 3). Never throws. */
export function parseLog(bytes: Uint8Array): LogFile {
  const records: LogRecord[] = []
  let pos = 0
  let tornTail: number | null = null
  while (pos < bytes.length) {
    if (bytes.length - pos < HEADER) {
      tornTail = pos
      break
    }
    const crc = readU32(bytes, pos)
    const len = readU32(bytes, pos + 4)
    const end = pos + HEADER + len
    if (len === 0 || end > bytes.length) {
      tornTail = pos
      break
    }
    const { entries, ok } = readEntries(bytes, pos + HEADER, end, true)
    records.push({
      offset: pos,
      length: HEADER + len,
      crcOk: crc32c(bytes, pos + HEADER, end) === crc,
      entriesOk: ok,
      entries,
    })
    pos = end
  }
  return { size: bytes.length, records, tornTail }
}
