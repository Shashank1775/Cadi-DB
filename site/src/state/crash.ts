// Cutting the power during a purge, and deciding what the engine did with what was left.
import type { CrashResult, DiskEvent, Engine, Survival } from '../engine'
import { SURVIVALS } from '../engine'
import { KEY, NEIGHBOURS, purgeContext, seed, type PurgeContext } from './model'

export { SURVIVALS }

export interface CrashSetup {
  engine: Engine
  secret: string
  events: DiskEvent[]
  context: PurgeContext
}

/** Every crash point: after 0 operations up to after all of them. */
export function pointCount(setup: CrashSetup): number {
  return setup.events.length + 1
}

/** A small database, a saved and deleted secret, and the trace of purging it. */
export function prepareSetup(engine: Engine, secret: string): CrashSetup {
  seed(engine)
  engine.put(KEY, secret)
  engine.flush()
  engine.delete(KEY)
  engine.flush()
  const context = purgeContext(engine, secret)
  engine.beginTrace()
  engine.purge([KEY])
  return { engine, secret, events: engine.trace(), context }
}

/** The setup for the visitor's own purge, which Demo.purge() has just traced. */
export function setupFromDemo(
  engine: Engine,
  secret: string,
  context: PurgeContext,
  traceLength: number,
): CrashSetup {
  return { engine, secret, events: engine.trace().slice(0, traceLength), context }
}

export type Outcome = 'never' | 'done' | 'broken'

export interface Verdict {
  outcome: Outcome
  text: string
}

/**
 * How many operations must have happened before the purge mark is certain to be in the log.
 * With only the process dying, the append is enough; in the other modes it has to be synced.
 */
export function markDurableAt(events: DiskEvent[], survival: Survival): number {
  const append = events.findIndex((e) => e.op === 'append')
  if (append < 0) throw new Error('The purge trace has no log append.')
  if (survival === 'everything') return append + 1
  const sync = events.findIndex((e, i) => i > append && e.op === 'sync')
  if (sync < 0) throw new Error('The purge trace never syncs the log.')
  return sync + 1
}

const sum = (files: { needleHits: number }[]) => files.reduce((n, f) => n + f.needleHits, 0)

/**
 * Compares what recovery produced with the only two outcomes the purge promises. The page does
 * not trust the engine's word: it counts the secret in the raw bytes of every file itself.
 */
export function judge(setup: CrashSetup, n: number, survival: Survival, r: CrashResult): Verdict {
  const broken = (why: string): Verdict => ({ outcome: 'broken', text: `Broken: ${why}.` })
  if (r.openError) return broken(`the database could not be opened (${r.openError})`)
  for (const [k, v] of NEIGHBOURS)
    if (r.values[k] !== v) return broken(`the record ${k} was lost or changed`)

  const { startValue, startHits, liveBefore } = setup.context
  const value = r.values[KEY] ?? null
  const hits = sum(r.filesAfterRecovery)

  if (n < markDurableAt(setup.events, survival)) {
    // The mark is not durable: the database must be exactly as it was before the purge.
    if (value !== startValue || hits > 0 !== startHits > 0 || r.liveKeys !== liveBefore)
      return broken('the purge had not started, yet the database is not as it was')
    return {
      outcome: 'never',
      text:
        startValue !== null
          ? 'Purge never started. The secret is still there, and the database says so.'
          : 'Purge never started. The deleted secret is still on the disk, as it was before.',
    }
  }

  // The mark is durable: recovery has to finish the purge.
  if (value !== null) return broken('the purge was marked, but the database still returns the secret')
  if (hits > 0)
    return broken(`the database says not found, but ${hits} ${hits === 1 ? 'copy is' : 'copies are'} still on the disk`)
  const expectedLive = liveBefore - (startValue !== null ? 1 : 0)
  if (r.liveKeys !== expectedLive) return broken('the number of records is not what it should be')
  return {
    outcome: 'done',
    text:
      sum(r.filesAfterCrash) > 0
        ? 'Purge finished during recovery. The secret is in no file.'
        : 'Purge had already finished. The secret is in no file.',
  }
}

export function crashAt(setup: CrashSetup, n: number, survival: Survival) {
  const result = setup.engine.crashTest(n, survival, [KEY, ...NEIGHBOURS.map(([k]) => k)], [
    setup.secret,
  ])
  return { result, verdict: judge(setup, n, survival, result) }
}

export interface Tally {
  total: number
  never: number
  done: number
  broken: number
}

export function tally(outcomes: Iterable<Outcome | null>): Tally {
  const t: Tally = { total: 0, never: 0, done: 0, broken: 0 }
  for (const o of outcomes) {
    if (!o) continue
    t.total++
    t[o]++
  }
  return t
}

/** What the page prints after the test. A cut before the mark is durable leaves the old copy. */
export function summary(t: Tally): string {
  const n = (x: number) => x.toLocaleString('en-US')
  if (t.broken > 0) return `${n(t.total)} power cuts. ${n(t.broken)} left a copy behind or broke something.`
  return `${n(t.total)} power cuts. ${n(t.done)} ended with the secret gone. ${n(t.never)} came before the purge had started, so nothing changed.`
}

/** Visits every crash point in every survival mode, in order. */
export function* allCrashes(setup: CrashSetup) {
  for (const survival of SURVIVALS)
    for (let n = 0; n < pointCount(setup); n++) yield { n, survival, ...crashAt(setup, n, survival) }
}
