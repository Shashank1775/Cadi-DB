export type EntryKind = 'put' | 'delete' | 'purge'

export interface Entry {
  /** Offset of the kind byte in the file. */
  offset: number
  /** Bytes from the kind byte to the end of the value. */
  length: number
  kind: EntryKind
  key: Uint8Array
  keyOffset: number
  value: Uint8Array
  valueOffset: number
}

export interface LogRecord {
  /** Offset of the 8-byte header. */
  offset: number
  /** Header plus payload. */
  length: number
  crcOk: boolean
  /** False when the payload did not decode completely. `entries` holds what did. */
  entriesOk: boolean
  entries: Entry[]
}

export interface LogFile {
  size: number
  records: LogRecord[]
  /**
   * Offset where framing stopped making sense (a short header, a zero or oversized length), or
   * null when the records cover the whole file. A record with a bad checksum is listed with
   * crcOk false and parsing goes on after it; the engine itself stops at the first bad record.
   */
  tornTail: number | null
}

export interface DataBlock {
  /** Offset of the first entry. */
  offset: number
  /** Block bytes, excluding the 4-byte checksum that follows. */
  length: number
  crcOk: boolean
  entriesOk: boolean
  entries: Entry[]
}

export interface BloomRegion {
  offset: number
  /** Bit array plus the k byte, excluding the checksum. */
  length: number
  crcOk: boolean
  /** The bytes, ready for bloomMayContain. */
  bytes: Uint8Array
}

export interface BlockHandle {
  lastKey: Uint8Array
  offset: number
  length: number
}

export interface IndexRegion {
  offset: number
  length: number
  crcOk: boolean
  /** Null when the index block did not decode. */
  smallest: Uint8Array | null
  handles: BlockHandle[]
}

export interface Footer {
  /** Offset of the footer, always size - 48. */
  offset: number
  bloomOff: number
  bloomLen: number
  indexOff: number
  indexLen: number
  entryCount: number
}

export interface TableFile {
  size: number
  /** Null when the file is too short or the magic is wrong. */
  footer: Footer | null
  blocks: DataBlock[]
  bloom: BloomRegion | null
  index: IndexRegion | null
  /** From the footer; 0 when there is no footer. */
  entryCount: number
}

export type RegionLabel =
  | 'checksum'
  | 'length'
  | 'kind'
  | 'key-length'
  | 'value-length'
  | 'key'
  | 'value'
  | 'bloom'
  | 'index'
  | 'footer'
  | 'unknown'

export interface Region {
  offset: number
  length: number
  label: RegionLabel
}
