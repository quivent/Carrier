// Carrier's shell: everything with logic is here, in JavaScript. The native side only opens windows and webviews,
// reads files and carries requests and messages (native/carrier.m).
//
// carrier://APP/... is answered in this process: /api/... by the app's service (Valence's runtime, the same routes a
// Valence host serves), everything else from the app's public/ files.
import { runtime, json } from '../../Valence/runtime.mjs'
import { mount as benchService } from '../bench/service.mjs'

const root = JSON.parse(carrierEnv).apps ?? carrierHome + '/Carrier/'
const host = runtime({ onError: ({ error }) => carrierLog('route error: ' + error.message) })
const services = new Set()
function addApp(id, mount) {
  mount({ mount: (_id, routes, io) => host.mount(id, routes, io) }, { json })
  services.add(id)
}
addApp('bench', benchService)

const types = { html: 'text/html; charset=utf-8', js: 'text/javascript; charset=utf-8', css: 'text/css; charset=utf-8',
  json: 'application/json', svg: 'image/svg+xml', png: 'image/png', webp: 'image/webp', woff2: 'font/woff2' }

globalThis.carrierRequest = ({ method, url, headers, body }) => {
  const parsed = /^carrier:\/\/([a-z][a-z0-9-]*)(\/[^?#]*)?(?:\?([^#]*))?/.exec(url)
  if (!parsed) return { status: 400, body: 'Bad address' }
  const [, app, path = '/', search = ''] = parsed
  if (path.startsWith('/api/') && services.has(app)) {
    const query = {}
    for (const pair of search.split('&')) {
      if (!pair) continue
      const at = pair.indexOf('=')
      const decode = text => decodeURIComponent(text.replace(/\+/g, ' '))
      query[decode(at < 0 ? pair : pair.slice(0, at))] = at < 0 ? '' : decode(pair.slice(at + 1))
    }
    return host.dispatch(app, { method, path: path.slice(4), query, headers, body: body ?? '' })
  }
  const file = path.endsWith('/') ? path + 'index.html' : path
  if (file.split('/').some(part => part === '..' || part.startsWith('.'))) return { status: 404, body: 'Not found' }
  const bytes = carrierRead(root + app + '/public' + file)
  if (!bytes) return { status: 404, body: 'Not found' }
  return { status: 200, headers: { 'content-type': types[file.split('.').pop()] ?? 'application/octet-stream' }, body: bytes }
}

globalThis.carrierMessage = (view, message) => {
  const data = typeof message === 'string' ? JSON.parse(message) : message
  if (data.kind === 'echo') return carrierSend(view, JSON.stringify(data))
  if (data.kind === 'progress') return carrierLog('progress ' + JSON.stringify(data))
  if (data.kind === 'results') {
    carrierLog(JSON.stringify(data.results))
    if (++finished === 2) carrierQuit(0)
    else carrierLoad(view, 'http://127.0.0.1:4790/')
  }
}
let finished = 0

const window = carrierWindow({ title: 'Carrier', width: 900, height: 600 })
carrierView(window, 'carrier://bench/')
