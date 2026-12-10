#!/usr/bin/env valence
// Builds Carrier for Windows (x64) on macOS: build-windows.mjs OUTPUT [SHELL_ENTRY.mjs]
// OUTPUT/carrier.exe is native/windows/carrier.c (Win32 and WebView2, CRT linked statically); OUTPUT/shell.js is the
// shell's JavaScript, bundled as on macOS.
// valence reads: ~
// valence reads: /opt/homebrew
// valence reads: /usr/local/bin
// valence reads: /usr/bin
// valence writes: ~/Library/Caches/valence-windows
import { existsSync, mkdirSync, statSync, writeFileSync } from 'valence:fs';
import { homedir } from 'valence:os';
import { dirname, isAbsolute, join, resolve } from 'valence:path';
import { argv, env, exit } from 'valence:process';
import { fileURLToPath } from 'valence:url';
import { spawnSync } from 'valence:child_process';

const here = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const home = homedir();
const out = argv[2];
if (!out) {
  console.error('Usage: build-windows.mjs OUTPUT [SHELL_ENTRY.mjs]');
  exit(64);
}
const entryArg = argv[3] || 'shell/bench.mjs';
const entryPath = isAbsolute(entryArg) ? entryArg : join(here, entryArg);
const valence = env.VALENCE ? resolve(env.VALENCE) : resolve(here, '..', 'Valence');
const cache = env.VALENCE_WINDOWS_CACHE || join(home, 'Library/Caches/valence-windows');
const xwin = env.XWIN_CACHE || join(home, 'Library/Caches/cargo-xwin/xwin');
const clangCl = env.CLANG_CL || '/opt/homebrew/opt/llvm/bin/clang-cl';
const lldLink = env.LLD_LINK || '/opt/homebrew/bin/lld-link';
const llvmRc = env.LLVM_RC || '/opt/homebrew/opt/llvm/bin/llvm-rc';
const webview2 = join(cache, 'microsoft.web.webview2.1.0.4370.26');

function run(cmd, args, opts = {}) {
  const res = spawnSync(cmd, args, { stdio: 'inherit', ...opts });
  if (res.status !== 0) {
    console.error(`${cmd} exited with status ${res.status ?? 1}`);
    exit(res.status || 1);
  }
}

function capture(cmd, args) {
  const res = spawnSync(cmd, args, { encoding: 'utf8' });
  if (res.status !== 0) return '';
  return String(res.stdout || '').trim();
}

mkdirSync(out, { recursive: true });
if (!existsSync(join(webview2, 'build/native/include/WebView2.h')) || !existsSync(join(xwin, 'sdk/include/um'))) {
  console.error('Missing WebView2 or Windows SDK cache in', cache, '— run Valence Windows SDK setup first.');
  exit(69);
}

const objects = join(cache, 'carrier-objects');
mkdirSync(objects, { recursive: true });

const flags = [
  '--target=x86_64-pc-windows-msvc', '/nologo', '/O2', '/MT', '/W3', '/Gy', '/GS',
  '-imsvc', join(xwin, 'crt/include'),
  '-imsvc', join(xwin, 'sdk/include/ucrt'),
  '-imsvc', join(xwin, 'sdk/include/um'),
  '-imsvc', join(xwin, 'sdk/include/shared'),
  '-imsvc', join(xwin, 'sdk/include/winrt'),
  `-I${join(valence, 'host/windows')}`,
  `-I${join(webview2, 'build/native/include')}`,
  '/D_CRT_SECURE_NO_WARNINGS', '/D_WIN32_WINNT=0x0A00', '-Wno-unused-parameter',
];

run(clangCl, [...flags, '/c', `/Fo${join(objects, 'carrier.obj')}`, '--', join(here, 'native/windows/carrier.c')]);

const extraObjs = [];
if (env.CARRIER_ICON) {
  const rcFile = join(objects, 'carrier.rc');
  const resFile = join(objects, 'carrier.res');
  writeFileSync(rcFile, `1 ICON "${env.CARRIER_ICON}"\n`);
  run(llvmRc, ['-no-preprocess', '-fo', resFile, '--', rcFile]);
  extraObjs.push(resFile);
}

run(clangCl, [...flags, '/c', `/Fo${join(objects, 'util.obj')}`, '--', join(valence, 'host/windows/util.c')]);

const exePath = join(out, 'carrier.exe');
run(lldLink, [
  '/nologo', '/subsystem:windows', '/entry:wmainCRTStartup',
  `/out:${exePath}`, `/map:${join(objects, 'carrier.map')}`, '/opt:ref', '/opt:icf',
  `/libpath:${join(xwin, 'crt/lib/x86_64')}`,
  `/libpath:${join(xwin, 'sdk/lib/um/x86_64')}`,
  `/libpath:${join(xwin, 'sdk/lib/ucrt/x86_64')}`,
  join(objects, 'carrier.obj'), join(objects, 'util.obj'), ...extraObjs,
  join(webview2, 'build/native/x64/WebView2LoaderStatic.lib'),
  'libcmt.lib', 'libvcruntime.lib', 'libucrt.lib', 'oldnames.lib',
  'kernel32.lib', 'user32.lib', 'gdi32.lib', 'ole32.lib', 'oleaut32.lib',
  'shlwapi.lib', 'advapi32.lib', 'version.lib', 'uuid.lib',
  'windowscodecs.lib', 'wininet.lib', 'shell32.lib',
]);

let appCommit = null;
if (env.CARRIER_APP_REPO && existsSync(join(env.CARRIER_APP_REPO, '.git'))) {
  appCommit = capture('git', ['-C', env.CARRIER_APP_REPO, 'rev-parse', '--short', 'HEAD']) || null;
}
const buildInfo = JSON.stringify({
  version: env.CARRIER_VERSION || '0.2.0',
  number: null,
  built: Math.floor(Date.now() / 1000),
  carrier: capture('git', ['-C', here, 'rev-parse', '--short', 'HEAD']) || null,
  app: appCommit,
  bundleId: env.CARRIER_ID || 'org.carrier.app',
  installed: null,
});

const shellOut = join(out, 'shell.js');
run('esbuild', [
  entryPath, '--bundle', '--format=iife', '--platform=neutral',
  `--outfile=${shellOut}`, '--log-level=warning',
  `--define:CARRIER_BUILD=${buildInfo}`,
]);

console.log(`${exePath} (${statSync(exePath).size} bytes)\n${shellOut} (${statSync(shellOut).size} bytes)`);
