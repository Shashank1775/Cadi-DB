import { beforeAll, describe, expect, it } from 'vitest'
import { loadEngine, type Engine } from '../engine'
import {
  allCrashes,
  crashAt,
  judge,
  markDurableAt,
  pointCount,
  prepareSetup,
  setupFromDemo,
  summary,
  type Outcome,
  tally,
} from './crash'
import { Demo, EXAMPLE, checkSecret, diskAnswer } from './model'

let engine: Engine
let second: Engine
beforeAll(async () => {
  engine = await loadEngine()
  second = await loadEngine()
})

describe('checkSecret', () => {
  it('rejects text that is too short or matches other records', () => {
    expect(checkSecret('abc')).not.toBeNull()
    expect(checkSecret('bob')).not.toBeNull()
    expect(checkSecret('1234')).not.toBeNull()
    expect(checkSecret('keeps bees')).not.toBeNull()
    expect(checkSecret(EXAMPLE)).toBeNull()
    expect(checkSecret('catalog number 7')).toBeNull()
  })
})

describe('the demo steps', () => {
  it('shows the secret in the log, then a table, then still on disk, then gone', () => {
    const demo = new Demo(engine)
    expect(demo.conflict(EXAMPLE)).toBeNull()
    let v = demo.view()
    expect(v.dbAnswer).toBeNull()
    expect(diskAnswer(v.files, false).kind).toBe('none')

    demo.save(EXAMPLE)
    v = demo.view()
    expect(v.dbAnswer).toBe(EXAMPLE)
    expect(v.files.filter((f) => f.hits.length > 0).map((f) => f.info.kind)).toEqual(['log'])
    expect(diskAnswer(v.files, true)).toEqual({ kind: 'in-files', names: ['000001.log'] })

    demo.moveToTable()
    v = demo.view()
    expect(v.files.filter((f) => f.hits.length > 0).map((f) => f.info.kind)).toEqual(['table'])

    demo.remove()
    v = demo.view()
    expect(v.dbAnswer).toBeNull()
    const answer = diskAnswer(v.files, false)
    expect(answer.kind).toBe('still')
    if (answer.kind === 'still') expect(answer.names[0]).toMatch(/\.sst$/)

    demo.purge()
    v = demo.view()
    expect(v.dbAnswer).toBeNull()
    expect(diskAnswer(v.files, false).kind).toBe('none')
    expect(v.receipt!.matchesAfter).toBe(0)
    expect(v.receipt!.receipt.rewritten.length).toBeGreaterThan(0)
    expect(v.receipt!.matchesBefore).toBe(1)
  })
})

describe('crash points', () => {
  it('finds no broken state on the prepared trace', () => {
    const setup = prepareSetup(second, EXAMPLE)
    expect(pointCount(setup)).toBeGreaterThan(10)
    const outcomes: Outcome[] = []
    const bad: string[] = []
    for (const c of allCrashes(setup)) {
      outcomes.push(c.verdict.outcome)
      if (c.verdict.outcome === 'broken') bad.push(`${c.survival} ${c.n}: ${c.verdict.text}`)
    }
    expect(bad).toEqual([])
    const t = tally(outcomes)
    expect(t.total).toBe(pointCount(setup) * 4)
    expect(t.never).toBeGreaterThan(0)
    expect(t.done).toBeGreaterThan(0)
    expect(summary(t)).toBe(
      `${t.total} power cuts. ${t.done} ended with the secret gone. ${t.never} came before the purge had started, so nothing changed.`,
    )
    expect(summary({ ...t, broken: 2 })).toMatch(/2 left a copy behind or broke something/)
  })

  it('finds no broken state on the visitor purge', () => {
    const demo = new Demo(engine)
    demo.save(EXAMPLE)
    demo.moveToTable()
    demo.remove()
    demo.purge()
    const setup = setupFromDemo(engine, EXAMPLE, demo.purgeContext!, demo.purgeTraceLength)
    const bad = []
    for (const c of allCrashes(setup)) if (c.verdict.outcome === 'broken') bad.push(c.verdict.text)
    expect(bad).toEqual([])
  })

  it('judges a copy left behind as broken', () => {
    const setup = prepareSetup(second, EXAMPLE)
    // A crash from before the mark leaves the secret in place. Judged as if it were taken after
    // the mark, which promises it is gone, the page must call that broken.
    const { result } = crashAt(setup, 0, 'synced-only')
    expect(result.filesAfterRecovery.some((f) => f.needleHits > 0)).toBe(true)
    const n = markDurableAt(setup.events, 'synced-only')
    expect(judge(setup, n, 'synced-only', result).outcome).toBe('broken')
    // And a lost neighbour is broken too.
    const lost = { ...result, values: { ...result.values, 'user/bob': null } }
    expect(judge(setup, 0, 'synced-only', lost).outcome).toBe('broken')
  })
})
