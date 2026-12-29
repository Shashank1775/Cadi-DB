/// <reference types="node" />
// TypeScript declarations for the `cadicont` Node.js client.

export interface CadiClientOptions {
  /** Default 'http://localhost:7070'; trailing slashes are stripped. */
  baseUrl?: string;
  /** If set: header 'Authorization: Bearer <token>' on every request. */
  token?: string;
  /** Per-request timeout in ms, default 10000; 0 = no timeout. */
  timeoutMs?: number;
  /** fetch override (tests); default globalThis.fetch. */
  fetch?: typeof fetch;
}

export type PutValue = string | Buffer | Uint8Array | object | number | boolean | null;

export type BatchOp =
  | { op: 'put'; key: string; value: PutValue }
  | { op: 'delete'; key: string };

export interface ScanOptions {
  prefix?: string;
  /** Inclusive lower bound. */
  start?: string;
  /** Exclusive upper bound. */
  end?: string;
  /** scan(): page size, server default 100, max 10000. scanAll(): page size, default 1000. */
  limit?: number;
  keysOnly?: boolean;
}

/** `value` is absent when keysOnly. */
export interface ScanItem {
  key: string;
  value?: string;
}

export interface ScanPage {
  items: ScanItem[];
  next: string | null;
}

export interface Health {
  status: string;
  version: string;
}

export interface Stats {
  memtable_bytes: number;
  memtable_entries: number;
  immutable_memtables: number;
  tables: number;
  tables_per_tier: number[];
  table_bytes: number;
  table_entries: number;
  next_file_num: number;
  bloom_enabled: boolean;
  sync_mode: string;
  auto_compaction: boolean;
  gets: number;
  puts: number;
  deletes: number;
  batches: number;
  scans: number;
  write_groups: number;
  wal_syncs: number;
  wal_bytes: number;
  write_stalls: number;
  flushes: number;
  compactions: number;
  compaction_bytes_written: number;
  purges: number;
  table_probes: number;
  bloom_checks: number;
  bloom_negatives: number;
  bloom_false_positives: number;
  table_block_reads: number;
}

export interface PurgedTable {
  old_num: number;
  /** null when nothing was left to write. */
  new_num: number | null;
  tier: number;
  old_bytes: number;
  new_bytes: number;
}

/** What a purge did. It never contains the purged keys or values. */
export interface PurgeReceipt {
  /** Distinct keys requested. */
  keys: number;
  /** Table entries dropped: old values and tombstones. */
  versions_removed: number;
  tables_checked: number;
  /** Of those, skipped without reading a data block. */
  tables_ruled_out: number;
  rewritten: PurgedTable[];
  /** Names of the logs and tables deleted. */
  files_removed: string[];
  bytes_read: number;
  bytes_written: number;
  /** Size of all live tables when the rewrite started (what a full compact would read). */
  live_bytes: number;
  elapsed_micros: number;
}

export class CadiError extends Error {
  name: 'CadiError';
  /** HTTP status; 0 for network errors and timeouts. */
  status: number;
  /** 'ETIMEOUT' (timeout) | 'ENETWORK' (fetch threw) | undefined (HTTP error). */
  code?: string;
  /** Raw response body text for HTTP errors (if any). */
  body?: string;
  constructor(message: string, status: number, opts?: { code?: string; body?: string; cause?: unknown });
}

export class CadiClient {
  constructor(opts?: CadiClientOptions);
  readonly baseUrl: string;

  /** UTF-8 decoded value; null on 404. */
  get(key: string): Promise<string | null>;
  /** Raw bytes; null on 404. */
  getBuffer(key: string): Promise<Buffer | null>;
  /** JSON.parse of the UTF-8 body; null on 404; parse failure rejects with the SyntaxError. */
  getJSON<T = any>(key: string): Promise<T | null>;
  put(key: string, value: PutValue): Promise<void>;
  /** Resolves even if the key did not exist. */
  delete(key: string): Promise<void>;
  /** HEAD; 200 => true, 404 => false. */
  has(key: string): Promise<boolean>;
  /** encoding utf8. */
  mget(keys: string[]): Promise<(string | null)[]>;
  /** encoding base64, decoded to Buffers. */
  mgetBuffer(keys: string[]): Promise<(Buffer | null)[]>;
  batch(ops: BatchOp[]): Promise<{ applied: number }>;
  /** One page, encoding utf8. */
  scan(opts?: ScanOptions): Promise<ScanPage>;
  /** Auto-paginates. */
  scanAll(opts?: ScanOptions): AsyncIterableIterator<ScanItem>;
  /**
   * Removes the keys and every old value they had from every file. Resolves after the
   * old files are deleted. Up to 10000 keys per call.
   */
  purge(keyOrKeys: string | string[]): Promise<PurgeReceipt>;
  stats(): Promise<Stats>;
  health(): Promise<Health>;
  flush(): Promise<void>;
  compact(): Promise<void>;
  setBloom(enabled: boolean): Promise<{ bloom_enabled: boolean }>;
}

export default CadiClient;
