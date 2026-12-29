// The demo's state machine, as plain code over the engine. React only calls these methods and
// draws what view() returns, so every step can be tested against the real engine.
import type { Engine, EngineOptions, FileInfo, PurgeReceipt } from '../engine'
import { findAll } from '../format'

const encoder = new TextEncoder()

export const KEY = 'user/ada'
export const EXAMPLE = 'my locker code is 4417'
export const MAX_LENGTH = 60
export const MIN_LENGTH = 4

export const ENGINE_OPTIONS: EngineOptions = {
  sync: 'always',
  memtableBytes: 64 * 1024,
  maxTableBytes: 128 * 1024,
}

/** Other people's records, so the files are not empty. */
export const NEIGHBOURS: ReadonlyArray<readonly [string, string]> = [
  ['user/bob', 'bob keeps bees on the roof'],
  ['user/cy', 'cy owns a red bicycle'],
  ['user/dee', 'dee plays the oboe'],
  ['user/eli', 'eli collects old stamps'],
]

/** Why this text cannot be used for the demo, or null when it is fine. */
export function checkSecret(text: string): string | null {
  if (text.length < MIN_LENGTH) return `Write at least ${MIN_LENGTH} characters.`
  // The page counts how often the text occurs in raw bytes, so it must not be able to match
  // the framing around other records.
  const others = [KEY, 'MANIFEST', 'sst', 'log', ...NEIGHBOURS.flat()]
  if (others.some((s) => s.includes(text)))
    return 'That text also appears in other records. Pick something more distinctive.'
  if (/^[\d\s.]*$/.test(text)) return 'Add some letters, so the text is not just digits.'
  return null
}

export type Phase = 'start' | 'logged' | 'saved' | 'deleted' | 'purged'

export interface DiskFile {
  info: FileInfo
  bytes: Uint8Array
  /** Offsets where the secret occurs in the raw bytes. */
  hits: number[]
}

export interface RewrittenFile {
  oldName: string
  oldBytes: number
}

export interface ReceiptView {
  receipt: PurgeReceipt
  /** Occurrences of the secret in every file before and after, counted by this page. */
  matchesBefore: number
  matchesAfter: number
}

export interface DemoView {
  phase: Phase
  secret: string | null
  /** What get() says now. */
  dbAnswer: string | null
  files: DiskFile[]
  receipt: ReceiptView | null
  /** New table name to what it replaced. */
  rewritten: Map<string, RewrittenFile>
}

export interface PurgeContext {
  startValue: string | null
  startHits: number
  liveBefore: number
}

function totalHits(files: DiskFile[]): number {
  return files.reduce((n, f) => n + f.hits.length, 0)
}

/** Reads every file of the database and searches it for `secret`. */
export function readDisk(engine: Engine, secret: string | null): DiskFile[] {
  const needle = secret ? encoder.encode(secret) : null
  const order = { log: 0, table: 1, manifest: 2 }
  return engine
    .files()
    .sort(
      (a, b) =>
        order[a.kind] - order[b.kind] || (b.seq ?? 0) - (a.seq ?? 0) || b.name.localeCompare(a.name),
    )
    .map((info) => {
      const bytes = engine.readFile(info.name)
      return { info, bytes, hits: needle ? findAll(bytes, needle) : [] }
    })
}

export function seed(engine: Engine): void {
  engine.reset(ENGINE_OPTIONS)
  for (const [k, v] of NEIGHBOURS) engine.put(k, v)
}

/** What the database and the disk look like right before a purge starts. */
export function purgeContext(engine: Engine, secret: string): PurgeContext {
  return {
    startValue: engine.get(KEY),
    startHits: totalHits(readDisk(engine, secret)),
    liveBefore: engine.stats().liveKeys,
  }
}

export class Demo {
  private phase: Phase = 'start'
  private secret: string | null = null
  private receipt: ReceiptView | null = null
  private rewritten = new Map<string, RewrittenFile>()
  /** Set by purge(): the context and trace the crash section replays. */
  purgeContext: PurgeContext | null = null
  purgeTraceLength = 0

  constructor(private readonly engine: Engine) {
    this.restart()
  }

  restart(): void {
    seed(this.engine)
    this.phase = 'start'
    this.secret = null
    this.receipt = null
    this.rewritten = new Map()
    this.purgeContext = null
    this.purgeTraceLength = 0
  }

  /** Why the page cannot count this text reliably on the current disk, or null. */
  conflict(secret: string): string | null {
    const problem = checkSecret(secret)
    if (problem) return problem
    if (totalHits(readDisk(this.engine, secret)) > 0)
      return 'That text already appears in the files. Pick something more distinctive.'
    return null
  }

  /** Step 1: the write goes to the log. */
  save(secret: string): void {
    this.engine.put(KEY, secret)
    this.secret = secret
    this.phase = 'logged'
  }

  /** Step 1b: the memtable is written out as a table. */
  moveToTable(): void {
    this.engine.flush()
    this.phase = 'saved'
  }

  remove(): void {
    this.engine.delete(KEY)
    this.engine.flush()
    this.phase = 'deleted'
  }

  purge(): void {
    const secret = this.secret!
    this.purgeContext = purgeContext(this.engine, secret)
    this.engine.beginTrace()
    const receipt = this.engine.purge([KEY])
    this.purgeTraceLength = this.engine.trace().length
    const files = readDisk(this.engine, secret)
    this.receipt = {
      receipt,
      matchesBefore: this.purgeContext.startHits,
      matchesAfter: totalHits(files),
    }
    this.rewritten = new Map()
    for (const t of receipt.rewritten)
      if (t.newName) this.rewritten.set(t.newName, { oldName: t.oldName, oldBytes: t.oldBytes })
    this.phase = 'purged'
  }

  view(): DemoView {
    return {
      phase: this.phase,
      secret: this.secret,
      dbAnswer: this.engine.get(KEY),
      files: readDisk(this.engine, this.secret),
      receipt: this.receipt,
      rewritten: this.rewritten,
    }
  }
}

export type DiskAnswer =
  | { kind: 'in-files'; names: string[] }
  | { kind: 'still'; names: string[] }
  | { kind: 'none' }

/** The page's own answer to "is it on the disk": the raw bytes, not the database. */
export function diskAnswer(files: DiskFile[], dbFound: boolean): DiskAnswer {
  const holding = files.filter((f) => f.hits.length > 0)
  if (holding.length === 0) return { kind: 'none' }
  return { kind: dbFound ? 'in-files' : 'still', names: holding.map((f) => f.info.name) }
}
