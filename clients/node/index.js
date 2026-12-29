'use strict';

/**
 * CadiCont Node.js client (CommonJS). Zero dependencies; requires Node >= 18
 * for the global `fetch`, `AbortController` and `Buffer`.
 *
 * See index.d.ts for the public types.
 */

const DEFAULT_BASE_URL = 'http://localhost:7070';
const DEFAULT_TIMEOUT_MS = 10000;
const ADMIN_MIN_TIMEOUT_MS = 300000;
const DEFAULT_SCAN_ALL_LIMIT = 1000;

/**
 * Error raised for HTTP errors, timeouts and network failures.
 * `status` is 0 for timeouts and network errors. `code` is 'ETIMEOUT' or
 * 'ENETWORK' for those cases and undefined for HTTP errors. `body` is the raw
 * response text for HTTP errors.
 */
class CadiError extends Error {
  /**
   * @param {string} message
   * @param {number} status
   * @param {{code?: string, body?: string, cause?: unknown}} [opts]
   */
  constructor(message, status, opts) {
    opts = opts || {};
    super(message, opts.cause !== undefined ? { cause: opts.cause } : undefined);
    this.name = 'CadiError';
    this.status = status;
    if (opts.code !== undefined) this.code = opts.code;
    if (opts.body !== undefined) this.body = opts.body;
  }
}

/** @param {unknown} key */
function assertKey(key) {
  if (typeof key !== 'string') throw new TypeError('key must be a string');
}

/**
 * Builds the request path for a key. Keys '.' and '..' use the query form because
 * the WHATWG URL parser would normalize them as path segments.
 * @param {string} key
 * @returns {string}
 */
function keyPath(key) {
  assertKey(key);
  return key === '.' || key === '..'
    ? '/v1/kv?key=' + encodeURIComponent(key)
    : '/v1/kv/' + encodeURIComponent(key);
}

/**
 * Zero-copy view of a Uint8Array as a Buffer, respecting byteOffset and byteLength.
 * @param {Uint8Array} u8
 * @returns {Buffer}
 */
function toBuffer(u8) {
  return Buffer.from(u8.buffer, u8.byteOffset, u8.byteLength);
}

/**
 * Converts a put value to bytes and the matching Content-Type.
 * @param {unknown} value
 * @returns {{bytes: Buffer, contentType: string}}
 */
function valueToBytes(value) {
  if (value === undefined) throw new TypeError('value must not be undefined');
  if (typeof value === 'string') {
    return { bytes: Buffer.from(value, 'utf8'), contentType: 'application/octet-stream' };
  }
  if (value instanceof Uint8Array) {
    return { bytes: toBuffer(value), contentType: 'application/octet-stream' };
  }
  const s = JSON.stringify(value);
  if (s === undefined) throw new TypeError('value is not JSON-serializable');
  return { bytes: Buffer.from(s, 'utf8'), contentType: 'application/json' };
}

/**
 * Builds a CadiError for a non-2xx response. The message is taken from the JSON
 * `error` field when present.
 * @param {{status: number, text: string}} res
 * @returns {CadiError}
 */
function httpError(res) {
  let message = `HTTP ${res.status}`;
  try {
    const j = JSON.parse(res.text);
    if (j !== null && typeof j === 'object' && typeof j.error === 'string') message = j.error;
  } catch (_) {
    // Body is not JSON; keep the generic message.
  }
  return new CadiError(message, res.status, { body: res.text });
}

/** Base64 encodes a UTF-8 string. @param {string} s */
function b64(s) {
  return Buffer.from(s, 'utf8').toString('base64');
}

/** Client for a CadiCont server. All public methods return promises. */
class CadiClient {
  /**
   * @param {{baseUrl?: string, token?: string, timeoutMs?: number, fetch?: typeof fetch}} [opts]
   */
  constructor(opts) {
    opts = opts || {};
    this.baseUrl = String(opts.baseUrl ?? DEFAULT_BASE_URL).replace(/\/+$/, '');
    this._token = opts.token;
    this._timeoutMs = opts.timeoutMs ?? DEFAULT_TIMEOUT_MS;
    this._fetch = opts.fetch ?? null;
  }

  /**
   * Performs one HTTP request. Never throws for HTTP status codes; the body is
   * always fully read.
   * @param {string} method
   * @param {string} path
   * @param {{body?: Buffer|string, contentType?: string, timeoutMs?: number}} [opts]
   * @returns {Promise<{status: number, ok: boolean, buffer: Buffer, text: string}>}
   */
  async _request(method, path, opts) {
    opts = opts || {};
    const f = this._fetch || globalThis.fetch;
    if (typeof f !== 'function') {
      throw new TypeError('fetch is not available (Node >= 18 required)');
    }
    const timeoutMs = opts.timeoutMs !== undefined ? opts.timeoutMs : this._timeoutMs;

    const headers = {};
    if (this._token) headers['Authorization'] = 'Bearer ' + this._token;
    if (opts.contentType) headers['Content-Type'] = opts.contentType;

    const init = { method, headers };
    if (opts.body !== undefined) init.body = opts.body;

    let timer = null;
    let timedOut = false;
    if (timeoutMs > 0) {
      const ac = new AbortController();
      init.signal = ac.signal;
      timer = setTimeout(() => {
        timedOut = true;
        ac.abort();
      }, timeoutMs);
    }

    try {
      const res = await f(this.baseUrl + path, init);
      const buffer = Buffer.from(await res.arrayBuffer());
      return {
        status: res.status,
        ok: res.status >= 200 && res.status < 300,
        buffer,
        text: buffer.toString('utf8'),
      };
    } catch (err) {
      if (err instanceof CadiError) throw err;
      if (timedOut) {
        throw new CadiError(`request timed out after ${timeoutMs}ms`, 0, { code: 'ETIMEOUT' });
      }
      throw new CadiError(
        'network error: ' + (err && err.message ? err.message : String(err)),
        0,
        { code: 'ENETWORK', cause: err }
      );
    } finally {
      if (timer) clearTimeout(timer);
    }
  }

  /**
   * Performs a request and parses the JSON body. Throws CadiError on non-2xx.
   * @returns {Promise<any>}
   */
  async _json(method, path, opts) {
    const res = await this._request(method, path, opts);
    if (!res.ok) throw httpError(res);
    return JSON.parse(res.text);
  }

  /** Performs a request and discards the body. Throws CadiError on non-2xx. */
  async _void(method, path, opts) {
    const res = await this._request(method, path, opts);
    if (!res.ok) throw httpError(res);
  }

  /** Timeout for admin operations that may run long. */
  _adminTimeout() {
    return this._timeoutMs === 0 ? 0 : Math.max(this._timeoutMs, ADMIN_MIN_TIMEOUT_MS);
  }

  /**
   * Returns the value as UTF-8 text, or null if the key does not exist.
   * @param {string} key
   * @returns {Promise<string|null>}
   */
  async get(key) {
    const res = await this._request('GET', keyPath(key));
    if (res.status === 404) return null;
    if (!res.ok) throw httpError(res);
    return res.text;
  }

  /**
   * Returns the raw value bytes, or null if the key does not exist.
   * @param {string} key
   * @returns {Promise<Buffer|null>}
   */
  async getBuffer(key) {
    const res = await this._request('GET', keyPath(key));
    if (res.status === 404) return null;
    if (!res.ok) throw httpError(res);
    return res.buffer;
  }

  /**
   * Returns the value parsed as JSON, or null if the key does not exist.
   * A JSON parse failure rejects with the SyntaxError.
   * @param {string} key
   * @returns {Promise<any|null>}
   */
  async getJSON(key) {
    const res = await this._request('GET', keyPath(key));
    if (res.status === 404) return null;
    if (!res.ok) throw httpError(res);
    return JSON.parse(res.text);
  }

  /**
   * Stores a value. Strings are stored as UTF-8, Buffers and Uint8Arrays as raw
   * bytes, and other values as JSON.
   * @param {string} key
   * @param {unknown} value
   * @returns {Promise<void>}
   */
  async put(key, value) {
    const path = keyPath(key);
    const { bytes, contentType } = valueToBytes(value);
    await this._void('PUT', path, { body: bytes, contentType });
    return undefined;
  }

  /**
   * Deletes a key. Resolves even if the key did not exist.
   * @param {string} key
   * @returns {Promise<void>}
   */
  async delete(key) {
    await this._void('DELETE', keyPath(key));
  }

  /**
   * Checks whether a key exists using HEAD.
   * @param {string} key
   * @returns {Promise<boolean>}
   */
  async has(key) {
    const res = await this._request('HEAD', keyPath(key));
    if (res.status === 404) return false;
    if (!res.ok) throw httpError(res);
    return true;
  }

  /**
   * Fetches several keys as UTF-8 text. Missing keys are null.
   * @param {string[]} keys
   * @returns {Promise<(string|null)[]>}
   */
  async mget(keys) {
    if (!Array.isArray(keys)) throw new TypeError('keys must be an array');
    for (const k of keys) assertKey(k);
    const r = await this._json('POST', '/v1/mget', {
      body: JSON.stringify({ keys, encoding: 'utf8' }),
      contentType: 'application/json',
    });
    return r.values;
  }

  /**
   * Fetches several keys as Buffers. Missing keys are null.
   * @param {string[]} keys
   * @returns {Promise<(Buffer|null)[]>}
   */
  async mgetBuffer(keys) {
    if (!Array.isArray(keys)) throw new TypeError('keys must be an array');
    for (const k of keys) assertKey(k);
    const r = await this._json('POST', '/v1/mget', {
      body: JSON.stringify({ keys: keys.map(b64), encoding: 'base64' }),
      contentType: 'application/json',
    });
    return r.values.map((v) => (v === null ? null : Buffer.from(v, 'base64')));
  }

  /**
   * Applies puts and deletes atomically. If any put value is a Uint8Array the
   * whole batch is sent base64-encoded.
   * @param {Array<{op: 'put', key: string, value: unknown} | {op: 'delete', key: string}>} ops
   * @returns {Promise<{applied: number}>}
   */
  async batch(ops) {
    if (!Array.isArray(ops)) throw new TypeError('ops must be an array');
    for (const op of ops) {
      if (op === null || typeof op !== 'object') throw new TypeError('each op must be an object');
      if (op.op !== 'put' && op.op !== 'delete') throw new TypeError("op must be 'put' or 'delete'");
      assertKey(op.key);
      if (op.op === 'put' && op.value === undefined) {
        throw new TypeError('value must not be undefined');
      }
    }
    const useB64 = ops.some((o) => o.op === 'put' && o.value instanceof Uint8Array);
    const mapped = ops.map((o) => {
      if (useB64) {
        if (o.op === 'delete') return { op: 'delete', key: b64(o.key) };
        return {
          op: 'put',
          key: b64(o.key),
          value: valueToBytes(o.value).bytes.toString('base64'),
        };
      }
      if (o.op === 'delete') return { op: 'delete', key: o.key };
      return {
        op: 'put',
        key: o.key,
        value: typeof o.value === 'string' ? o.value : valueToBytesAsText(o.value),
      };
    });
    return await this._json('POST', '/v1/batch', {
      body: JSON.stringify({ ops: mapped, encoding: useB64 ? 'base64' : 'utf8' }),
      contentType: 'application/json',
    });
  }

  /**
   * Fetches one page of a scan. Results are UTF-8.
   * @param {{prefix?: string, start?: string, end?: string, limit?: number, keysOnly?: boolean}} [opts]
   * @returns {Promise<{items: Array<{key: string, value?: string}>, next: string|null}>}
   */
  async scan(opts) {
    opts = opts || {};
    const qs = new URLSearchParams();
    if (opts.prefix !== undefined && opts.prefix !== null) qs.append('prefix', opts.prefix);
    if (opts.start !== undefined && opts.start !== null) qs.append('start', opts.start);
    if (opts.end !== undefined && opts.end !== null) qs.append('end', opts.end);
    if (opts.limit !== undefined && opts.limit !== null) qs.append('limit', String(opts.limit));
    if (opts.keysOnly) qs.append('keys_only', 'true');
    const s = qs.toString();
    return await this._json('GET', '/v1/scan' + (s ? '?' + s : ''));
  }

  /**
   * Iterates over every item in a range, fetching pages as needed.
   * @param {{prefix?: string, start?: string, end?: string, limit?: number, keysOnly?: boolean}} [opts]
   * `limit` is the page size (default 1000).
   * @returns {AsyncGenerator<{key: string, value?: string}>}
   */
  async *scanAll(opts) {
    opts = opts || {};
    const limit = opts.limit ?? DEFAULT_SCAN_ALL_LIMIT;
    let start = opts.start;
    while (true) {
      const page = await this.scan({ ...opts, limit, start });
      for (const item of page.items) yield item;
      if (page.next === null || page.next === undefined) return;
      start = page.next;
    }
  }

  /**
   * Deletes keys and removes every copy of them from the server's files (see
   * docs/PURGE.md). Resolves only after the old files are gone. The receipt uses
   * the server's snake_case field names, like stats(). Keys that do not exist are
   * fine. The server accepts up to 10000 keys per call and a long purge may need
   * a larger timeoutMs, so it uses the admin timeout.
   * @param {string|string[]} keyOrKeys
   * @returns {Promise<object>} The purge receipt.
   */
  async purge(keyOrKeys) {
    const keys = Array.isArray(keyOrKeys) ? keyOrKeys : [keyOrKeys];
    for (const k of keys) assertKey(k);
    return this._json('POST', '/v1/purge', {
      body: JSON.stringify({ keys, encoding: 'utf8' }),
      contentType: 'application/json',
      timeoutMs: this._adminTimeout(),
    });
  }

  /** @returns {Promise<object>} Server statistics. */
  async stats() {
    return this._json('GET', '/v1/stats');
  }

  /** @returns {Promise<{status: string, version: string}>} */
  async health() {
    return this._json('GET', '/health');
  }

  /** Flushes the memtable to disk. */
  async flush() {
    await this._void('POST', '/v1/admin/flush', { timeoutMs: this._adminTimeout() });
  }

  /** Compacts all tables into one. */
  async compact() {
    await this._void('POST', '/v1/admin/compact', { timeoutMs: this._adminTimeout() });
  }

  /**
   * Enables or disables bloom filters on the read path.
   * @param {boolean} enabled
   * @returns {Promise<{bloom_enabled: boolean}>}
   */
  async setBloom(enabled) {
    return this._json('POST', '/v1/admin/bloom?enabled=' + (enabled ? 'true' : 'false'));
  }
}

/**
 * Serializes a non-string batch put value as UTF-8 JSON text (utf8 batch mode).
 * @param {unknown} value
 * @returns {string}
 */
function valueToBytesAsText(value) {
  return valueToBytes(value).bytes.toString('utf8');
}

module.exports = { CadiClient, CadiError, default: CadiClient };
