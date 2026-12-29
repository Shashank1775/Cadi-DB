import { readFileSync } from 'node:fs'
import { describe, expect, it } from 'vitest'
import { bloomMayContain, crc32c, findAll, parseLog, parseTable, regions } from './index'

const fixture = (name: string) =>
  new Uint8Array(readFileSync(new URL(`./fixtures/${name}`, import.meta.url)))
const enc = (s: string) => new TextEncoder().encode(s)
const dec = (b: Uint8Array) => new TextDecoder().decode(b)

// Small encoders for shapes the fixtures do not cover (several blocks, purge marks).
const uvarint = (n: number) => {
  const out: number[] = []
  while (n >= 0x80) {
    out.push((n & 0x7f) | 0x80)
    n = Math.floor(n / 128)
  }
  out.push(n)
  return out
}
const u32 = (n: number) => [n & 255, (n >>> 8) & 255, (n >>> 16) & 255, (n >>> 24) & 255]
const u64 = (n: number) => [...u32(n >>> 0), ...u32(Math.floor(n / 4294967296))]
const entry = (kind: number, key: string, value = '') => [
  kind,
  ...uvarint(key.length),
  ...uvarint(value.length),
  ...enc(key),
  ...enc(value),
]
const record = (payload: number[]) => {
  const p = new Uint8Array(payload)
  return [...u32(crc32c(p)), ...u32(p.length), ...p]
}
const cat = (...parts: number[][]) => new Uint8Array(parts.flat())

function assertTiled(rs: { offset: number; length: number }[], size: number) {
  let pos = 0
  for (const r of rs) {
    expect(r.offset).toBe(pos)
    expect(r.length).toBeGreaterThan(0)
    pos += r.length
  }
  expect(pos).toBe(size)
}

describe('crc32c', () => {
  it('matches the standard check values', () => {
    expect(crc32c(enc('123456789'))).toBe(0xe3069283)
    expect(crc32c(new Uint8Array(0))).toBe(0)
    expect(crc32c(new Uint8Array(32))).toBe(0x8a9136aa)
  })
})

describe('findAll', () => {
  it('finds overlapping matches', () => {
    expect(findAll(enc('aaaa'), enc('aa'))).toEqual([0, 1, 2])
    expect(findAll(enc('abcabc'), enc('bc'))).toEqual([1, 4])
  })
  it('handles edges', () => {
    expect(findAll(enc('abc'), new Uint8Array(0))).toEqual([])
    expect(findAll(enc('ab'), enc('abc'))).toEqual([])
    expect(findAll(enc('abc'), enc('c'))).toEqual([2])
    expect(findAll(new Uint8Array(0), enc('a'))).toEqual([])
  })
  it('is fast on a few MB', () => {
    const big = new Uint8Array(4_000_000).fill(7)
    const t = performance.now()
    expect(findAll(big, new Uint8Array([7, 7, 8]))).toEqual([])
    expect(findAll(big.subarray(0, 100_000), new Uint8Array([7, 7])).length).toBe(99_999)
    expect(performance.now() - t).toBeLessThan(2000)
  })
})

describe('log from the engine', () => {
  const bytes = fixture('log-small.bin')
  const log = parseLog(bytes)

  it('parses every record with good checksums', () => {
    expect(log.tornTail).toBeNull()
    expect(log.records.length).toBe(8)
    expect(log.records.every((r) => r.crcOk && r.entriesOk)).toBe(true)
    expect(log.records.reduce((n, r) => n + r.length, 0)).toBe(bytes.length)
  })

  it('reads known content', () => {
    const entries = log.records.flatMap((r) => r.entries)
    expect(entries.map((e) => [e.kind, dec(e.key), dec(e.value)])).toEqual([
      ['put', 'user/1', 'Ada Lovelace'],
      ['put', 'user/2', 'Grace Hopper'],
      ['put', 'user/3', 'caf%C3%A9 ☕'],
      ['put', 'empty', ''],
      ['put', 'gone', 'temp'],
      ['delete', 'gone', ''],
      ['put', '名前', ''],
      ['put', '名前', 'Zoë'],
    ])
    for (const e of entries) {
      expect(bytes.subarray(e.keyOffset, e.keyOffset + e.key.length)).toEqual(e.key)
      expect(bytes.subarray(e.valueOffset, e.valueOffset + e.value.length)).toEqual(e.value)
    }
  })

  it('tiles the file with regions', () => {
    const rs = regions('log', bytes)
    assertTiled(rs, bytes.length)
    expect(rs.some((r) => r.label === 'unknown')).toBe(false)
    expect(rs[0]).toMatchObject({ label: 'checksum', length: 4 })
  })

  it('finds a value in the raw bytes', () => {
    const hits = findAll(bytes, enc('Ada Lovelace'))
    expect(hits).toEqual([log.records[0]!.entries[0]!.valueOffset])
  })

  it('flags a flipped byte', () => {
    const bad = bytes.slice()
    bad[log.records[1]!.offset + 10]! ^= 1
    const parsed = parseLog(bad)
    expect(parsed.records.map((r) => r.crcOk)).toEqual([true, false, true, true, true, true, true, true])
  })

  it('reports a torn tail', () => {
    const cut = bytes.slice(0, log.records[4]!.offset + 11)
    const parsed = parseLog(cut)
    expect(parsed.records.length).toBe(4)
    expect(parsed.tornTail).toBe(log.records[4]!.offset)
    const rs = regions('log', cut)
    assertTiled(rs, cut.length)
    expect(rs[rs.length - 1]!.label).toBe('unknown')
    expect(parseLog(bytes.slice(0, 5)).tornTail).toBe(0)
  })
})

describe('log purge marks', () => {
  it('reads kind 2 like a delete', () => {
    const bytes = cat(record(entry(1, 'k', 'v')), record([...entry(2, 'k'), ...entry(2, 'other')]))
    const log = parseLog(bytes)
    const marks = log.records[1]!.entries
    expect(marks.map((e) => [e.kind, dec(e.key), e.value.length])).toEqual([
      ['purge', 'k', 0],
      ['purge', 'other', 0],
    ])
    expect(log.records.every((r) => r.crcOk && r.entriesOk)).toBe(true)
  })

  it('keeps entries that decoded before garbage in the payload', () => {
    const log = parseLog(cat(record([...entry(1, 'a', 'b'), 9, 9])))
    expect(log.records[0]!.entriesOk).toBe(false)
    expect(log.records[0]!.entries.length).toBe(1)
    const bytes = cat(record([...entry(1, 'a', 'b'), 9, 9]))
    const rs = regions('log', bytes)
    assertTiled(rs, bytes.length)
    expect(rs[rs.length - 1]).toMatchObject({ label: 'unknown', length: 2 })
  })
})

describe('table from the engine', () => {
  const bytes = fixture('table-small.bin')
  const table = parseTable(bytes)

  it('reads footer, index and bloom', () => {
    expect(table.footer).toMatchObject({ bloomOff: 96, bloomLen: 9, indexOff: 109, indexLen: 16 })
    expect(table.entryCount).toBe(6)
    expect(table.bloom?.crcOk).toBe(true)
    expect(table.index?.crcOk).toBe(true)
    expect(dec(table.index!.smallest!)).toBe('empty')
    expect(table.index!.handles.length).toBe(1)
    expect(dec(table.index!.handles[0]!.lastKey)).toBe('名前')
  })

  it('reads known content, sorted, with the tombstone', () => {
    expect(table.blocks.length).toBe(1)
    expect(table.blocks[0]).toMatchObject({ offset: 0, length: 92, crcOk: true, entriesOk: true })
    const entries = table.blocks[0]!.entries
    expect(entries.map((e) => [e.kind, dec(e.key), dec(e.value)])).toEqual([
      ['put', 'empty', ''],
      ['delete', 'gone', ''],
      ['put', 'user/1', 'Ada Lovelace'],
      ['put', 'user/2', 'Grace Hopper'],
      ['put', 'user/3', 'caf%C3%A9 ☕'],
      ['put', '名前', 'Zoë'],
    ])
    expect(entries.length).toBe(table.entryCount)
  })

  it('has a Bloom filter that holds every key, tombstones included', () => {
    for (const e of table.blocks[0]!.entries) expect(bloomMayContain(table.bloom!.bytes, e.key)).toBe(true)
    const absent = Array.from({ length: 200 }, (_, i) => enc(`missing/${i}`))
    const misses = absent.filter((k) => !bloomMayContain(table.bloom!.bytes, k))
    expect(misses.length).toBeGreaterThan(100)
  })

  it('tiles the file with regions in the expected order', () => {
    const rs = regions('table', bytes)
    assertTiled(rs, bytes.length)
    expect(rs.some((r) => r.label === 'unknown')).toBe(false)
    const labels = rs.map((r) => r.label)
    expect(labels.slice(-6)).toEqual(['checksum', 'bloom', 'checksum', 'index', 'checksum', 'footer'].slice(0, 6))
    expect(rs[rs.length - 1]).toMatchObject({ label: 'footer', length: 48 })
  })

  it('flags a flipped byte in a block, the bloom and the index', () => {
    const flip = (at: number) => {
      const b = bytes.slice()
      b[at]! ^= 0x40
      return parseTable(b)
    }
    expect(flip(30).blocks[0]!.crcOk).toBe(false)
    expect(flip(96).bloom!.crcOk).toBe(false)
    expect(flip(112).index!.crcOk).toBe(false)
    expect(flip(30).bloom!.crcOk).toBe(true)
  })

  it('survives truncation and garbage', () => {
    for (const n of [0, 1, 47, 48, 100, bytes.length - 1]) {
      const cut = bytes.slice(0, n)
      const t = parseTable(cut)
      expect(t.footer).toBeNull()
      assertTiled(regions('table', cut), n)
    }
    const noise = new Uint8Array(500).map((_, i) => (i * 37) & 255)
    expect(parseTable(noise).blocks).toEqual([])
    assertTiled(regions('table', noise), 500)
    assertTiled(regions('log', noise), 500)
  })

  it('survives a footer that points outside the file', () => {
    const b = bytes.slice()
    b[bytes.length - 48 + 16] = 0xff // indexOff
    b[bytes.length - 48 + 23] = 0x7f
    const t = parseTable(b)
    expect(t.index).toBeNull()
    assertTiled(regions('table', b), b.length)
  })
})

describe('synthetic table with several blocks and no filter', () => {
  const block0 = entry(1, 'a', '1').concat(entry(1, 'b', '2'))
  const block1 = entry(0, 'c').concat(entry(1, 'd', '4'))
  const withCrc = (b: number[]) => [...b, ...u32(crc32c(new Uint8Array(b)))]
  const index = [
    ...uvarint(1), ...enc('a'),
    ...uvarint(2),
    ...uvarint(1), ...enc('b'), ...uvarint(0), ...uvarint(block0.length),
    ...uvarint(1), ...enc('d'), ...uvarint(block0.length + 4), ...uvarint(block1.length),
  ]
  const body = [...withCrc(block0), ...withCrc(block1)]
  const indexOff = body.length
  const bytes = cat(
    body,
    withCrc(index),
    u64(0), u64(0), u64(indexOff), u64(index.length), u64(4), Array.from(enc('CADICONT')),
  )
  const table = parseTable(bytes)

  it('parses both blocks', () => {
    expect(table.bloom).toBeNull()
    expect(table.blocks.map((b) => b.entries.map((e) => `${e.kind}:${dec(e.key)}`))).toEqual([
      ['put:a', 'put:b'],
      ['delete:c', 'put:d'],
    ])
    expect(table.blocks.every((b) => b.crcOk)).toBe(true)
    assertTiled(regions('table', bytes), bytes.length)
  })
})
