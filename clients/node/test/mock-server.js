'use strict';
// Shared test helper (NOT a test file; `node --test` loads it harmlessly and it reports 0 tests).
//
// const { startMockServer } = require('./mock-server.js');
// const mock = await startMockServer();
// mock.reply(200, 'hello');                       // enqueue responses (FIFO, one per request)
// mock.reply(404, { error: 'not found' });        // plain object/array => JSON + application/json
// mock.reply(200, 'slow', { delayMs: 500 });      // delay before responding
// mock.handler = async (rec) => ({ status, body, headers, delayMs }); // overrides the queue when set
// ... client calls ...
// mock.requests[0] / mock.last()  => recorded request (see `rec` below)
// await mock.close();
//
// Recorded request `rec`:
//   method  'GET' | 'PUT' | ...
//   url     raw request target exactly as received, e.g. '/v1/kv/a%2Fb' or '/v1/scan?prefix=p&limit=10'
//   path    raw path part of url (before '?'), still percent-encoded
//   query   URLSearchParams of the raw query string ('' when none)
//   headers object with lowercase header names (node:http req.headers)
//   body    Buffer (empty when no body)
//   text    body decoded as UTF-8
//   json()  JSON.parse(text)
//
// Reply body encoding: undefined => empty body; string => UTF-8, 'application/octet-stream';
// Buffer/Uint8Array => raw, 'application/octet-stream'; anything else => JSON.stringify,
// 'application/json'. opts.headers are merged over the defaults. Status 204/304 never send a body.
// With an empty queue and no handler the mock answers 500 {"error":"mock: no reply queued"}.

const http = require('node:http');

function encodeReply(body) {
  if (body === undefined) return { buf: Buffer.alloc(0), type: undefined };
  if (typeof body === 'string') return { buf: Buffer.from(body, 'utf8'), type: 'application/octet-stream' };
  if (body instanceof Uint8Array) {
    return { buf: Buffer.from(body.buffer, body.byteOffset, body.byteLength), type: 'application/octet-stream' };
  }
  return { buf: Buffer.from(JSON.stringify(body), 'utf8'), type: 'application/json' };
}

async function startMockServer() {
  const requests = [];
  const queue = [];
  const timers = new Set();

  const mock = {
    url: '',
    port: 0,
    requests,
    handler: null,
    reply(status, body, opts = {}) {
      queue.push({ status, body, headers: opts.headers, delayMs: opts.delayMs });
      return mock;
    },
    last() {
      return requests[requests.length - 1];
    },
    reset() {
      requests.length = 0;
      queue.length = 0;
      mock.handler = null;
    },
    close() {
      for (const t of timers) clearTimeout(t);
      timers.clear();
      if (typeof server.closeAllConnections === 'function') server.closeAllConnections();
      return new Promise((resolve) => server.close(() => resolve()));
    },
  };

  const server = http.createServer((req, res) => {
    res.on('error', () => {});
    req.on('error', () => {});
    const chunks = [];
    req.on('data', (c) => chunks.push(c));
    req.on('end', async () => {
      const raw = req.url;
      const qi = raw.indexOf('?');
      const body = Buffer.concat(chunks);
      const rec = {
        method: req.method,
        url: raw,
        path: qi < 0 ? raw : raw.slice(0, qi),
        query: new URLSearchParams(qi < 0 ? '' : raw.slice(qi + 1)),
        headers: { ...req.headers },
        body,
        text: body.toString('utf8'),
        json() {
          return JSON.parse(this.text);
        },
      };
      requests.push(rec);

      let r;
      try {
        r = mock.handler ? await mock.handler(rec) : queue.shift();
      } catch (e) {
        r = { status: 500, body: { error: 'mock handler threw: ' + (e && e.message) } };
      }
      if (!r) r = { status: 500, body: { error: 'mock: no reply queued' } };

      const send = () => {
        if (res.destroyed || res.writableEnded) return;
        try {
          const status = r.status || 200;
          if (status === 204 || status === 304) {
            res.writeHead(status, { ...(r.headers || {}) });
            res.end();
            return;
          }
          const { buf, type } = encodeReply(r.body);
          const headers = { 'Content-Length': String(buf.length) };
          if (type) headers['Content-Type'] = type;
          Object.assign(headers, r.headers || {});
          res.writeHead(status, headers);
          res.end(buf);
        } catch (_) {
          // client went away (e.g. timeout test) - ignore
        }
      };

      if (r.delayMs && r.delayMs > 0) {
        const t = setTimeout(() => {
          timers.delete(t);
          send();
        }, r.delayMs);
        timers.add(t);
      } else {
        send();
      }
    });
  });

  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', () => resolve());
  });
  mock.port = server.address().port;
  mock.url = `http://127.0.0.1:${mock.port}`;
  return mock;
}

module.exports = { startMockServer };
