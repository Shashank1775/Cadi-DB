// The contract between the page and the engine. The engine behind it is the C++ code in lsm/,
// compiled to WebAssembly (see wasm/bindings.cpp). Every call is synchronous.

export type SyncMode = 'always' | 'never'

export type FileKind = 'log' | 'table' | 'manifest'

export interface FileInfo {
  name: string
  kind: FileKind
  size: number
  /** Bytes that would survive a power cut right now. */
  syncedSize: number
  /** Tables only. */
  tier: number | null
  seq: number | null
  entries: number | null
}

export interface PurgedTable {
  oldName: string
  /** null when nothing was left to write. */
  newName: string | null
  tier: number
  oldBytes: number
  newBytes: number
}

export interface PurgeReceipt {
  keys: number
  versionsRemoved: number
  tablesChecked: number
  tablesRuledOut: number
  rewritten: PurgedTable[]
  filesRemoved: string[]
  bytesRead: number
  bytesWritten: number
  liveBytes: number
  elapsedMicros: number
}

export type DiskOp = 'create' | 'append' | 'sync' | 'rename' | 'remove' | 'syncdir'

/** One operation the engine performed on its files. */
export interface DiskEvent {
  op: DiskOp
  /** File name, empty for syncdir. */
  name: string
  /** rename only: the new name. */
  to: string
  /** append only: bytes written. */
  bytes: number
}

/** What happens to changes that were not yet fsynced when the power goes out. */
export type Survival = 'synced-only' | 'names-only' | 'torn' | 'everything'
export const SURVIVALS: Survival[] = ['synced-only', 'names-only', 'torn', 'everything']

/** The result of cutting the power, then opening what was left with the real engine. */
export interface CrashResult {
  /** The files as the power cut left them, before recovery. */
  filesAfterCrash: CrashFile[]
  /** The files after the engine reopened the database. */
  filesAfterRecovery: CrashFile[]
  /** Error text if the engine could not open the files. Never expected. */
  openError: string | null
  /** Value of each requested key after recovery, null when not found. */
  values: Record<string, string | null>
  /** Live keys after recovery. */
  liveKeys: number
  recoveryMicros: number
}

export interface CrashFile {
  name: string
  size: number
  /** How often any of the `needles` passed to crashTest occurs in the raw bytes. */
  needleHits: number
}

export interface Stats {
  tables: number
  tablesPerTier: number[]
  tableBytes: number
  memtableEntries: number
  memtableBytes: number
  flushes: number
  compactions: number
  compactionBytesWritten: number
  walSyncs: number
  liveKeys: number
}

export interface EngineOptions {
  sync: SyncMode
  memtableBytes: number
  maxTableBytes: number
}

export interface Engine {
  /** Throws away all data and opens an empty database. */
  reset(options: EngineOptions): void
  put(key: string, value: string): void
  /** null when the key does not exist. */
  get(key: string): string | null
  delete(key: string): void
  purge(keys: string[]): PurgeReceipt
  /** Writes `count` made-up records ("item/000123" -> about 100 bytes) in batches. Same seed, same data. */
  fill(count: number, seed: number): void
  flush(): void
  compact(): void

  files(): FileInfo[]
  readFile(name: string): Uint8Array
  stats(): Stats

  /** Starts recording disk operations. The state now becomes the starting point for crashTest. */
  beginTrace(): void
  trace(): DiskEvent[]
  /**
   * Cuts the power right after the first `afterEvents` operations of the trace, reopens what is
   * left in a scratch directory and reports what the engine finds. The open database is untouched.
   */
  crashTest(afterEvents: number, survival: Survival, keys: string[], needles: string[]): CrashResult
}
