import { beforeAll, beforeEach, describe, expect, it } from 'vitest'
import { findAll, parseLog, parseTable } from '../format'
import { loadEngine } from './index'
import { SURVIVALS, type Engine, type EngineOptions } from './types'

const small: EngineOptions = { sync: 'always', memtableBytes: 65536, maxTableBytes: 131072 }
const enc = new TextEncoder()

let engine: Engine
beforeAll(async () => {
  engine = await loadEngine()
})
beforeEach(() => {
  engine.reset(small)
})

function bytesContain(bytes: Uint8Array, needle: string): boolean {
  return findAll(bytes, enc.encode(needle)).length > 0
}

/** Every file of the database that contains `needle`. */
function filesContaining(needle: string): string[] {
  return engine
    .files()
    .filter((f) => bytesContain(engine.readFile(f.name), needle))
    .map((f) => f.name)
}

describe('reads and writes', () => {
  it('puts, gets and deletes', () => {
    expect(engine.get('a')).toBeNull()
    engine.put('a', '1')
    engine.put('b', '2')
    expect(engine.get('a')).toBe('1')
    engine.put('a', 'one')
    expect(engine.get('a')).toBe('one')
    engine.delete('a')
    expect(engine.get('a')).toBeNull()
    expect(engine.get('b')).toBe('2')
    expect(engine.stats().liveKeys).toBe(1)
  })

  it('keeps unicode intact', () => {
    engine.put('ключ/日本語', 'värde 🙂 ✓')
    expect(engine.get('ключ/日本語')).toBe('värde 🙂 ✓')
    engine.flush()
    expect(engine.get('ключ/日本語')).toBe('värde 🙂 ✓')
  })

  it('throws the engine message for an invalid key', () => {
    expect(() => engine.put('', 'x')).toThrow(/empty/i)
  })
})

describe('files', () => {
  it('agrees with the independent parser', () => {
    engine.put('alpha', 'one')
    engine.put('beta', 'two')
    engine.delete('alpha')
    const log = engine.files().find((f) => f.kind === 'log')!
    const parsed = parseLog(engine.readFile(log.name))
    expect(parsed.tornTail).toBeNull()
    expect(parsed.records.every((r) => r.crcOk)).toBe(true)
    const kinds = parsed.records.flatMap((r) => r.entries.map((e) => e.kind))
    expect(kinds).toEqual(['put', 'put', 'delete'])

    engine.flush()
    const files = engine.files()
    const table = files.find((f) => f.kind === 'table')!
    const t = parseTable(engine.readFile(table.name))
    expect(t.footer).not.toBeNull()
    expect(t.entryCount).toBe(table.entries)
    expect(t.blocks.every((b) => b.crcOk)).toBe(true)
    expect(table.tier).toBe(0)
    expect(table.seq).not.toBeNull()
    expect(files.at(-1)!.kind).toBe('manifest')
    expect(files.map((f) => f.name)).not.toContain('LOCK')
    expect(files.map((f) => f.name)).not.toContain('MANIFEST.tmp')
  })

  it('reports synced bytes and orders logs, tables, manifest', () => {
    engine.reset({ ...small, sync: 'never' })
    engine.put('k', 'v')
    const log = engine.files().find((f) => f.kind === 'log')!
    expect(log.size).toBeGreaterThan(0)
    expect(log.syncedSize).toBeLessThan(log.size)
    engine.reset(small)
    engine.put('k', 'v')
    const log2 = engine.files().find((f) => f.kind === 'log')!
    expect(log2.syncedSize).toBe(log2.size)
  })

  it('fill(5000) makes several tables in more than one tier', () => {
    engine.fill(5000, 7)
    const st = engine.stats()
    expect(st.tables).toBeGreaterThan(2)
    expect(st.tablesPerTier.filter((n) => n > 0).length).toBeGreaterThan(1)
    expect(st.liveKeys).toBe(5000)
    expect(engine.get('item/000123')!.length).toBeGreaterThanOrEqual(90)
    const tables = engine.files().filter((f) => f.kind === 'table')
    const seqs = tables.map((t) => t.seq!)
    expect(seqs).toEqual([...seqs].sort((a, b) => b - a))
  })

  it('fill is deterministic for a seed', () => {
    engine.fill(300, 42)
    const first = engine.get('item/000250')
    engine.reset(small)
    engine.fill(300, 42)
    expect(engine.get('item/000250')).toBe(first)
    engine.reset(small)
    engine.fill(300, 43)
    expect(engine.get('item/000250')).not.toBe(first)
  })
})

describe('reset', () => {
  it('wipes the data and applies the new options', () => {
    engine.put('a', '1')
    engine.reset({ sync: 'never', memtableBytes: 4096, maxTableBytes: 8192 })
    expect(engine.get('a')).toBeNull()
    expect(engine.stats().liveKeys).toBe(0)
    expect(engine.files().filter((f) => f.kind === 'table')).toHaveLength(0)
  })
})

describe('crashTest', () => {
  it('never loses an acknowledged put when sync is always', () => {
    engine.put('seed', 'x')
    engine.flush()
    engine.beginTrace()
    const keys = ['k1', 'k2', 'k3']
    engine.put('k1', 'v1')
    engine.put('k2', 'v2')
    engine.put('k3', 'v3')
    const trace = engine.trace()
    expect(trace.length).toBeGreaterThan(3)

    // The index in the trace after which each put was acknowledged: its fsync.
    const acked: number[] = []
    trace.forEach((e, i) => {
      if (e.op === 'sync') acked.push(i + 1)
    })
    expect(acked).toHaveLength(3)

    for (const survival of SURVIVALS) {
      for (let n = 0; n <= trace.length; n++) {
        const r = engine.crashTest(n, survival, keys, ['v1'])
        expect(r.openError).toBeNull()
        keys.forEach((k, i) => {
          if (n >= acked[i]!) expect(r.values[k]).toBe(`v${i + 1}`)
          else expect([null, `v${i + 1}`]).toContain(r.values[k])
        })
      }
    }
  })

  it('does not disturb the open database or its trace', () => {
    engine.put('a', '1')
    engine.beginTrace()
    engine.put('b', '2')
    const before = engine.trace()
    const r = engine.crashTest(before.length, 'synced-only', ['a', 'b'], [])
    expect(r.values).toEqual({ a: '1', b: '2' })
    expect(r.liveKeys).toBe(2)
    expect(engine.trace()).toEqual(before)
    engine.put('c', '3')
    expect(engine.get('c')).toBe('3')
  })

  it('counts needles before and after recovery', () => {
    engine.put('k', 'NEEDLE-VALUE')
    engine.beginTrace()
    engine.put('other', 'x')
    const r = engine.crashTest(engine.trace().length, 'everything', ['k'], ['NEEDLE-VALUE'])
    expect(r.filesAfterCrash.reduce((n, f) => n + f.needleHits, 0)).toBeGreaterThan(0)
    expect(r.filesAfterRecovery.reduce((n, f) => n + f.needleHits, 0)).toBeGreaterThan(0)
    expect(r.values['k']).toBe('NEEDLE-VALUE')
  })

  it('is fast on a small database', () => {
    engine.fill(200, 1)
    engine.beginTrace()
    engine.put('x', 'y')
    const n = engine.trace().length
    const start = performance.now()
    for (let i = 0; i < 50; i++) engine.crashTest(n, 'torn', ['x'], ['y'])
    const each = (performance.now() - start) / 50
    console.log(`crashTest on a small database: ${each.toFixed(2)} ms`)
    expect(each).toBeLessThan(25)
  })
})

describe('timing', () => {
  it('fill(5000)', () => {
    const start = performance.now()
    engine.fill(5000, 1)
    console.log(`fill(5000): ${(performance.now() - start).toFixed(0)} ms`)
  })
})

describe('purge', () => {
  const secret = 'SECRET-VALUE-4711'

  function setup() {
    engine.fill(1500, 3)
    engine.put('user/1', secret)
    engine.flush()
    engine.put('user/1', `${secret}-newer`)
    engine.flush()
    engine.delete('user/1')
    engine.fill(1500, 4)
  }

  it('leaves the secret in no file', () => {
    setup()
    expect(filesContaining(secret).length).toBeGreaterThan(0)
    const receipt = engine.purge(['user/1'])
    expect(receipt.keys).toBe(1)
    expect(receipt.versionsRemoved).toBeGreaterThan(0)
    expect(receipt.rewritten.length).toBeGreaterThan(0)
    expect(receipt.bytesWritten).toBeLessThan(receipt.liveBytes)
    expect(filesContaining(secret)).toEqual([])
    expect(filesContaining('user/1')).toEqual([])
    expect(engine.get('user/1')).toBeNull()
    expect(engine.get('item/000100')).not.toBeNull()
  })

  it('removes the names the receipt lists', () => {
    setup()
    const receipt = engine.purge(['user/1'])
    const names = engine.files().map((f) => f.name)
    for (const removed of receipt.filesRemoved) expect(names).not.toContain(removed)
    for (const t of receipt.rewritten) {
      expect(names).not.toContain(t.oldName)
      if (t.newName) expect(names).toContain(t.newName)
    }
  })

  it('is all or nothing after a crash at any point', () => {
    engine.put('user/1', secret)
    engine.put('other', 'kept')
    engine.flush()
    engine.beginTrace()
    engine.purge(['user/1'])
    const trace = engine.trace()
    let sawOld = false
    let sawGone = false
    for (const survival of SURVIVALS) {
      for (let n = 0; n <= trace.length; n++) {
        const r = engine.crashTest(n, survival, ['user/1', 'other'], [secret, 'user/1'])
        expect(r.openError).toBeNull()
        expect(r.values['other']).toBe('kept')
        const old = r.values['user/1'] === secret
        if (old) sawOld = true
        else {
          sawGone = true
          expect(r.values['user/1']).toBeNull()
          expect(r.filesAfterRecovery.reduce((a, f) => a + f.needleHits, 0)).toBe(0)
        }
      }
    }
    expect(sawOld && sawGone).toBe(true)
  })
})
