// The bench app's service: the same routes on Carrier (in process) and on valence-http (over loopback).
const big = new Uint8Array(196 * 1024).fill(97)
export function mount(host, { json }) {
  host.mount('app', {
    'GET /ping': () => json({ ok: true }),
    'GET /bytes': () => ({ status: 200, headers: { 'content-type': 'application/octet-stream' }, body: big }),
  })
}
