Real files written by the engine: `cadicont -sync always` on 127.0.0.1, keys written over HTTP
(ASCII, non-ASCII text, an empty value, a non-ASCII key written twice, a deleted key), then
`POST /v1/admin/flush`. `log-small.bin` is the `.log` copied before the flush, `table-small.bin` is
the resulting `.sst`, `manifest-small.json` the `MANIFEST`.
