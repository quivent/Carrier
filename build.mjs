// Carrier's build, in JavaScript on Valence (valence-stdio --source): the native side compiled, the shell bundled, the
// app assembled. App-specific builds import { assemble, sign, notarize, program } from here.
//
//   build.mjs carrier OUTPUT [SHELL_ENTRY] [RESOURCE...]   Carrier.app (or CARRIER_NAME's) in OUTPUT, unsigned
//
// Programs are named, not located: build-tools.json declares this Mac's (clang, esbuild, codesign, ditto, xcrun,
// lsregister, security, git), and the launcher hands them to the host as VALENCE_TOOLS.
import { closeSync, existsSync, lstatSync, mkdirSync, openSync, readdirSync, readFileSync, readSync,
  rmSync, writeFileSync } from 'valence:fs'
import { basename, dirname, join } from 'valence:path'
import { run, tools } from 'valence:capabilities'

const here = dirname(new URL(import.meta.url).pathname)

// One program, its output checked: a failure stops the build with what the program said.
export async function program(name, args, { input = '' } = {}) {
  const command = tools[name]
  if (!command) throw Error(`build-tools.json declares no ${name}`)
  const result = await run(command, args, { input })
  if (result.code !== 0) {
    throw Error(`${name} ${args.join(' ')} failed (${result.code}):\n${result.stderr || result.stdout}`)
  }
  return result.stdout
}

const xml = text => String(text).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
function plistValue(value, indent = '') {
  if (value === true || value === false) return `${indent}<${value}/>`
  if (typeof value === 'number') return `${indent}<integer>${value}</integer>`
  if (Array.isArray(value)) return `${indent}<array>\n${value.map(v => plistValue(v, indent + '  ')).join('\n')}\n${indent}</array>`
  if (value && typeof value === 'object') {
    return `${indent}<dict>\n${Object.entries(value).map(([key, v]) =>
      `${indent}  <key>${xml(key)}</key>\n${plistValue(v, indent + '  ')}`).join('\n')}\n${indent}</dict>`
  }
  return `${indent}<string>${xml(value)}</string>`
}
const plist = value => '<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" ' +
  '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n<plist version="1.0">\n' + plistValue(value) + '\n</plist>\n'

// The app: native side, shell, Info.plist, icon, resources. `info` adds keys to the Info.plist.
export async function assemble({ out, name, id, icon, entry, resources = [], info = {}, build = {} }) {
  const contents = join(out, name + '.app', 'Contents')
  rmSync(join(out, name + '.app'), { recursive: true, force: true })
  mkdirSync(join(contents, 'MacOS'), { recursive: true })
  mkdirSync(join(contents, 'Resources'), { recursive: true })
  await program('clang', ['-fobjc-arc', '-O2', '-Wall', '-framework', 'Cocoa', '-framework', 'WebKit',
    '-framework', 'JavaScriptCore', '-framework', 'CoreServices', join(here, 'native/carrier.m'),
    '-o', join(contents, 'MacOS', name)])
  await program('esbuild', [entry, '--bundle', '--format=iife', '--platform=neutral', '--log-level=warning',
    '--outfile=' + join(contents, 'Resources/shell.js'), '--define:CARRIER_BUILD=' + JSON.stringify(build)])
  // The shell runs on plain JavaScriptCore, not in a page: browser classes such as URL do not exist there, and a shell
  // that uses one fails only when that line runs.
  const bundled = readFileSync(join(contents, 'Resources/shell.js'), 'utf8')
  const browserOnly = ['URL', 'URLSearchParams', 'document', 'localStorage', 'sessionStorage']
    .filter(name => new RegExp('(^|[^.\\w$])(new\\s+)?' + name + '\\s*[.(]').test(bundled.replace(/'[^'\n]*'|"[^"\n]*"|`[^`]*`/g, "''").replace(/\/\/.*$/gm, '')))
  if (browserOnly.length) throw new Error('The shell uses ' + browserOnly.join(', ') + ', which JavaScriptCore does not have.')
  writeFileSync(join(contents, 'Info.plist'), plist({
    CFBundleExecutable: name, CFBundleIdentifier: id, CFBundleName: name, CFBundleDisplayName: name,
    CFBundleIconFile: 'app.icns', CFBundlePackageType: 'APPL', LSMinimumSystemVersion: '15.0',
    NSHighResolutionCapable: true, ...info,
  }))
  if (icon) await program('ditto', [icon, join(contents, 'Resources/app.icns')])
  // Native-slot libraries find their resource bundles in the app's Resources; ditto
  // keeps their links and attributes.
  for (const resource of resources) {
    await program('ditto', [resource, join(contents, 'Resources', basename(resource))])
  }
  return join(out, name + '.app')
}

// Mach-O files (thin or universal) under a folder, links left alone: each is signed in its own right.
const MACHO = new Set([0xfeedfacf, 0xcffaedfe, 0xfeedface, 0xcefaedfe, 0xcafebabe, 0xbebafeca])
function machO(folder, found = []) {
  for (const entry of readdirSync(folder, { withFileTypes: true })) {
    const path = join(folder, entry.name)
    if (entry.isSymbolicLink()) continue
    if (entry.isDirectory()) { machO(path, found); continue }
    if (!entry.isFile() || lstatSync(path).size < 4) continue
    const fd = openSync(path, 'r')
    const head = new Uint8Array(4)
    try { readSync(fd, head, 0, 4, 0) } finally { closeSync(fd) }
    if (MACHO.has(((head[0] << 24) | (head[1] << 16) | (head[2] << 8) | head[3]) >>> 0)) found.push(path)
  }
  return found
}

export async function sign(app) {
  const identities = await program('security', ['find-identity', '-v', '-p', 'codesigning'])
  const identity = /"(Developer ID Application: [^"]+)"/.exec(identities)?.[1]
  if (!identity) {
    await program('codesign', ['--force', '--sign', '-', app])
    return null
  }
  // Notarization asks a secure timestamp of every piece of code in the bundle, the carried libraries included.
  for (const code of machO(join(app, 'Contents/Resources'))) {
    await program('codesign', ['--force', '--options', 'runtime', '--timestamp', '--sign', identity, code])
  }
  await program('codesign', ['--force', '--options', 'runtime', '--timestamp', '--entitlements',
    join(here, 'native/carrier.entitlements'), '--sign', identity, app])
  return identity
}

export async function notarize(app, stage, profile = process.env.CARRIER_NOTARY_PROFILE) {
  if (!profile) throw Error('notarize requires a keychain profile (pass profile or set CARRIER_NOTARY_PROFILE)')
  const zip = join(stage, basename(app) + '.zip')
  await program('ditto', ['-c', '-k', '--keepParent', app, zip])
  const said = await program('xcrun', ['notarytool', 'submit', zip, '--keychain-profile', profile, '--wait'])
  rmSync(zip, { force: true })
  if (!/status: Accepted/.test(said)) throw Error(`Notarization did not accept ${basename(app)}:\n` + said)
  await program('xcrun', ['stapler', 'staple', app])
}

const isMain = process.argv[1]?.endsWith('build.mjs')
if (isMain) {
  const [target, ...rest] = process.argv.slice(2)
  if (target === 'carrier' && rest[0]) {
    const [out, entry = join(here, 'shell/bench.mjs'), ...resources] = rest
    const env = process.env
    const name = env.CARRIER_NAME ?? 'Carrier'
    mkdirSync(out, { recursive: true })
    await assemble({ out, name, id: env.CARRIER_ID ?? 'org.carrier.app', icon: env.CARRIER_ICON, entry, resources })
    // OUTPUT/shell.js and OUTPUT/carrier: the app run with another shell given on the command line.
    writeFileSync(join(out, 'shell.js'), readFileSync(join(out, name + '.app/Contents/Resources/shell.js')))
    writeFileSync(join(out, 'carrier'), `#!/bin/sh\nexec "$(dirname "$0")/${name}.app/Contents/MacOS/${name}" "$@"\n`,
      { mode: 0o755 })
    console.log(join(out, name + '.app'))
  } else {
    console.error('build.mjs carrier OUTPUT [SHELL_ENTRY] [RESOURCE...]')
    process.exitCode = 64
  }
}
