// The bench app on valence-http, over loopback: the same routes, and the same page from public/.
import { readFile } from 'node:fs/promises'
import { mount } from './service.mjs'
// For valence-http: the API under /api/ and the same page from public/.
export function mountServices(host) {
  const json = value => ({ status: 200, headers: { 'content-type': 'application/json' }, body: JSON.stringify(value) })
  const page = new URL('./public/index.html', import.meta.url).pathname
  mount({ mount: (_id, routes) => host.mount('bench', Object.fromEntries(Object.entries(routes).map(([p, h]) => [p.replace(' /', ' /api/'), h])),
    {}, { onMiss: async () => ({ status: 200, headers: { 'content-type': 'text/html; charset=utf-8' }, body: new Uint8Array(await readFile(page)) }) }) }, { json })
  return { defaultService: 'bench' }
}
