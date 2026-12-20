'use strict';

const { execFileSync } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');

const root = path.join(__dirname, '..');
const libDir = path.join(root, 'lib');

const supported = {
  darwin: ['x64', 'arm64'],
  win32: ['x64', 'arm64'],
  linux: ['x64', 'arm64'],
};

// Electron rebuilds set npm_config_arch for the target, which may differ from Node's.
const arch = process.env.npm_config_arch || process.arch;

if (!supported[process.platform]?.includes(arch)) {
  console.log(
    `openmediatransport: skipping native build, ${process.platform}-${arch} is not supported ` +
    `(supported: macOS, Windows and Linux on x64 and arm64).`
  );
  process.exit(0);
}

function nodeGyp() {
  // npm and yarn point npm_config_node_gyp at the node-gyp they ship with.
  if (process.env.npm_config_node_gyp) return [process.execPath, [process.env.npm_config_node_gyp]];
  try {
    return [process.execPath, [require.resolve('node-gyp/bin/node-gyp.js')]];
  } catch {
    return ['node-gyp', []];
  }
}

const [command, args] = nodeGyp();
try {
  execFileSync(command, [...args, 'rebuild'], {
    cwd: root,
    stdio: 'inherit',
    shell: command === 'node-gyp' && process.platform === 'win32',
  });
} catch {
  process.exit(1);
}

// In a git checkout keep every platform's libraries: they are tracked files.
if (fs.existsSync(path.join(root, '.git'))) process.exit(0);

// Installed as a dependency: drop other platforms' libraries. They are never
// loaded, and some break packaging (RPM's strip fails on Windows .lib files).
const keep = {
  darwin: 'macos',
  win32: `win-${arch}`,
  linux: `linux-${arch}`,
}[process.platform];

for (const entry of fs.readdirSync(libDir)) {
  if (entry !== keep) fs.rmSync(path.join(libDir, entry), { recursive: true, force: true });
}
